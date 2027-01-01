// browser/main/hub.c
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "download.h"
#include "hub.h"
#include "net.h"
#include "url.h"
#include "youtube.h"

#define OUT_MAX  (64 * 1024)
#define FEED_BUF (96 * 1024)
#define ITEMS    256               // links of the last few pages stay usable

typedef struct { unsigned serial; char url[DL_URL_MAX], title[96], ext[5]; } item_t;
static item_t *items;
static unsigned serial;
#define FAVS "/sdcard/browser/radio_favs.txt"

static void add(char *o, const char *f, ...) {
    size_t n = strlen(o);
    va_list ap;
    va_start(ap, f);
    if (n < OUT_MAX - 1) vsnprintf(o + n, OUT_MAX - n, f, ap);
    va_end(ap);
}
static void text(char *o, const char *s) {
    for (; s && *s; s++) {
        if (*s == '<') add(o, "&lt;");
        else if (*s == '&') add(o, "&amp;");
        else if (*s == '\'') add(o, "&#39;");
        else add(o, "%c", *s);
    }
}
static const char *str(const cJSON *o, const char *k) {
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(o, k));
    return s ? s : "";
}
static int unhex(char c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; }
static void decode(const char *s, char *out, size_t n) {           // query value, up to '&'
    size_t len = 0;
    for (; *s && *s != '&' && len + 1 < n; s++) {
        if (*s == '%' && s[1] && s[2]) { out[len++] = (char)(unhex(s[1]) << 4 | unhex(s[2])); s += 2; }
        else out[len++] = *s == '+' ? ' ' : *s;
    }
    out[len] = 0;
}

// One audio line with its two buttons
static void entry(char *o, const char *url, const char *title, const char *ext, const char *note) {
    if (!items || strlen(url) >= DL_URL_MAX) return;
    item_t *it = &items[++serial % ITEMS];
    it->serial = serial;
    snprintf(it->url, sizeof(it->url), "%s", url);
    snprintf(it->title, sizeof(it->title), "%s", *title ? title : "audio");
    snprintf(it->ext, sizeof(it->ext), "%s", ext);
    add(o, "<li>");
    text(o, it->title);
    add(o, " %s <a href='" AU_URL "play?n=%u'>[Play]</a> <a href='" AU_URL "save?n=%u'>[Download]</a>", note, serial, serial);
}

// One "url<TAB>name" per line. The file is rewritten through a temporary copy.
int hub_favorite(unsigned n, int keep) {
    const item_t *it = items ? &items[n % ITEMS] : NULL;
    if (!it || it->serial != n) return 0;
    char *line = heap_caps_malloc(DL_URL_MAX + 128, MALLOC_CAP_SPIRAM);
    FILE *in = fopen(FAVS, "r"), *out = line ? fopen(FAVS ".tmp", "w") : NULL;
    int ok = 0;
    if (out) {
        size_t k = strlen(it->url);
        while (in && fgets(line, DL_URL_MAX + 128, in))
            if (strncmp(line, it->url, k) || line[k] != '\t') fputs(line, out);
        if (keep) fprintf(out, "%s\t%s\n", it->url, it->title);
        ok = !ferror(out);
        ok = !fclose(out) && ok;
    }
    if (in) fclose(in);
    if (ok) { remove(FAVS); ok = !rename(FAVS ".tmp", FAVS); }
    free(line);
    return ok;
}

