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
#define BUDGET_US (90 * 1000000LL)                // then stop trying SearXNG hosts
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
    add(o, OUT_MAX, "'><img data-w='148' src='");
    esc(o, thumb);
    add(o, OUT_MAX, "' data-fallback='");
    esc(o, img);
    add(o, OUT_MAX, "' alt='image'></a> ");
}

static const char *str(const cJSON *o, const char *k) {
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(o, k));
    return s ? s : "";
}

// Appends the grid from Openverse or Commons; returns how many pictures it added
static int other(int commons, const char *q, net_resp_t *r, char *out, char *rep) {
    const char *who = commons ? "commons.wikimedia.org" : "api.openverse.org";
    char *url = heap_caps_malloc(URL_MAX * 5, MALLOC_CAP_SPIRAM);
    int n = 0;
    if (!url) return 0;
    char *link = url + URL_MAX, *enc = url + URL_MAX * 2;
    if (commons) snprintf(url, URL_MAX, "https://commons.wikimedia.org/w/api.php?action=query&generator=search"
                          "&gsrnamespace=6&gsrsearch=%s&gsrlimit=12&prop=imageinfo&iiprop=url&iiurlwidth=330&format=json", q);
    else snprintf(url, URL_MAX, "https://api.openverse.org/v1/images/?q=%s&mature=true&page_size=12", q);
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
            if (++n >= 12) break;
        }
        cJSON_Delete(j);
        if (!n) add(rep, REP_MAX, "<br>%s: HTTP %d, no images", who, r->status);
    }
    free(url);
    return n;
}

static int fallback(const char *q, net_resp_t *r, char *rep) {
    char *out = heap_caps_malloc(OUT_MAX, MALLOC_CAP_SPIRAM);
    char *grid = heap_caps_malloc(OUT_MAX, MALLOC_CAP_SPIRAM);
    if (!out || !grid) {
        free(out);
        free(grid);
        memset(r, 0, sizeof(*r));
        strcpy(r->error, "out of memory");
        return 0;
    }
    grid[0] = 0;
    const char *used = "Openverse";
    if (!other(0, q, r, grid, rep)) {
        used = "Wikimedia Commons";
        if (cancel_load || !other(1, q, r, grid, rep)) used = NULL;
    }
    out[0] = 0;
    add(out, OUT_MAX, "<title>Images</title><p><b>SearXNG failed.</b> %s%s</p><p>",
        used ? "Showing " : "No other source had pictures.", used ? used : "");
    add(out, OUT_MAX, "%s</p><p>%s</p>", rep, grid);
    free(grid);
    memset(r, 0, sizeof(*r));
    snprintf(r->url, sizeof(r->url), FB_URL "%s", q);
    snprintf(r->type, sizeof(r->type), "text/html");
    r->body = out;
    r->len = strlen(out);
    r->status = 200;
    return 1;
}

static int searx(const char *url, net_resp_t *r) {
    const char *path = strstr(url, "/search?"), *q = strstr(url, "?q=");
    char *next = heap_caps_malloc(URL_MAX * 2 + REP_MAX, MALLOC_CAP_SPIRAM);
    if (!path || !q || !next) { free(next); return net_fetch_raw(url, NULL, r); }
    char *query = next + URL_MAX, *rep = next + URL_MAX * 2;
    snprintf(query, URL_MAX, "%.*s", (int)strcspn(q + 3, "&"), q + 3);
    rep[0] = 0;
    int64_t end = esp_timer_get_time() + BUDGET_US;
    int found = 0;
    for (int i = -1; i < NHOSTS && !found && !cancel_load && esp_timer_get_time() < end; i++) {
        const char *host = i < 0 ? settings.searx : HOSTS[i];       // your own host first
        if (i >= 0 && !strcmp(host, settings.searx)) continue;
        snprintf(next, URL_MAX, "%s%s", host, path);
        found = attempt(next, r, rep, host, "JSON");
        char *json = strstr(next, "&format=json");
        // net.c already retries as HTML after a 403 or 429: r->url then has no format=json
        if (!found && !cancel_load && json && strstr(r->url, "&format=json")) {
            memmove(json, json + 12, strlen(json + 12) + 1);
            found = attempt(next, r, rep, host, "HTML");
        }
    }
    int ok = found ? 1 : cancel_load ? 0 : fallback(query, r, rep);
    if (cancel_load && !found) strcpy(r->error, "cancelled");
    free(next);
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
    if (!strncmp(url, FB_URL, strlen(FB_URL))) {        // reload of the fallback page
        char *u = heap_caps_malloc(URL_MAX, MALLOC_CAP_SPIRAM);
        if (!u) return 0;
        snprintf(u, URL_MAX, "%s/search?q=%s" SEARX_ARGS, settings.searx, url + strlen(FB_URL));
        int ok = searx(u, r);
        free(u);
        return ok;
    }
    if (strstr(url, "/search?") && strstr(url, "categories=images")) return searx(url, r);
    if (strstr(url, "commons.wikimedia.org/w/api.php")) return commons(url, post, r);
    return net_fetch_raw(url, post, r);
}
