// browser/main/search.c
// Bing's RSS output first (plain XML, no script), Wikipedia's search API if that fails.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "search.h"

#define OUT_MAX (48 * 1024)

static void add(char *o, const char *f, ...) {
    size_t n = strlen(o);
    va_list ap;
    va_start(ap, f);
    if (n < OUT_MAX - 1) vsnprintf(o + n, OUT_MAX - n, f, ap);
    va_end(ap);
}

// Text of <tag>...</tag> inside [p, end); XML escaping is already valid HTML
static int tag(const char *p, const char *end, const char *name, const char **s) {
    char open[16], close[16];
    snprintf(open, sizeof(open), "<%s>", name);
    snprintf(close, sizeof(close), "</%s>", name);
    const char *a = strstr(p, open), *b = a ? strstr(a, close) : NULL;
    if (!b || b > end) return 0;
    *s = a + strlen(open);
    return (int)(b - *s);
}

static int bing(const char *q, char *out, char *url, net_resp_t *r, char *why, size_t wn) {
    int n = 0;
    snprintf(url, URL_MAX, "https://www.bing.com/search?q=%s&format=rss&count=15", q);
    if (!net_fetch_raw(url, NULL, r)) { snprintf(why, wn, "Bing: %s", r->error); return 0; }
    for (const char *p = r->body; r->status == 200 && (p = strstr(p, "<item>")) != NULL && n < 15;) {
        const char *end = strstr(p, "</item>"), *t, *l, *d = "";
        if (!end) break;
        int tn = tag(p, end, "title", &t), ln = tag(p, end, "link", &l), dn = tag(p, end, "description", &d);
        if (tn && ln && !memchr(l, '\'', ln)) {
            add(out, "<p><a href='%.*s'>%.*s</a><br>%.*s<br>%.*s</p>", ln, l, tn, t,
                ln > 70 ? 70 : ln, l, dn > 240 ? 240 : dn, d);
            n++;
        }
        p = end;
    }
    if (!n) snprintf(why, wn, "Bing: HTTP %d, no results", r->status);
    free(r->body);
    return n;
}

static int wikipedia(const char *q, char *out, char *url, net_resp_t *r) {
    // a query that starts with an Arabic letter searches the Arabic Wikipedia
    const char *lang = q[0] == '%' && q[1] == 'D' && q[2] >= '8' && q[2] <= 'B' ? "ar" : "en";
    int n = 0;
    snprintf(url, URL_MAX, "https://%s.wikipedia.org/w/api.php?action=query&list=search&format=json&srlimit=10&srsearch=%s", lang, q);
    if (!net_fetch_raw(url, NULL, r)) return 0;
    cJSON *j = cJSON_Parse(r->body), *it;
    free(r->body);
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(cJSON_GetObjectItem(j, "query"), "search")) {
        const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(it, "title"));
        const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(it, "snippet"));
        const cJSON *id = cJSON_GetObjectItem(it, "pageid");
        if (!t || !id) continue;
        add(out, "<p><a href='https://%s.wikipedia.org/?curid=%d'>%s</a><br>%s</p>", lang, id->valueint, t, s ? s : "");
        n++;
    }
    cJSON_Delete(j);
    return n;
}

int search_results(const char *url, net_resp_t *r) {
    const char *q = strstr(url, "?q=");
    if (!q) q = strstr(url, "&q=");
    char *out = heap_caps_malloc(OUT_MAX, MALLOC_CAP_SPIRAM);
    char *tmp = heap_caps_malloc(URL_MAX * 3, MALLOC_CAP_SPIRAM);
    if (!q || !out || !tmp) { free(out); free(tmp); return 0; }
    char *words = tmp + URL_MAX, *orig = tmp + URL_MAX * 2, why[160] = "";
    snprintf(words, URL_MAX, "%.*s", (int)strcspn(q + 3, "&#"), q + 3);
    snprintf(orig, URL_MAX, "%s", url);               // url may point into *r
    strcpy(out, "<title>Search results</title><p>The search engine wants a full browser; these are plain results.</p>");
    memset(r, 0, sizeof(*r));
    if (!bing(words, out, tmp, r, why, sizeof(why))) {
        add(out, "<p>%s. Wikipedia instead:</p>", why);
        if (!cancel_load && !wikipedia(words, out, tmp, r)) add(out, "<p>Wikipedia search returned nothing.</p>");
    }
    memset(r, 0, sizeof(*r));
    snprintf(r->url, sizeof(r->url), "%s", orig);
    snprintf(r->type, sizeof(r->type), "text/html");
    r->status = 200;
    r->body = out;
    r->len = strlen(out);
    free(tmp);
    return 1;
}