static void favorites(char *o) {
    FILE *f = fopen(FAVS, "r");
    char *line = heap_caps_malloc(DL_URL_MAX + 128, MALLOC_CAP_SPIRAM);
    int n = 0;
    add(o, "<h3>Favourite stations</h3><ul>");
    while (f && line && n < 60 && fgets(line, DL_URL_MAX + 128, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *name = strchr(line, '\t');
        if (!name) continue;
        *name++ = 0;
        entry(o, line, name, "mp3", "");
        add(o, " <a href='" AU_URL "unfav?n=%u'>[Remove]</a>", serial);
        n++;
    }
    add(o, "</ul>%s", n ? "" : "<p>None yet. Use [Fav] on a station.</p>");
    if (f) fclose(f);
    free(line);
}

int hub_item(unsigned n, char *url, size_t un, char *title, size_t tn, const char **ext) {
    const item_t *it = items ? &items[n % ITEMS] : NULL;
    if (!it || it->serial != n) return 0;
    snprintf(url, un, "%s", it->url);
    snprintf(title, tn, "%s", it->title);
    *ext = it->ext;
    return 1;
}

static cJSON *get_json(char *o, const char *url) {
    net_resp_t *r = heap_caps_malloc(sizeof(*r), MALLOC_CAP_SPIRAM);
    cJSON *j = NULL;
    if (!r) return NULL;
    net_identity = 1;
    net_timeout_ms = 8000;
    int ok = net_fetch_raw(url, NULL, r);
    net_identity = net_timeout_ms = 0;
    if (!ok) add(o, "<p>%s</p>", r->error);
    else {
        if (r->status == 200) j = cJSON_Parse(r->body);
        if (!j) add(o, "<p>HTTP %d, %s</p>", r->status, r->type);
        free(r->body);
    }
    free(r);
    return j;
}

static void home(char *o) {
    add(o, "<h2>Audio Hub</h2>"
        "<p><b>Podcasts</b></p><form action='" HUB_URL "p'><input name='q'><input type='submit' value='Search'></form>"
        "<p><b>Internet Archive</b></p><form action='" HUB_URL "a'><input name='q'><input type='submit' value='Search'></form>"
        "<p><b>Radio</b> (MP3, 128 kbps or less)</p><form action='" HUB_URL "r'>Name <input name='name'><br>"
        "Country <input name='country'><br>Language <input name='language'><br>Genre <input name='tag'><br>"
        "<input type='submit' value='Find stations'></form>"
        "<p><a href='" HUB_URL "r?'>Most played stations</a> | <a href='" HUB_URL "v'>Favourites</a> | "
        "<a href='about:history'>Downloads</a></p>");
}

static void podcasts(char *o, const char *q, char *url, char *enc) {
    snprintf(url, URL_MAX, "https://itunes.apple.com/search?media=podcast&entity=podcast&limit=15&term=%s", q);
    cJSON *j = get_json(o, url), *it;
    int n = 0;
    add(o, "<h3>Podcasts</h3><ul>");
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(j, "results")) {
        const char *feed = str(it, "feedUrl");
        if (!*feed) continue;
        url_encode(feed, enc, URL_MAX * 3);
        if (strlen(enc) > URL_MAX - 40) continue;
        add(o, "<li><a href='" HUB_URL "f?u=%s'>", enc);
        text(o, str(it, "collectionName"));
        add(o, "</a> ");
        text(o, str(it, "artistName"));
        n++;
    }
    add(o, "</ul>%s", n ? "" : "<p>No shows found.</p>");
    cJSON_Delete(j);
}

// Text of the first <name ...>text</name> in s, CDATA removed
static void element(const char *s, const char *name, char *out, size_t n) {
    out[0] = 0;
    char open[24];
    snprintf(open, sizeof(open), "<%s", name);
    const char *a = strstr(s, open);
    a = a ? strchr(a, '>') : NULL;
    if (!a) return;
    a++;
    int cdata = !strncmp(a, "<![CDATA[", 9);
    if (cdata) a += 9;
    const char *b = strstr(a, "]]>"), *c = strchr(a, '<');
    const char *end = cdata ? b : c;
    size_t len = 0;                                     // the common XML entities become plain text
    static const struct { const char *from; char to; } E[] = { { "&amp;", '&' }, { "&apos;", '\'' },
        { "&#39;", '\'' }, { "&quot;", '"' }, { "&lt;", '<' }, { "&gt;", '>' } };
    while (end && a < end && len + 1 < n) {
        char c = *a;
        int skip = 1;
        for (int i = 0; c == '&' && i < 6; i++)
            if (!strncmp(a, E[i].from, strlen(E[i].from))) { c = E[i].to; skip = (int)strlen(E[i].from); break; }
        out[len++] = c;
        a += skip;
    }
    out[len] = 0;
}

