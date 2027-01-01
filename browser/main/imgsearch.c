// browser/main/imgsearch.c
// SearXNG (JSON, then HTML, on each host), then Openverse, then Commons, with every failure listed.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "imgsearch.h"
#include "page.h"
#include "storage.h"

#define FB_URL    "https://images.invalid/s?q="   // address of the fallback page; F5 runs it all again
#define OUT_MAX   (48 * 1024)
#define REP_MAX   2048
#define BUDGET_US (15 * 1000000LL)                // total for the optional SearXNG fallback
#define SEARX_ARGS "&categories=images&engines=google%%20images,bing%%20images,duckduckgo%%20images," \
                   "qwant%%20images&safesearch=0&format=json"

static const char *const HOSTS[] = {
    "https://searx.be", "https://priv.au", "https://search.inetol.net",
    "https://searx.tiekoetter.com", "https://baresearch.org",
};
#define NHOSTS ((int)(sizeof(HOSTS) / sizeof(HOSTS[0])))

static void add(char *o, size_t max, const char *f, ...) {
    size_t n = strlen(o);
    va_list ap;
    va_start(ap, f);
    if (n < max - 1) vsnprintf(o + n, max - n, f, ap);
    va_end(ap);
}
static void esc(char *o, const char *s) {
    for (; *s; s++) {
        if (*s == '&') add(o, OUT_MAX, "&amp;");
        else if (*s == '<') add(o, OUT_MAX, "&lt;");
        else if (*s == '\'') add(o, OUT_MAX, "&#39;");
        else add(o, OUT_MAX, "%c", *s);
    }
}

// 1 = usable results. Otherwise frees the body and notes why in the report.
static int attempt(const char *url, net_resp_t *r, char *rep, const char *who, const char *kind) {
    int ok = net_fetch_raw(url, NULL, r);
    if (ok && r->status == 200 && r->len &&
        (strstr(r->body, "\"img_src\"") || strstr(r->body, "image_thumbnail"))) return 1;
    if (!ok) add(rep, REP_MAX, "<br>%s %s: %s", who, kind, r->error);
    else {
        add(rep, REP_MAX, "<br>%s %s: HTTP %d%s", who, kind, r->status,
            !r->len ? ", empty body" : r->status == 200 ? ", no images in reply" : "");
        free(r->body);
    }
    r->body = NULL;
    return 0;
}

// Adds one thumbnail that opens the usual preview page
static void shot(char *o, const char *img, const char *thumb, const char *src, const char *title,
                 char *link, char *enc) {
    static const char KEY[] = "itsn";
    const char *val[4] = { img, thumb, src, title };
    size_t len = (size_t)snprintf(link, URL_MAX, "%s?", IMGVIEW_URL);
    for (int i = 0; i < 4; i++) {                       // a field that does not fit is left out
        url_encode(val[i], enc, URL_MAX * 3);
        if (len + strlen(enc) + 4 < URL_MAX - 8) len += (size_t)snprintf(link + len, URL_MAX - len, "%c=%s&", KEY[i], enc);
    }
    link[len - 1] = 0;
    add(o, OUT_MAX, "<a href='");
    esc(o, link);
    add(o, OUT_MAX, "'><img data-w='308' src='");
    esc(o, thumb);
    add(o, OUT_MAX, "' data-fallback='");
    esc(o, img);
    add(o, OUT_MAX, "' alt='image'></a> ");
}

static const char *str(const cJSON *o, const char *k) {
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(o, k));
    return s ? s : "";
}

