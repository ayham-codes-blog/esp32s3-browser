// browser/main/imgsearch.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "imgsearch.h"
#include "storage.h"

static const char *const HOSTS[] = {
    "https://searx.be", "https://priv.au", "https://search.inetol.net",
    "https://searx.tiekoetter.com", "https://baresearch.org",
};
#define NHOSTS ((int)(sizeof(HOSTS) / sizeof(HOSTS[0])))

static int searx_good(const net_resp_t *r) {
    return r->status == 200 && r->len && (strstr(r->body, "\"img_src\"") || strstr(r->body, "image_thumbnail"));
}

static int searx(const char *url, const char *post, net_resp_t *r) {
    const char *path = strstr(url, "/search?");
    char *next = heap_caps_malloc(URL_MAX, MALLOC_CAP_SPIRAM);
    int ok = net_fetch_raw(url, post, r);
    for (int i = -1; next && i < NHOSTS && !cancel_load && !(ok && searx_good(r)); i++) {
        const char *host = i < 0 ? settings.searx : HOSTS[i];       // your own host first
        if (!strncmp(url, host, strlen(host))) continue;
        snprintf(next, URL_MAX, "%s%s", host, path);
        if (ok) free(r->body);
        ok = net_fetch_raw(next, post, r);
    }
    free(next);
    return ok;            // if every host failed, the page shows the last status or error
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
        if (n >= 3 && !(w == q + 11 && w + n == tail)) {
            snprintf(next, URL_MAX, "%.*s%.*s%s", (int)(q + 11 - url), url, (int)n, w, tail);
            free(r->body);
            ok = net_fetch_raw(next, post, r);
        }
        w += n;
        while (*w == '+') w++;
        if (!strncmp(w, "%20", 3)) w += 3;
    }
    free(next);
    return ok;
}

int imgsearch_fetch(const char *url, const char *post, net_resp_t *r) {
    if (strstr(url, "/search?") && strstr(url, "categories=images")) return searx(url, post, r);
    if (strstr(url, "commons.wikimedia.org/w/api.php")) return commons(url, post, r);
    return net_fetch_raw(url, post, r);
}