// RSS of any size: read in pieces, handle one <item> at a time, stop after 30
static void feed(char *o, const char *link, char *url) {
    char err[64] = "", title[96], dur[16], type[24];
    char *buf = heap_caps_malloc(FEED_BUF + 1, MALLOC_CAP_SPIRAM);
    dl_stream_t *s = buf ? dl_open(link, NULL, &cancel_load, err, sizeof(err)) : NULL;
    if (!s) { add(o, "<p>Feed: %s</p>", err); free(buf); return; }
    add(o, "<h3>Episodes</h3><ul>");
    int len = 0, n = 0, got = 1;
    while (n < 30 && got > 0 && !cancel_load) {
        got = dl_read(s, buf + len, FEED_BUF - len);
        if (got > 0) len += got;
        buf[len] = 0;
        char *p = buf, *a, *b;
        while (n < 30 && (a = strstr(p, "<item")) != NULL && (b = strstr(a, "</item>")) != NULL) {
            *b = 0;
            const char *enc = strstr(a, "<enclosure"), *u = enc ? strstr(enc, "url=") : NULL;
            const char *close = enc ? strchr(enc, '>') : NULL;
            if (u && close && u < close && (u[4] == '"' || u[4] == '\'')) {
                size_t k = 0;
                for (const char *c = u + 5; *c && *c != u[4] && k + 1 < DL_URL_MAX; c++) {
                    url[k++] = *c;
                    if (!strncmp(c, "&amp;", 5)) c += 4;
                }
                url[k] = 0;
                const char *ty = strstr(enc, "type=");
                snprintf(type, sizeof(type), "%.16s", ty && ty < close ? ty + 6 : "audio/mpeg");
                if (!strncmp(type, "audio", 5)) {
                    element(a, "title", title, sizeof(title));
                    element(a, "itunes:duration", dur, sizeof(dur));
                    entry(o, url, title, strstr(type, "mp4") || strstr(type, "m4a") ? "m4a" : "mp3", dur);
                    n++;
                }
            }
            p = b + 7;
        }
        len -= (int)(p - buf);
        memmove(buf, p, (size_t)len);
        if (len >= FEED_BUF) len = 0;                     // one enormous item: skip it
    }
    add(o, "</ul>");
    if (!n) add(o, "<p>No audio episodes found.</p>");
    dl_close(s);
    free(buf);
}

static void archive(char *o, const char *q, char *url) {
    snprintf(url, DL_URL_MAX, "https://archive.org/advancedsearch.php?q=%s+AND+mediatype%%3Aaudio"
             "&fl%%5B%%5D=identifier&fl%%5B%%5D=title&fl%%5B%%5D=creator&rows=15&output=json", q);
    cJSON *j = get_json(o, url), *it;
    add(o, "<h3>Internet Archive</h3><ul>");
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(cJSON_GetObjectItem(j, "response"), "docs")) {
        const char *id = str(it, "identifier");
        if (!*id) continue;
        add(o, "<li><a href='" HUB_URL "i?id=%s'>", id);
        text(o, *str(it, "title") ? str(it, "title") : id);
        add(o, "</a> ");
        text(o, str(it, "creator"));
    }
    add(o, "</ul>");
    cJSON_Delete(j);
}

static void archive_item(char *o, const char *id, char *url) {
    snprintf(url, DL_URL_MAX, "https://archive.org/metadata/%s/files", id);
    cJSON *j = get_json(o, url), *it;
    int n = 0;
    add(o, "<h3>%s</h3><ul>", id);
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(j, "result")) {
        const char *name = str(it, "name"), *dot = strrchr(name, '.');
        if (!dot || strcasecmp(dot, ".mp3") || n >= 60) continue;
        size_t k = (size_t)snprintf(url, DL_URL_MAX, "https://archive.org/download/%s/", id);
        for (const unsigned char *c = (const unsigned char *)name; *c && k + 4 < DL_URL_MAX; c++) {
            if ((*c < 128 && (strchr("-_.~/", *c) || (*c | 32) - 'a' < 26u || *c - '0' < 10u))) url[k++] = (char)*c;
            else k += (size_t)snprintf(url + k, 4, "%%%02X", *c);
        }
        url[k] = 0;
        entry(o, url, name, "mp3", "");
        n++;
    }
    add(o, "</ul>%s", n ? "" : "<p>No MP3 files in this item.</p>");
    cJSON_Delete(j);
}

