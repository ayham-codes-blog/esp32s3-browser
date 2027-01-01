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

// Plain text of [a, b): tags dropped, spaces collapsed; entities stay as they are
static void plain(const char *a, const char *b, char *out, size_t n) {
    size_t len = 0;
    for (int in = 0; a < b && len + 1 < n; a++) {
        if (*a == '<') in = 1;
        else if (*a == '>') { in = 0; if (len && out[len - 1] != ' ') out[len++] = ' '; }
        else if (!in) {
            char c = *a == '\n' || *a == '\r' || *a == '\t' ? ' ' : *a;
            if (c != ' ' || (len && out[len - 1] != ' ')) out[len++] = c;
        }
    }
    while (len && out[len - 1] == ' ') len--;
    out[len] = 0;
}

static void result(char *out, const char *url, const char *title, const char *snippet) {
    if (strchr(url, '\'') || strchr(url, '<')) return;
    add(out, "<p><a href='%s'>%s</a><br>%.70s<br>%s</p>", url, title, url, snippet);
}

static int hex(char c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; }

// Yahoo and Bing hide the target inside their own redirect link
static void unwrap(char *u, size_t n) {
    char *y = strstr(u, "/RU="), *b = strstr(u, "bing.com/ck/a") ? strstr(u, "u=a1") : NULL;
    size_t len = 0;
    if (y) {
        for (char *p = y + 4; *p && strncmp(p, "/RK=", 4) && len + 1 < n; p++) {
            if (*p == '%' && p[1] && p[2]) { u[len++] = (char)(hex(p[1]) << 4 | hex(p[2])); p += 2; }
            else u[len++] = *p;
        }
        u[len] = 0;
    } else if (b) {                                     // base64url
        unsigned acc = 0, bits = 0;
        for (char *p = b + 4; *p && *p != '&' && len + 1 < n; p++) {
            char c = *p;
            int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 :
                    c >= '0' && c <= '9' ? c - '0' + 52 : c == '-' ? 62 : c == '_' ? 63 : -1;
            if (v < 0) break;
            acc = acc << 6 | (unsigned)v;
            if ((bits += 6) >= 8) { bits -= 8; u[len++] = (char)(acc >> bits); }
        }
        u[len] = 0;
    }
}

// Any results page: outbound links with a real title, plus the paragraph that follows.
// Does not depend on class names, which these sites change often.
static int links(const char *html, char *out) {
    char *u = heap_caps_malloc(URL_MAX * 3, MALLOC_CAP_SPIRAM);
    if (!u) return 0;
    char *seen = u + URL_MAX, title[160], snip[240];
    int n = 0;
    seen[0] = 0;
    for (const char *p = html; n < 12 && (p = strstr(p, "<a ")) != NULL; p += 3) {
        const char *gt = strchr(p, '>'), *h = strstr(p, "href=\"");
        const char *end = gt ? strstr(gt, "</a>") : NULL;
        if (!end) break;
        if (!h || h > gt) continue;
        h += 6;
        snprintf(u, URL_MAX, "%.*s", (int)strcspn(h, "\""), h);
        unwrap(u, URL_MAX);
        if (strncmp(u, "http", 4) || strstr(u, "bing.com") || strstr(u, "microsoft.com") || strstr(u, "yahoo.com") ||
            strstr(u, "yimg.com") || strstr(u, "brave.com") || !strcmp(u, seen)) continue;
        plain(gt + 1, end, title, sizeof(title));
        if (strlen(title) < 12) continue;
        const char *s = strstr(end, "<p"), *se = s && s - end < 700 ? strstr(s, "</p>") : NULL;
        snip[0] = 0;
        if (se) plain(s, se, snip, sizeof(snip));
        result(out, u, title, snip);
        snprintf(seen, URL_MAX, "%s", u);
        n++;
    }
    free(u);
    return n;
}

static int wiby(const char *body, char *out) {
    cJSON *j = cJSON_Parse(body), *it;
    cJSON *list = cJSON_IsArray(j) ? j : cJSON_GetObjectItem(j, "Results");
    int n = 0;
    cJSON_ArrayForEach(it, list) {
        const char *u = cJSON_GetStringValue(cJSON_GetObjectItem(it, "URL"));
        const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(it, "Title"));
        const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(it, "Snippet"));
        if (!u || !t) continue;
        result(out, u, t, s ? s : "");
        if (++n >= 12) break;
    }
    cJSON_Delete(j);
    return n;
}

static int bing_rss(const char *body, char *out) {
    int n = 0;
    for (const char *p = body; n < 12 && (p = strstr(p, "<item>")) != NULL; p += 6) {
        const char *end = strstr(p, "</item>"), *t = strstr(p, "<title>"), *l = strstr(p, "<link>"),
                   *d = strstr(p, "<description>");
        if (!end) break;
        char title[160], url[512], snip[240] = "";
        if (!t || !l || t > end || l > end) continue;
        plain(t + 7, strstr(t, "</title>") ? strstr(t, "</title>") : t + 7, title, sizeof(title));
        snprintf(url, sizeof(url), "%.*s", (int)strcspn(l + 6, "<"), l + 6);
        if (d && d < end) snprintf(snip, sizeof(snip), "%.*s", (int)strcspn(d + 13, "<"), d + 13);
        result(out, url, title, snip);
        n++;
    }
    return n;
}

// Web sources in order; the first with results wins. Failures are listed on the page.
static int web(const char *q, char *out, char *url, net_resp_t *r, char *why, size_t wn) {
    static const struct { const char *name, *fmt; } S[] = {
        { "Wiby", "https://wiby.me/json/?q=%s" },
        { "Bing", "https://www.bing.com/search?q=%s&format=rss&count=15" },
        { "Bing", "https://www.bing.com/search?q=%s" },
        { "Yahoo", "https://search.yahoo.com/search?p=%s" },
        { "Brave", "https://search.brave.com/search?q=%s&source=web" },
    };
    int n = 0;
    for (int i = 0; i < 5 && !n && !cancel_load; i++) {
        snprintf(url, URL_MAX, S[i].fmt, q);
        net_timeout_ms = 5000;
        net_identity = 1;
        int ok = net_fetch_raw(url, NULL, r);
        net_timeout_ms = net_identity = 0;
        size_t w = strlen(why);
        if (!ok) { snprintf(why + w, wn - w, "%s: %s. ", S[i].name, r->error); continue; }
        if (r->status == 200) n = i == 0 ? wiby(r->body, out) : i == 1 ? bing_rss(r->body, out) : links(r->body, out);
        if (n) add(out, "<p><i>Results from %s</i></p>", S[i].name);
        else snprintf(why + w, wn - w, "%s: HTTP %d, none. ", S[i].name, r->status);
        free(r->body);
    }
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
    char *words = tmp + URL_MAX, *orig = tmp + URL_MAX * 2, why[400] = "";
    snprintf(words, URL_MAX, "%.*s", (int)strcspn(q + 3, "&#"), q + 3);
    snprintf(orig, URL_MAX, "%s", url);               // url may point into *r
    strcpy(out, "<title>Search results</title><p>The search engine wants a full browser; these are plain results.</p>");
    memset(r, 0, sizeof(*r));
    if (!web(words, out, tmp, r, why, sizeof(why))) {
        add(out, "<p>%sWikipedia instead:</p>", why);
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
