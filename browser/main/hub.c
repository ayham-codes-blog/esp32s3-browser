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
    if (!ok) { if (o) add(o, "<p>%s</p>", r->error); }
    else {
        if (r->status == 200) j = cJSON_Parse(r->body);
        if (!j && o) add(o, "<p>HTTP %d, %s</p>", r->status, r->type);
        free(r->body);
    }
    free(r);
    return j;
}

static void home(char *o) {
    add(o, "<h2>Audio Hub</h2>"
        "<p><b>Podcasts</b></p><form action='" HUB_URL "p'><input name='q'><input type='submit' value='Search'></form>"
        "<p><b>Internet Archive</b></p><form action='" HUB_URL "a'><input name='q'><input type='submit' value='Search'></form>"
        "<p><b>Radio</b> - <a href='" HUB_URL "v2?l=0'>Browse by language</a> or search (MP3, 128 kbps or less)</p><form action='" HUB_URL "r'>Name <input name='name'><br>"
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
                    if (!strncmp(c, "&amp;", 5) || !strncmp(c, "&#38;", 5)) c += 4;
                    else if (!strncmp(c, "&#x26;", 6)) c += 5;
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
    add(o, "</ul><p><a href='" HUB_URL "t'>Transfer log</a></p>");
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

// The file list can be megabytes: read it in pieces and parse one {...} at a time
static void archive_item(char *o, const char *id, char *url) {
    enum { OBJ = 8192 };
    char err[64] = "", *buf = heap_caps_malloc(2048 + OBJ, MALLOC_CAP_SPIRAM);
    snprintf(url, DL_URL_MAX, "https://archive.org/metadata/%s/files", id);
    dl_stream_t *s = buf ? dl_open(url, NULL, &cancel_load, err, sizeof(err)) : NULL;
    add(o, "<h3>%s</h3><ul>", id);
    char *obj = buf ? buf + 2048 : NULL;
    int n = 0, depth = 0, quote = 0, escape = 0, len = 0, got;
    while (s && n < 60 && (got = dl_read(s, buf, 2048)) > 0) {
        for (int i = 0; i < got && n < 60; i++) {
            char c = buf[i];
            if (depth >= 2 && len < OBJ - 1) obj[len++] = c;
            if (quote) { if (escape) escape = 0; else if (c == '\\') escape = 1; else if (c == '"') quote = 0; continue; }
            if (c == '"') quote = 1;
            else if (c == '{') { if (++depth == 2) { len = 0; obj[len++] = c; } }
            else if (c == '}' && depth-- == 2) {
                obj[len] = 0;
                cJSON *it = len < OBJ - 1 ? cJSON_Parse(obj) : NULL;
                const char *name = str(it, "name"), *dot = strrchr(name, '.');
                if (dot && !strcasecmp(dot, ".mp3")) {
                    size_t k = (size_t)snprintf(url, DL_URL_MAX, "https://archive.org/download/%s/", id);
                    for (const unsigned char *p = (const unsigned char *)name; *p && k + 4 < DL_URL_MAX; p++) {
                        if (*p < 128 && (strchr("-_.~/", *p) || (*p | 32) - 'a' < 26u || *p - '0' < 10u)) url[k++] = (char)*p;
                        else k += (size_t)snprintf(url + k, 4, "%%%02X", *p);
                    }
                    url[k] = 0;
                    entry(o, url, name, "mp3", "");
                    n++;
                }
                cJSON_Delete(it);
            }
        }
    }
    add(o, "</ul>");
    if (!s) add(o, "<p>Archive: %s</p>", err);
    else if (!n) add(o, "<p>No MP3 files in this item.</p>");
    add(o, "<p><a href='" HUB_URL "t'>Transfer log</a></p>");
    dl_close(s);
    free(buf);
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

// ---------- the Radio view ----------
static const struct { const char *label, *query; } LANG[] = {
    { "English", "english" }, { "العربية", "arabic" }, { "Japanese", "japanese" }, { "Chinese", "chinese" } };
static const struct { const char *label, *tags; } CAT[] = {
    { "All Top", "" }, { "Anime", "anime" }, { "Cartoon", "cartoon" }, { "News", "news" }, { "Music", "music" },
    { "Talk/Culture", "talk,culture" }, { "Science/Tech", "science,technology" }, { "Sports", "sports" } };
typedef struct { char key[24]; char *html; int more; } page_cache_t;
#define CACHE 32
static page_cache_t cache[CACHE];
static int cache_next;

// Fonts hold ASCII and Arabic only. A name mostly in other letters gets a readable stand-in.
static void label(const char *in, const char *host, int number, char *out, size_t n) {
    size_t len = 0, other = 0, total = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        if (*p >= 0xE0) other++;
        if ((*p & 0xC0) != 0x80) total++;
        if (*p < 128 && len + 1 < n) out[len++] = (char)*p;
    }
    out[len] = 0;
    if (other * 3 < total) snprintf(out, n, "%s", in);
    else if (len < 4) {
        const char *h = strstr(host, "://");
        h = h ? h + 3 : host;
        snprintf(out, n, "Station %d - %.*s", number, (int)strcspn(h, "/:"), h);
    }
}

// One query; lines "url<TAB>name<TAB>note" appended, duplicates skipped
static int query(const char *lang, const char *tag, int offset, int bitrate, char *list, int have, char *url) {
    static const char *const HOSTS[] = { "de1", "nl1", "at1", "all" };
    char cap[24] = "";
    if (bitrate) snprintf(cap, sizeof(cap), "&bitrateMax=%d", bitrate);
    cJSON *j = NULL, *it;
    for (int i = 0; i < 4 && !j && !cancel_load; i++) {
        snprintf(url, DL_URL_MAX, "https://%s.api.radio-browser.info/json/stations/search?language=%s&codec=MP3%s"
                 "&hidebroken=true&order=clickcount&reverse=true&limit=25&offset=%d%s%s", HOSTS[i], lang, cap, offset,
                 *tag ? "&tag=" : "", tag);
        j = get_json(NULL, url);
    }
    cJSON_ArrayForEach(it, j) {
        const cJSON *hls = cJSON_GetObjectItem(it, "hls"), *br = cJSON_GetObjectItem(it, "bitrate");
        const char *u = *str(it, "url_resolved") ? str(it, "url_resolved") : str(it, "url");
        if (!*u || (hls && hls->valueint) || strlen(u) > 400 || strchr(u, '\t') || strstr(list, u) || have >= 25) continue;
        char name[80];
        label(str(it, "name"), u, offset + have + 1, name, sizeof(name));
        for (char *p = name; *p; p++) if (*p == '\t' || *p == '\n' || *p == '\r') *p = ' ';
        size_t n = strlen(list);
        snprintf(list + n, OUT_MAX - n, "%s\t%s\t(%.2s %dk)\n", u, name, str(it, "countrycode"), br ? br->valueint : 0);
        have++;
    }
    cJSON_Delete(j);
    return j ? have : -1 - have;
}

// The station list of one view: PSRAM cache, then the network, then the copy on the card
static const char *stations(int l, int c, int offset, int refresh, int *count, char *url) {
    char key[24];
    snprintf(key, sizeof(key), "%d_%d_%d", l, c, offset);
    for (int i = 0; i < CACHE; i++)
        if (cache[i].html && !strcmp(cache[i].key, key)) {
            if (!refresh) { *count = cache[i].more; return cache[i].html; }
            cache[i].key[0] = 0;
        }
    char *list = heap_caps_calloc(1, OUT_MAX, MALLOC_CAP_SPIRAM), path[64];
    if (!list) return NULL;
    snprintf(path, sizeof(path), "/sdcard/browser/radio_%s.txt", key);
    int have = 0;
    char tags[32];
    for (int bitrate = 128; bitrate >= 0 && have >= 0 && have < 20; bitrate -= 128) {     // then without the cap
        snprintf(tags, sizeof(tags), "%s", CAT[c].tags);
        char *t = tags;
        do {
            char *comma = strchr(t, ',');
            if (comma) *comma = 0;
            have = query(LANG[l].query, t, offset, bitrate, list, have, url);
            t = comma ? comma + 1 : NULL;
        } while (t && have >= 0 && have < 25);
    }
    if (have < 0) have = -1 - have;                     // a request failed
    FILE *f;
    if (have) {
        if ((f = fopen(path, "w")) != NULL) { fputs(list, f); fclose(f); }
    } else if ((f = fopen(path, "r")) != NULL) {
        size_t n = fread(list, 1, OUT_MAX - 1, f);
        list[n] = 0;
        fclose(f);
        for (char *p = list; (p = strchr(p, '\n')) != NULL; p++) have++;
    }
    *count = have;
    if (!have) { free(list); return NULL; }
    page_cache_t *e = &cache[cache_next++ % CACHE];
    free(e->html);
    e->html = heap_caps_malloc(strlen(list) + 1, MALLOC_CAP_SPIRAM);
    if (e->html) { strcpy(e->html, list); strcpy(e->key, key); e->more = have; }
    free(list);
    return e->html;
}

static void radio_view(char *o, const char *q, char *url) {
    const char *a = strstr(q, "l="), *b = strstr(q, "c="), *d = strstr(q, "o=");
    int l = a ? atoi(a + 2) : 0, c = b ? atoi(b + 2) : 0, offset = d ? atoi(d + 2) : 0, count = 0;
    if (l < 0 || l > 3) l = 0;
    if (c < 0 || c > 7) c = 0;
    if (offset < 0) offset = 0;
    add(o, "<p>");
    for (int i = 0; i < 4; i++) {
        if (i == l) add(o, "<b>[%s]</b> ", LANG[i].label);
        else add(o, "<a href='" HUB_URL "v2?l=%d&amp;c=%d'>%s</a> ", i, c, LANG[i].label);
    }
    add(o, "</p><p>");
    for (int i = 0; i < 8; i++) {
        if (i == c) add(o, "<b>(%s)</b> ", CAT[i].label);
        else add(o, "<a href='" HUB_URL "v2?l=%d&amp;c=%d'>%s</a> ", l, i, CAT[i].label);
    }
    add(o, "</p><p><a href='" HUB_URL "v2?l=%d&amp;c=%d&amp;o=%d&amp;r=1'>Refresh</a> | <a href='" HUB_URL "v'>Favourites</a>"
           " | <a href='" HUB_URL "'>Search</a></p><ul>", l, c, offset);
    const char *list = stations(l, c, offset, strstr(q, "r=1") != NULL, &count, url);
    char *line = heap_caps_malloc(600, MALLOC_CAP_SPIRAM);
    for (const char *p = list; line && p && *p; ) {
        size_t n = strcspn(p, "\n");
        snprintf(line, 600, "%.*s", (int)n, p);
        char *name = strchr(line, '\t'), *note = name ? strchr(name + 1, '\t') : NULL;
        if (note) {
            *name++ = 0;
            *note++ = 0;
            entry(o, line, name, "mp3", note);
            add(o, " <a href='" AU_URL "fav?n=%u'>[Fav]</a>", serial);
        }
        p += n + (p[n] == '\n');
    }
    free(line);
    add(o, "</ul>%s<p>", count ? "" : "<p>No stations for this filter, or the directory did not answer.</p>");
    if (offset >= 25) add(o, "<a href='" HUB_URL "v2?l=%d&amp;c=%d&amp;o=%d'>Prev</a> ", l, c, offset - 25);
    if (count >= 20) add(o, "<a href='" HUB_URL "v2?l=%d&amp;c=%d&amp;o=%d'>Next</a>", l, c, offset + 25);
    add(o, "</p>");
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
    else if (p[0] == 'v' && p[1] == '2') radio_view(o, p + 2, work);
    else if (p[0] == 'v') favorites(o);
    else if (p[0] == 't') add(o, "<h3>Transfer log</h3><ul>%s</ul>", dl_trace());
    else if (p[0] == 'm') { decode(v, arg, DL_URL_MAX); playlist(o, arg, work); }
    else home(o);
    free(tmp);
    return o;
}
