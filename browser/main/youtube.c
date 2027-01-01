// browser/main/youtube.c
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "net.h"
#include "storage.h"
#include "youtube.h"

// Public instances come and go and YouTube blocks many; your own host (piped: / invidious:) goes first
static const char *const PIPED[] = { "https://api.piped.private.coffee", "https://pipedapi.kavin.rocks",
                                     "https://pipedapi.adminforge.de" };
static const char *const INVID[] = { "https://inv.thepixora.com", "https://inv.nadeko.net", "https://invidious.nerdvpn.de" };
// report: one line per host that failed

#define FMT_MAX 12
#define OUT_MAX (32 * 1024)
typedef struct { char url[DL_URL_MAX], codec[8]; int kbps; long long size; } fmt_t;
static fmt_t *fmt;
static int nfmt;
static char fmt_id[16], fmt_title[96];

static char report[900];
static void add(char *o, const char *f, ...) {
    size_t max = o == report ? sizeof(report) : OUT_MAX;
    size_t n = strlen(o);
    va_list ap;
    va_start(ap, f);
    if (n < max - 1) vsnprintf(o + n, max - n, f, ap);
    va_end(ap);
}
static void text(char *o, const char *s) {
    for (; s && *s; s++) {
        if (*s == '<') add(o, "&lt;");
        else if (*s == '&') add(o, "&amp;");
        else add(o, "%c", *s);
    }
}
static const char *str(const cJSON *o, const char *k) {
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(o, k));
    return s ? s : "";
}
static long long num(const cJSON *o, const char *k) {          // Invidious sends some numbers as text
    const cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsNumber(v) ? (long long)v->valuedouble : cJSON_IsString(v) ? atoll(v->valuestring) : 0;
}

// Tries your own host, then the built-in ones, briefly. need = the key a useful reply has.
static cJSON *api(const char *own, const char *const *list, const char *path, const char *need, char *host, size_t hn) {
    net_resp_t *r = heap_caps_malloc(sizeof(*r), MALLOC_CAP_SPIRAM);
    char *url = heap_caps_malloc(URL_MAX, MALLOC_CAP_SPIRAM);
    cJSON *j = NULL;
    for (int i = -1; r && url && i < 3 && !j && !cancel_load; i++) {
        const char *h = i < 0 ? own : list[i];
        if (!*h) continue;
        snprintf(url, URL_MAX, "%s%s", h, path);
        snprintf(host, hn, "%s", h);
        net_timeout_ms = 6000;
        int ok = net_fetch_raw(url, NULL, r);
        net_timeout_ms = 0;
        if (!ok) { add(report, "<br>%s: %s", h, r->error); continue; }
        if (r->status == 200) j = cJSON_Parse(r->body);
        free(r->body);
        cJSON *first = cJSON_IsArray(j) ? cJSON_GetArrayItem(j, 0) : j;
        if (j && !cJSON_GetObjectItem(first, need)) { cJSON_Delete(j); j = NULL; }
        if (!j) add(report, "<br>%s: HTTP %d, no usable data", h, r->status);
    }
    free(r);
    free(url);
    return j;
}

static void search_page(char *o, const char *q) {
    char path[640], host[128] = "";
    snprintf(path, sizeof(path), "/search?q=%s&filter=music_songs", q);
    cJSON *j = api(settings.piped, PIPED, path, "items", host, sizeof(host));
    cJSON *list = cJSON_GetObjectItem(j, "items");
    if (!cJSON_GetArraySize(list)) {
        cJSON_Delete(j);
        snprintf(path, sizeof(path), "/api/v1/search?q=%s&type=video", q);
        j = api(settings.invid, INVID, path, "videoId", host, sizeof(host));
        list = j;
    }
    if (!j) { add(o, "<p>No host worked:%s</p>", report); return; }
    add(o, "<p>Answered by %s</p><ul>", host);
    cJSON *it;
    cJSON_ArrayForEach(it, list) {
        const char *id = str(it, "videoId"), *watch = strstr(str(it, "url"), "v=");
        if (!*id && watch) id = watch + 2;
        if (strlen(id) != 11) continue;
        add(o, "<li><a href='" YT_URL "v?id=%s'>", id);
        text(o, str(it, "title"));
        add(o, "</a> ");
        text(o, *str(it, "author") ? str(it, "author") : str(it, "uploaderName"));
    }
    add(o, "</ul>");
    cJSON_Delete(j);
}

static int rank(const fmt_t *f) { return (!strcmp(f->codec, "m4a") ? 100000 : 0) + f->kbps; }
static int cmp(const void *a, const void *b) { return rank(b) - rank(a); }