// Flickr's public feed (no key). Words become tags.
static int flickr(const char *q, net_resp_t *r, char *out, char *rep) {
    char *url = heap_caps_malloc(URL_MAX * 5, MALLOC_CAP_SPIRAM);
    int n = 0;
    if (!url) return 0;
    char *link = url + URL_MAX, *enc = url + URL_MAX * 2;
    size_t len = (size_t)snprintf(url, URL_MAX, "https://www.flickr.com/services/feeds/photos_public.gne?format=json&nojsoncallback=1&tags=");
    for (const char *p = q; *p && len + 2 < URL_MAX; p++) {
        if (*p == '+' || !strncmp(p, "%20", 3)) { url[len++] = ','; if (*p == '%') p += 2; }
        else url[len++] = *p;
    }
    url[len] = 0;
    if (!net_fetch_raw(url, NULL, r)) add(rep, REP_MAX, "<br>flickr.com: %s", r->error);
    else {
        char *w = r->body;                              // the feed writes \' which is not valid JSON
        for (const char *p = r->body; *p; p++) if (!(p[0] == '\\' && p[1] == '\'')) *w++ = *p;
        *w = 0;
        cJSON *j = r->status == 200 ? cJSON_Parse(r->body) : NULL, *it;
        free(r->body);
        r->body = NULL;
        cJSON_ArrayForEach(it, cJSON_GetObjectItem(j, "items")) {
            char img[200];
            snprintf(img, sizeof(img), "%s", str(cJSON_GetObjectItem(it, "media"), "m"));
            char *m = strstr(img, "_m.jpg");
            if (!*img) continue;
            if (m) m[1] = 'z';                          // 640 px, scaled down to the screen
            shot(out, img, img, str(it, "link"), str(it, "title"), link, enc);
            if (++n >= 4) break;
        }
        cJSON_Delete(j);
        if (!n) add(rep, REP_MAX, "<br>flickr.com: HTTP %d, no images", r->status);
    }
    free(url);
    return n;
}

// Appends the grid from Openverse or Commons; returns how many pictures it added
static int other(int commons, const char *q, net_resp_t *r, char *out, char *rep) {
    const char *who = commons ? "commons.wikimedia.org" : "api.openverse.org";
    char *url = heap_caps_malloc(URL_MAX * 5, MALLOC_CAP_SPIRAM);
    int n = 0;
    if (!url) return 0;
    char *link = url + URL_MAX, *enc = url + URL_MAX * 2;
    if (commons) snprintf(url, URL_MAX, "https://commons.wikimedia.org/w/api.php?action=query&generator=search"
                          "&gsrnamespace=6&gsrsearch=%s&gsrlimit=4&prop=imageinfo&iiprop=url&iiurlwidth=330&format=json", q);
    else snprintf(url, URL_MAX, "https://api.openverse.org/v1/images/?q=%s&mature=true&page_size=4", q);
    if (!net_fetch_raw(url, NULL, r)) add(rep, REP_MAX, "<br>%s: %s", who, r->error);
    else {
        cJSON *j = r->status == 200 ? cJSON_Parse(r->body) : NULL;
        free(r->body);
        r->body = NULL;
        cJSON *list = commons ? cJSON_GetObjectItem(cJSON_GetObjectItem(j, "query"), "pages")
                              : cJSON_GetObjectItem(j, "results");
        cJSON *it;
        cJSON_ArrayForEach(it, list) {
            const cJSON *info = commons ? cJSON_GetArrayItem(cJSON_GetObjectItem(it, "imageinfo"), 0) : it;
            const char *img = str(info, "url");
            const char *thumb = str(info, commons ? "thumburl" : "thumbnail");
            if (!*img) continue;
            if (commons && *thumb) img = thumb;         // originals are often too large to decode
            shot(out, img, *thumb ? thumb : img, str(info, commons ? "descriptionurl" : "foreign_landing_url"),
                 str(it, "title"), link, enc);
            if (++n >= 4) break;
        }
        cJSON_Delete(j);
        if (!n) add(rep, REP_MAX, "<br>%s: HTTP %d, no images", who, r->status);
    }
    free(url);
    return n;
}

static int unhex(char c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; }

// Copies a value up to any character of stop, undoing %XX (if url) and &amp;
static void value(const char *p, const char *stop, int url, char *out, size_t n) {
    size_t len = 0;
    while (*p && !strchr(stop, *p) && len + 1 < n) {
        if (url && *p == '%' && p[1] && p[2]) { out[len++] = (char)(unhex(p[1]) << 4 | unhex(p[2])); p += 3; }
        else if (!strncmp(p, "&amp;", 5)) { out[len++] = '&'; p += 5; }
        else if (*p == '\\') p++;
        else out[len++] = *p++;
    }
    out[len] = 0;
}

