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

static void *alloc_ps(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }

// 4chan.org itself: every board, grouped
static int boards(const char *url, net_resp_t *r) {
    static const struct { const char *name, *list; } G[] = {
        { "Japanese Culture", " a c w m cgl cm f n jp vt " }, { "Video Games", " v vg vm vmg vp vr vrpg vst " },
        { "Interests", " co g tv k o an tg sp xs pw xqa his int out toy sci " },
        { "Creative", " i po p ck ic wg lit mu fa 3 gd diy wsg qst " },
        { "Other", " biz trv fit x adv lgbt mlp news wsr vip " },
        { "Adult", " s hc hm h e u d y t hr gif aco r b r9k pol bant soc s4s " } };
    char *orig = heap_caps_malloc(URL_MAX, MALLOC_CAP_SPIRAM), *o = heap_caps_malloc(OUT_MAX, MALLOC_CAP_SPIRAM);
    if (!orig || !o) { free(orig); free(o); return 0; }
    snprintf(orig, URL_MAX, "%s", url);
    o[0] = 0;
    add(o, "<title>4chan</title><h3>4chan boards</h3>");
    net_identity = 1;
    int ok = net_fetch_raw("https://a.4cdn.org/boards.json", NULL, r);
    net_identity = 0;
    cJSON *j = NULL, *it;
    if (!ok) add(o, "<p>%s</p>", r->error);
    else {
        if (r->status == 200) j = cJSON_Parse(r->body);
        if (!j) add(o, "<p>HTTP %d</p>", r->status);
        free(r->body);
    }
    for (int g = 0; j && g < 6; g++) {
        add(o, "<p><b>%s</b></p><p>", G[g].name);
        cJSON_ArrayForEach(it, cJSON_GetObjectItem(j, "boards")) {
            char key[16];
            snprintf(key, sizeof(key), " %.10s ", str(it, "board"));
            int in = strstr(G[g].list, key) != NULL;
            if (g == 4 && !in) {                        // anything new lands in Other
                in = 1;
                for (int k = 0; k < 6; k++) if (strstr(G[k].list, key)) in = 0;
            }
            if (in) add(o, "<a href='https://boards.4chan.org/%s/'>/%s/ - %s</a><br>", str(it, "board"), str(it, "board"), str(it, "title"));
        }
        add(o, "</p>");
    }
    cJSON_Delete(j);
    memset(r, 0, sizeof(*r));
    snprintf(r->url, sizeof(r->url), "%s", orig);
    snprintf(r->type, sizeof(r->type), "text/html");
    r->status = 200;
    r->body = o;
    r->len = strlen(o);
    free(orig);
    return 1;
}

int chan_fetch(const char *url, net_resp_t *r) {
    cJSON_Hooks hooks = { .malloc_fn = alloc_ps, .free_fn = free };
    const char *h = strstr(url, "://");
    if (h) {
        h += 3;
        if (!strncmp(h, "www.", 4)) h += 4;
        if (!strncmp(h, "4chan.org", 9) && (!h[9] || !strcmp(h + 9, "/")) ) { cJSON_InitHooks(&hooks); return boards(url, r); }
        if ((!strncmp(h, "boards.4chan.org", 16) && (!h[16] || !strcmp(h + 16, "/")))) { cJSON_InitHooks(&hooks); return boards(url, r); }
    }
    cJSON_InitHooks(&hooks);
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