// Radio Browser: mirrors are tried until one answers. q is the form's query string.
static void radio(char *o, const char *q, char *url) {
    static const char *const HOSTS[] = { "de1", "nl1", "at1", "all" };
    char args[400] = "", value[64], enc[200], note[64];
    static const char *const KEY[] = { "name", "country", "language", "tag" };
    for (int i = 0; i < 4; i++) {
        char want[12];
        snprintf(want, sizeof(want), "%s=", KEY[i]);
        const char *v = strstr(q, want);
        if (!v) continue;
        decode(v + strlen(want), value, sizeof(value));
        if (!value[0]) continue;
        url_encode(value, enc, sizeof(enc));
        const char *key = i == 1 && strlen(value) == 2 ? "countrycode" : KEY[i];    // "SY" or "Syria"
        size_t n = strlen(args);
        snprintf(args + n, sizeof(args) - n, "&%s=%s", key, enc);
    }
    const char *o_at = strstr(q, "&o=");
    int offset = o_at ? atoi(o_at + 3) : 0;
    cJSON *j = NULL, *it;
    for (int i = 0; i < 4 && !j && !cancel_load; i++) {
        snprintf(url, DL_URL_MAX, "https://%s.api.radio-browser.info/json/stations/search?codec=MP3&bitrateMax=128"
                 "&hidebroken=true&order=clickcount&reverse=true&limit=30&offset=%d%s", HOSTS[i], offset, args);
        j = get_json(o, url);
    }
    add(o, "<h3>Stations</h3><p><a href='" HUB_URL "'>New search</a></p><ul>");
    int n = 0;
    cJSON_ArrayForEach(it, j) {
        const cJSON *hls = cJSON_GetObjectItem(it, "hls"), *br = cJSON_GetObjectItem(it, "bitrate");
        const char *u = *str(it, "url_resolved") ? str(it, "url_resolved") : str(it, "url");
        if (!*u || (hls && hls->valueint)) continue;
        snprintf(note, sizeof(note), "(%.24s %dk)", str(it, "countrycode"), br ? br->valueint : 0);
        entry(o, u, str(it, "name"), "mp3", note);
        add(o, " <a href='" AU_URL "fav?n=%u'>[Fav]</a>", serial);
        n++;
    }
    add(o, "</ul>%s<p>", n ? "<p>Download records until you cancel it.</p>" : "<p>No stations found.</p>");
    char base[300];                                     // the search without its offset
    const char *from = *q == '?' ? q + 1 : q;
    snprintf(base, sizeof(base), "%.*s", o_at ? (int)(o_at > from ? o_at - from : 0) : (int)strlen(from), from);
    if (offset >= 30) add(o, "<a href='" HUB_URL "r?%s&amp;o=%d'>Prev</a> ", base, offset - 30);
    if (cJSON_GetArraySize(j) >= 30) add(o, "<a href='" HUB_URL "r?%s&amp;o=%d'>Next</a>", base, offset + 30);
    add(o, "</p>");
    cJSON_Delete(j);
}

// .m3u / .pls: every http line is a stream
static void playlist(char *o, const char *link, char *url) {
    net_resp_t *r = heap_caps_malloc(sizeof(*r), MALLOC_CAP_SPIRAM);
    int n = 0;
    net_timeout_ms = 8000;
    int ok = r && net_fetch_raw(link, NULL, r);
    net_timeout_ms = 0;
    add(o, "<h3>Playlist</h3><ul>");
    if (ok) {
        if (strstr(r->body, "#EXT-X-")) add(o, "<li>HLS playlists are not supported.");
        else for (const char *p = r->body; n < 40 && (p = strstr(p, "http")) != NULL;) {
            size_t k = strcspn(p, "\r\n\"<");
            if (k < DL_URL_MAX && (p == r->body || p[-1] == '\n' || p[-1] == '=')) {
                snprintf(url, DL_URL_MAX, "%.*s", (int)k, p);
                entry(o, url, url, "mp3", "");
                n++;
            }
            p += k ? k : 1;
        }
        free(r->body);
    }
    add(o, "</ul>%s", n ? "" : "<p>No streams in this playlist.</p>");
    free(r);
}

static void *alloc_ps(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }

char *hub_page(const char *url) {
    cJSON_Hooks h = { .malloc_fn = alloc_ps, .free_fn = free };
    cJSON_InitHooks(&h);
    if (!items) items = heap_caps_calloc(ITEMS, sizeof(*items), MALLOC_CAP_SPIRAM);
    char *o = alloc_ps(OUT_MAX);
    char *tmp = alloc_ps(DL_URL_MAX * 2 + URL_MAX * 3);
    if (!o || !tmp) { free(o); free(tmp); return NULL; }
    char *work = tmp, *arg = tmp + DL_URL_MAX, *enc = tmp + DL_URL_MAX * 2;
    o[0] = 0;
    add(o, "<title>Audio Hub</title>");
    const char *p = url + strlen(HUB_URL), *v = strchr(p, '=');
    v = v ? v + 1 : "";
    if (p[0] == 'p') podcasts(o, v, work, enc);
    else if (p[0] == 'f') { decode(v, arg, DL_URL_MAX); feed(o, arg, work); }
    else if (p[0] == 'a') archive(o, v, work);
    else if (p[0] == 'i') { decode(v, arg, 200); archive_item(o, arg, work); }
    else if (p[0] == 'r') radio(o, p + 1, work);
    else if (p[0] == 'v') favorites(o);
    else if (p[0] == 'm') { decode(v, arg, DL_URL_MAX); playlist(o, arg, work); }
    else home(o);
    free(tmp);
    return o;
}