// Bing, Yandex or Yahoo image results (p = 0, 1, 2)
static int scrape(int p, const char *q, net_resp_t *r, char *out, char *rep) {
    static const char *const NAME[] = { "Bing", "Yandex", "Yahoo" };
    static const char *const FMT[] = { "https://www.bing.com/images/search?q=%s",
        "https://yandex.com/images/search?text=%s", "https://images.search.yahoo.com/search/images?p=%s" };
    static const char *const KEY[] = { "murl&quot;:&quot;", "img_url=", "imgurl=" };
    char *url = heap_caps_malloc(URL_MAX * 7, MALLOC_CAP_SPIRAM);
    int n = 0;
    if (!url) return 0;
    char *link = url + URL_MAX, *enc = url + URL_MAX * 2, *img = url + URL_MAX * 5, *thumb = url + URL_MAX * 6;
    snprintf(url, URL_MAX, FMT[p], q);
    net_identity = 1;
    net_timeout_ms = 4000;
    int ok = net_fetch_raw(url, NULL, r);
    net_identity = net_timeout_ms = 0;
    if (!ok) add(rep, REP_MAX, "<br>%s: %s", NAME[p], r->error);
    else {
        const char *at = r->body;
        while (r->status == 200 && n < 12 && (at = strstr(at, KEY[p])) != NULL) {
            at += strlen(KEY[p]);
            value(at, p == 0 ? "&" : p == 1 ? "&\"'" : "&\"'", p != 0, img, URL_MAX);
            if (p == 0) value(at, "\"", 0, img, URL_MAX);
            char *cut = p == 0 ? strstr(img, "&quot;") : NULL;
            if (cut) *cut = 0;
            if (strncmp(img, "http", 4)) {              // Yahoo drops the scheme
                memmove(img + 8, img, strlen(img) < URL_MAX - 9 ? strlen(img) + 1 : 0);
                memcpy(img, "https://", 8);
            }
            snprintf(thumb, URL_MAX, "%s", img);
            const char *t = p == 0 ? strstr(at, "turl&quot;:&quot;") : p == 2 ? strstr(at, "data-src=") : NULL;
            if (t && t - at < 1500) {
                t += p == 0 ? 17 : 10;
                value(t, p == 0 ? "\"<" : "\"'", 0, thumb, URL_MAX);
                if ((cut = strstr(thumb, "&quot;")) != NULL) *cut = 0;
            }
            shot(out, img, thumb, url, NAME[p], link, enc);
            n++;
        }
        if (!n) add(rep, REP_MAX, "<br>%s: HTTP %d, %s", NAME[p], r->status,
                    strstr(r->body, "captcha") ? "CAPTCHA" : "no images found");
        free(r->body);
        r->body = NULL;
    }
    free(url);
    return n;
}

// Openverse and Commons first; SearXNG only if both come up empty, on a tight clock
static int search(const char *q, int provider, net_resp_t *r) {
    char *out = heap_caps_malloc(OUT_MAX, MALLOC_CAP_SPIRAM);
    char *grid = heap_caps_malloc(OUT_MAX, MALLOC_CAP_SPIRAM);
    char *rep = heap_caps_malloc(REP_MAX + URL_MAX, MALLOC_CAP_SPIRAM);
    int n = 0, ok = 0;
    if (!out || !grid || !rep) {
        strcpy(r->error, "out of memory");
        goto done;
    }
    char *url = rep + REP_MAX;
    grid[0] = rep[0] = 0;
    if (provider >= 0) {
        n = scrape(provider, q, r, grid, rep);
        goto page;
    }
    net_timeout_ms = 6000;
    n = flickr(q, r, grid, rep);
    if (!cancel_load) n += other(0, q, r, grid, rep);
    if (!cancel_load) n += other(1, q, r, grid, rep);
    int64_t end = esp_timer_get_time() + BUDGET_US;
    net_timeout_ms = 3500;
    for (int i = -1; !n && i < NHOSTS && !cancel_load && esp_timer_get_time() < end; i++) {
        const char *host = i < 0 ? settings.searx : HOSTS[i];       // your own host first
        if (i >= 0 && !strcmp(host, settings.searx)) continue;
        snprintf(url, URL_MAX, "%s/search?q=%s" SEARX_ARGS, host, q);
        if (attempt(url, r, rep, host, "SearXNG")) { ok = 1; goto done; }   // html.c draws it
    }
page:
    net_timeout_ms = 0;
    if (cancel_load) { memset(r, 0, sizeof(*r)); strcpy(r->error, "cancelled"); goto done; }
    out[0] = 0;
    add(out, OUT_MAX, "<title>Images</title><p><a href='" FB_URL "%s'>All</a> | <a href='" FB_URL "%s&amp;p=0'>Bing</a> | "
        "<a href='" FB_URL "%s&amp;p=1'>Yandex</a> | <a href='" FB_URL "%s&amp;p=2'>Yahoo</a></p>", q, q, q, q);
    if (rep[0]) add(out, OUT_MAX, "<p>%s</p>", rep);
    add(out, OUT_MAX, "<p>%s</p>", n ? grid : "No pictures found.");
    memset(r, 0, sizeof(*r));
    if (provider >= 0) snprintf(r->url, sizeof(r->url), FB_URL "%s&p=%d", q, provider);
    else snprintf(r->url, sizeof(r->url), FB_URL "%s", q);
    snprintf(r->type, sizeof(r->type), "text/html");
    r->body = out;
    r->len = strlen(out);
    r->status = 200;
    out = NULL;
    ok = 1;
done:
    net_timeout_ms = 0;
    free(out);
    free(grid);
    free(rep);
    return ok;
}