static void formats_page(char *o, const char *id) {
    char path[64], host[128] = "";
    if (!fmt) fmt = heap_caps_calloc(FMT_MAX, sizeof(*fmt), MALLOC_CAP_SPIRAM);
    if (!fmt) return;
    nfmt = 0;
    fmt_id[0] = 0;
    snprintf(path, sizeof(path), "/streams/%s", id);
    cJSON *j = api(settings.piped, PIPED, path, "audioStreams", host, sizeof(host));
    cJSON *list = cJSON_GetObjectItem(j, "audioStreams");
    if (!cJSON_GetArraySize(list)) {
        cJSON_Delete(j);
        snprintf(path, sizeof(path), "/api/v1/videos/%s?local=true", id);    // proxied: URLs work from your IP
        j = api(settings.invid, INVID, path, "adaptiveFormats", host, sizeof(host));
        list = cJSON_GetObjectItem(j, "adaptiveFormats");
    }
    cJSON *it;
    cJSON_ArrayForEach(it, list) {
        const char *type = *str(it, "mimeType") ? str(it, "mimeType") : str(it, "type");
        const char *u = str(it, "url");
        if (nfmt >= FMT_MAX || strncmp(type, "audio/", 6) || !*u) continue;
        fmt_t *f = &fmt[nfmt];
        if (snprintf(f->url, DL_URL_MAX, "%s%s", *u == '/' ? host : "", u) >= DL_URL_MAX) continue;
        snprintf(f->codec, sizeof(f->codec), "%s",
                 strstr(type, "mp4") ? "m4a" : strstr(type, "mpeg") ? "mp3" : "webm");
        f->kbps = (int)(num(it, "bitrate") / 1000);
        f->size = num(it, "contentLength") > 0 ? num(it, "contentLength") : num(it, "clen");
        nfmt++;
    }
    qsort(fmt, nfmt, sizeof(*fmt), cmp);
    snprintf(fmt_title, sizeof(fmt_title), "%s", *str(j, "title") ? str(j, "title") : id);
    cJSON_Delete(j);
    if (!nfmt) { add(o, "<p>No audio formats.%s</p>", report); return; }
    snprintf(fmt_id, sizeof(fmt_id), "%s", id);
    add(o, "<h3>");
    text(o, fmt_title);
    add(o, "</h3><p>Answered by %s</p><ul>", host);
    for (int i = 0; i < nfmt; i++) {
        add(o, "<li>%s %d kbps %lld KB ", fmt[i].codec, fmt[i].kbps, fmt[i].size / 1024);
        if (strcmp(fmt[i].codec, "webm")) add(o, "<a href='" AU_URL "play?id=%s&n=%d'>[Stream]</a> ", id, i);
        else add(o, "(save only) ");
        add(o, "<a href='" AU_URL "save?id=%s&n=%d'>[Save to SD]</a>", id, i);
    }
    add(o, "</ul>");
}

char *youtube_page(const char *url) {
    static int hooked;
    if (!hooked) {                                              // keep JSON trees out of internal RAM
        static cJSON_Hooks h;
        extern void *youtube_alloc(size_t n);
        h.malloc_fn = youtube_alloc;
        h.free_fn = free;
        cJSON_InitHooks(&h);
        hooked = 1;
    }
    char *o = heap_caps_malloc(OUT_MAX, MALLOC_CAP_SPIRAM);
    if (!o) return NULL;
    o[0] = report[0] = 0;
    add(o, "<title>YouTube audio</title>");
    const char *p = url + strlen(YT_URL);
    if (!strncmp(p, "s?q=", 4)) search_page(o, p + 4);
    else if (!strncmp(p, "v?id=", 5) && strlen(p + 5) == 11) formats_page(o, p + 5);
    else if (!strncmp(p, "d?u=", 4))
        add(o, "<p>Audio link</p><p><a href='" AU_URL "play?u=%s'>[Stream]</a> "
               "<a href='" AU_URL "save?u=%s'>[Save to SD]</a></p>", p + 4, p + 4);
    return o;
}

void *youtube_alloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }

int youtube_format(const char *id, int i, char *url, char *title, size_t tn, const char **ext) {
    if (!fmt || strcmp(id, fmt_id) || i < 0 || i >= nfmt) return 0;
    snprintf(url, DL_URL_MAX, "%s", fmt[i].url);
    snprintf(title, tn, "%s", fmt_title);
    *ext = fmt[i].codec;
    return 1;
}
