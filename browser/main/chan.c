// browser/main/chan.c
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "chan.h"
#include "page.h"

#define OUT_MAX   (160 * 1024)
#define PER_PAGE  30

static void add(char *o, const char *f, ...) {
    size_t n = strlen(o);
    va_list ap;
    va_start(ap, f);
    if (n < OUT_MAX - 1) vsnprintf(o + n, OUT_MAX - n, f, ap);
    va_end(ap);
}
static const char *str(const cJSON *o, const char *k) {
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(o, k));
    return s ? s : "";
}
static long long num(const cJSON *o, const char *k) {
    const cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsNumber(v) ? (long long)v->valuedouble : 0;
}
// Comment HTML reduced to text and line breaks (its links are relative anchors)
static void comment(char *o, const char *s, int max) {
    for (int n = 0; *s && n < max; ) {
        if (*s == '<') {
            if (!strncmp(s, "<br", 3)) add(o, "<br>");
            const char *e = strchr(s, '>');
            if (!e) break;
            s = e + 1;
        } else { add(o, "%c", *s++); n++; }
    }
}
// Thumbnail that opens the preview page; right-click Download takes the full file from its i=
static void picture(char *o, const char *board, const cJSON *post, char *full, char *enc) {
    long long tim = num(post, "tim");
    if (!tim) return;
    char thumb[96];
    snprintf(thumb, sizeof(thumb), "https://i.4cdn.org/%s/%llds.jpg", board, tim);
    snprintf(full, 128, "https://i.4cdn.org/%s/%lld%.8s", board, tim, str(post, "ext"));
    url_encode(full, enc, 384);
    add(o, "<a href='" IMGVIEW_URL "?i=%s", enc);
    url_encode(thumb, enc, 384);
    add(o, "&amp;t=%s'><img src='%s' alt='image'></a><br>", enc, thumb);
}

int chan_fetch(const char *url, net_resp_t *r) {
    const char *p = strstr(url, "://boards.4chan.org/");
    if (!p) p = strstr(url, "://boards.4channel.org/");
    if (!p) return 0;
    p = strchr(p + 3, '/') + 1;
    char board[12];
    size_t bl = strcspn(p, "/?#");
    if (!bl || bl >= sizeof(board)) return 0;           // the front page stays as it is
    snprintf(board, sizeof(board), "%.*s", (int)bl, p);
    const char *t = strstr(p + bl, "/thread/"), *q = strstr(p + bl, "?p=");
    long long thread = t ? atoll(t + 8) : 0;
    int page = q ? atoi(q + 3) : 0;

    char *orig = heap_caps_malloc(URL_MAX + 128 + 384, MALLOC_CAP_SPIRAM);
    char *o = heap_caps_malloc(OUT_MAX, MALLOC_CAP_SPIRAM);
    if (!orig || !o) { free(orig); free(o); return 0; }
    char *full = orig + URL_MAX, *enc = full + 128;
    snprintf(orig, URL_MAX, "%s", url);                 // url may point into *r
    char api[96];
    if (thread) snprintf(api, sizeof(api), "https://a.4cdn.org/%s/thread/%lld.json", board, thread);
    else snprintf(api, sizeof(api), "https://a.4cdn.org/%s/catalog.json", board);
    o[0] = 0;
    add(o, "<title>/%s/</title><h3>/%s/</h3>", board, board);
    net_identity = 1;
    int ok = net_fetch_raw(api, NULL, r);
    net_identity = 0;
    cJSON *j = NULL, *it, *pg;
    if (!ok) add(o, "<p>4chan API: %s</p>", r->error);
    else {
        if (r->status == 200) j = cJSON_Parse(r->body);
        if (!j) add(o, "<p>4chan API: HTTP %d, %s</p>", r->status, strlen(r->body) ? "unreadable or too large" : "empty");
        free(r->body);
    }
    int i = 0, shown = 0;
    if (thread) {
        cJSON_ArrayForEach(it, cJSON_GetObjectItem(j, "posts")) {
            if (i++ < page * PER_PAGE) continue;
            if (shown++ >= PER_PAGE) break;
            add(o, "<p><b>%s %s</b> No.%lld</p><p>", str(it, "sub"), str(it, "name"), num(it, "no"));
            picture(o, board, it, full, enc);
            comment(o, str(it, "com"), 1200);
            add(o, "</p><hr>");
        }
    } else {
        cJSON_ArrayForEach(pg, j) {
            cJSON_ArrayForEach(it, cJSON_GetObjectItem(pg, "threads")) {
                if (i++ < page * PER_PAGE || shown > PER_PAGE) continue;
                if (shown++ >= PER_PAGE) continue;
                add(o, "<p>");
                picture(o, board, it, full, enc);
                add(o, "<a href='https://boards.4chan.org/%s/thread/%lld'>%s No.%lld</a> (%lld replies)<br>", board,
                    num(it, "no"), str(it, "sub"), num(it, "no"), num(it, "replies"));
                comment(o, str(it, "com"), 200);
                add(o, "</p><hr>");
            }
        }
    }
    cJSON_Delete(j);
    add(o, "<p>");
    char base[80];
    if (thread) snprintf(base, sizeof(base), "https://boards.4chan.org/%s/thread/%lld", board, thread);
    else snprintf(base, sizeof(base), "https://boards.4chan.org/%s/", board);
    if (page > 0) add(o, "<a href='%s?p=%d'>Prev</a> ", base, page - 1);
    if (shown > PER_PAGE) add(o, "<a href='%s?p=%d'>Next</a>", base, page + 1);
    add(o, "</p>");
    memset(r, 0, sizeof(*r));
    snprintf(r->url, sizeof(r->url), "%s", orig);
    snprintf(r->type, sizeof(r->type), "text/html");
    r->status = 200;
    r->body = o;
    r->len = strlen(o);
    free(orig);
    return 1;
}