// "dragon ball z" with no hits: try each word of 3+ letters on its own
static int commons(const char *url, const char *post, net_resp_t *r) {
    int ok = net_fetch_raw(url, post, r);
    const char *q = strstr(url, "&gsrsearch="), *tail = q ? strchr(q + 11, '&') : NULL;
    if (!tail) return ok;
    char *next = heap_caps_malloc(URL_MAX, MALLOC_CAP_SPIRAM);
    const char *w = q + 11;
    while (next && !cancel_load && w < tail && ok && r->status == 200 && !strstr(r->body, "\"pages\"")) {
        size_t n = strcspn(w, "+&");
        const char *gap = strstr(w, "%20");             // url_encode may write spaces either way
        if (gap && (size_t)(gap - w) < n) n = (size_t)(gap - w);
        if (n >= 3 && !(w == q + 11 && w + n == tail)) {
            snprintf(next, URL_MAX, "%.*s%.*s%s", (int)(q + 11 - url), url, (int)n, w, tail);
            free(r->body);
            ok = net_fetch_raw(next, post, r);
        }
        w += n;
        if (*w == '+') w++;
        else if (!strncmp(w, "%20", 3)) w += 3;
    }
    free(next);
    return ok;
}

int imgsearch_fetch(const char *url, const char *post, net_resp_t *r) {
    // Image result pages opened directly are shown as the same thumbnail grid
    static const struct { const char *page, *key; int provider; } SITE[] = {
        { "bing.com/images/search?", "q=", 0 }, { "yandex.com/images/search?", "text=", 1 },
        { "images.search.yahoo.com/search/images", "p=", 2 }, { "google.com/search?", "q=", -1 } };
    for (int i = 0; i < 4 && !post; i++) {
        if (!strstr(url, SITE[i].page) || (i == 3 && !strstr(url, "tbm=isch") && !strstr(url, "udm=2"))) continue;
        const char *v = strstr(url, SITE[i].key);
        if (!v || (v[-1] != '?' && v[-1] != '&')) continue;
        char *words = heap_caps_malloc(URL_MAX, MALLOC_CAP_SPIRAM);
        if (!words) break;
        v += strlen(SITE[i].key);
        snprintf(words, URL_MAX, "%.*s", (int)strcspn(v, "&#"), v);
        memset(r, 0, sizeof(*r));
        int ok = search(words, SITE[i].provider, r);
        free(words);
        return ok;
    }
    // The fallback page (and its reload), the SearXNG engine and the Openverse engine share one search
    if (!strncmp(url, FB_URL, strlen(FB_URL)) || strstr(url, "api.openverse.org/v1/images/?q=") ||
        (strstr(url, "/search?") && strstr(url, "categories=images"))) {
        const char *q = strstr(url, "?q=");
        char *words = q ? heap_caps_malloc(URL_MAX, MALLOC_CAP_SPIRAM) : NULL;
        if (words) {
            snprintf(words, URL_MAX, "%.*s", (int)strcspn(q + 3, "&"), q + 3);
            const char *pv = strstr(url, "&p=");
            int provider = !strncmp(url, FB_URL, strlen(FB_URL)) && pv && pv[3] >= '0' && pv[3] <= '2' ? pv[3] - '0' : -1;
            memset(r, 0, sizeof(*r));
            int ok = search(words, provider, r);
            free(words);
            return ok;
        }
    }
    if (strstr(url, "commons.wikimedia.org/w/api.php")) return commons(url, post, r);
    return net_fetch_raw(url, post, r);
}
