// browser/main/youtube.c
// A stream is only offered after its first bytes were actually fetched; every refusal is listed.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "net.h"
#include "storage.h"
#include "youtube.h"

// Public instances come and go and YouTube blocks many; your own host (piped: / invidious:) goes first
static const char *const PIPED[] = { "https://api.piped.private.coffee", "https://pipedapi.kavin.rocks",
                                     "https://pipedapi.adminforge.de" };
static const char *const INVID[] = { "https://inv.thepixora.com", "https://inv.nadeko.net", "https://invidious.nerdvpn.de" };
#define NH 3
#define OUT_MAX (32 * 1024)
#define REP_MAX 2048

static char *report;
static char good_url[DL_URL_MAX], good_title[96], good_id[16], good_ext[8];
static volatile int autoplay;
static char stage[64];
static int via_resolver;
static void *alloc_ps(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }

const char *youtube_stage(void) { return stage; }

static void add(char *o, size_t max, const char *f, ...) {
    size_t n = strlen(o);
    va_list ap;
    va_start(ap, f);
    if (n < max - 1) vsnprintf(o + n, max - n, f, ap);
    va_end(ap);
}
static void text(char *o, const char *s) {
    for (; s && *s; s++) {
        if (*s == '<') add(o, OUT_MAX, "&lt;");
        else if (*s == '&') add(o, OUT_MAX, "&amp;");
        else add(o, OUT_MAX, "%c", *s);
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

static cJSON *api(const char *host, const char *path) {
    net_resp_t *r = heap_caps_malloc(sizeof(*r), MALLOC_CAP_SPIRAM);
    char *url = heap_caps_malloc(URL_MAX, MALLOC_CAP_SPIRAM);
    cJSON *j = NULL;
    if (r && url) {
        snprintf(url, URL_MAX, "%s%s", host, path);
        snprintf(stage, sizeof(stage), "Asking %.40s", host + 8);
        net_timeout_ms = 5000;
        int ok = net_fetch_raw(url, NULL, r);
        net_timeout_ms = 0;
        if (!ok) add(report, REP_MAX, "<li>%s: %s", host, r->error);
        else {
            if (r->status == 200) j = cJSON_Parse(r->body);
            if (!j) add(report, REP_MAX, "<li>%s: API HTTP %d, %.40s", host, r->status, r->type);
            free(r->body);
        }
    }
    free(r);
    free(url);
    return j;
}

// Fetches the first bytes of a stream. 1 = it really is audio we can decode.
static int probe(const char *host, const char *url, const char *ext) {
    char err[64] = "", head[12] = { 0 };
    snprintf(stage, sizeof(stage), "Testing stream %.40s", strncmp(host, "http", 4) ? host : host + 8);
    dl_stream_t *s = dl_open(url, NULL, &cancel_load, err, sizeof(err));
    if (!s) { add(report, REP_MAX, "<li>%s: stream %s", host, err); return 0; }
    int n = 0, got;
    while (n < 12 && (got = dl_read(s, head + n, 12 - n)) > 0) n += got;
    int ok = n == 12 && (!memcmp(head + 4, "ftyp", 4) || !memcmp(head, "ID3", 3) ||
                         (!strcmp(ext, "mp3") && (unsigned char)head[0] == 0xFF));
    if (!ok) add(report, REP_MAX, "<li>%s: stream is %.40s, not playable %s", host, dl_type(s), ext);
    dl_close(s);
    return ok;
}

static int offer(const char *host, const char *url, const char *ext) {
    if (cancel_load || strlen(url) >= DL_URL_MAX || !probe(host, url, ext)) return 0;
    snprintf(good_url, sizeof(good_url), "%s", url);
    snprintf(good_ext, sizeof(good_ext), "%s", ext);
    return 1;
}

// Best AAC (or MP3) entry of a format list; WebM/Opus cannot be decoded here
static int pick(const char *host, const cJSON *list) {
    const cJSON *it, *best = NULL;
    int score = -1, mp3 = 0;
    cJSON_ArrayForEach(it, list) {
        const char *type = *str(it, "mimeType") ? str(it, "mimeType") : str(it, "type");
        int m4a = !strncmp(type, "audio/mp4", 9), is3 = !strncmp(type, "audio/mpeg", 10);
        int kbps = (int)(num(it, "bitrate") / 1000);
        if ((!m4a && !is3) || !*str(it, "url")) continue;
        int sc = kbps > 170 ? 1 : kbps;                 // 128k is plenty for one small speaker
        if (sc > score) { score = sc; best = it; mp3 = is3; }
    }
    if (!best) { add(report, REP_MAX, "<li>%s: no AAC or MP3 format", host); return 0; }
    const char *u = str(best, "url");
    char *full = heap_caps_malloc(DL_URL_MAX * 2, MALLOC_CAP_SPIRAM);
    if (!full) return 0;
    snprintf(full, DL_URL_MAX * 2, "%s%s", *u == '/' ? host : "", u);
    int ok = offer(host, full, mp3 ? "mp3" : "m4a");
    free(full);
    return ok;
}

// ---------- YouTube's own player API ----------
typedef struct { char *buf; size_t len; } sink_t;
#define PLAYER_MAX (1024 * 1024)
static char visitor[200];

static esp_err_t collect(esp_http_client_event_t *e) {
    sink_t *s = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_DATA && s->len + e->data_len < PLAYER_MAX) {
        memcpy(s->buf + s->len, e->data, e->data_len);
        s->len += e->data_len;
    }
    return cancel_load ? ESP_FAIL : ESP_OK;
}

typedef struct { const char *name, *version, *ua, *extra; const char *num; } client_t;
static const client_t CLIENTS[] = {
    { "ANDROID_VR", "1.65.10", "com.google.android.apps.youtube.vr.oculus/1.65.10 (Linux; U; Android 12L; eureka-user "
      "Build/SQ3A.220605.009.A1) gzip", "\"deviceMake\":\"Oculus\",\"deviceModel\":\"Quest 3\",\"androidSdkVersion\":32,"
      "\"osName\":\"Android\",\"osVersion\":\"12L\",", "28" },
    { "IOS", "21.26.4", "com.google.ios.youtube/21.26.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)",
      "\"deviceMake\":\"Apple\",\"deviceModel\":\"iPhone16,2\",\"osName\":\"iPhone\",\"osVersion\":\"18.3.2.22D82\",", "5" },
    { "TVHTML5_SIMPLY_EMBEDDED_PLAYER", "2.0", "Mozilla/5.0 (SMART-TV; Linux; Tizen 6.5) AppleWebKit/537.36", "", "85" },
};

static int innertube(const char *id, const client_t *c) {
    char who[64];
    snprintf(who, sizeof(who), "youtube %s", c->name);
    snprintf(stage, sizeof(stage), "Asking YouTube (%.12s)", c->name);
    char *body = alloc_ps(2048);
    sink_t s = { alloc_ps(PLAYER_MAX), 0 };
    int ok = 0;
    if (!body || !s.buf) goto out;
    snprintf(body, 2048, "{\"context\":{\"client\":{\"clientName\":\"%s\",\"clientVersion\":\"%s\",%s\"hl\":\"en\","
             "\"visitorData\":\"%s\"}%s},"
             "\"videoId\":\"%s\",\"contentCheckOk\":true,\"racyCheckOk\":true}", c->name, c->version, c->extra, visitor,
             c->num[0] == '8' ? ",\"thirdParty\":{\"embedUrl\":\"https://www.youtube.com/\"}" : "", id);
    esp_http_client_config_t cfg = { .url = "https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
        .method = HTTP_METHOD_POST, .timeout_ms = 5000, .buffer_size = 4096, .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach, .user_agent = c->ua, .event_handler = collect, .user_data = &s };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) goto out;
    esp_http_client_set_header(h, "Content-Type", "application/json");
    esp_http_client_set_header(h, "Accept-Encoding", "identity");
    esp_http_client_set_header(h, "X-YouTube-Client-Name", c->num);
    esp_http_client_set_header(h, "X-YouTube-Client-Version", c->version);
    if (visitor[0]) esp_http_client_set_header(h, "X-Goog-Visitor-Id", visitor);
    esp_http_client_set_post_field(h, body, strlen(body));
    esp_err_t e = esp_http_client_perform(h);
    int code = esp_http_client_get_status_code(h);
    esp_http_client_cleanup(h);
    s.buf[s.len] = 0;
    if (e != ESP_OK) { add(report, REP_MAX, "<li>%s: %s", who, esp_err_to_name(e)); goto out; }
    cJSON *j = code == 200 ? cJSON_Parse(s.buf) : NULL;
    if (!j) { add(report, REP_MAX, "<li>%s: HTTP %d", who, code); goto out; }
    const char *v = str(cJSON_GetObjectItem(j, "responseContext"), "visitorData");
    if (*v && strlen(v) < sizeof(visitor)) strcpy(visitor, v);
    const cJSON *play = cJSON_GetObjectItem(j, "playabilityStatus"), *data = cJSON_GetObjectItem(j, "streamingData");
    const char *url = NULL;
    static const int WANT[] = { 140, 18 };          // AAC audio, else the ordinary 360p MP4
    for (int k = 0; k < 2 && !url; k++) {
        const cJSON *it;
        cJSON_ArrayForEach(it, cJSON_GetObjectItem(data, k ? "formats" : "adaptiveFormats"))
            if (num(it, "itag") == WANT[k] && *str(it, "url")) { url = str(it, "url"); break; }
    }
    if (url) {
        snprintf(good_title, sizeof(good_title), "%s", str(cJSON_GetObjectItem(j, "videoDetails"), "title"));
        ok = offer(who, url, "m4a");
    } else add(report, REP_MAX, "<li>%s: %.20s %.80s", who, str(play, "status"),
               *str(play, "reason") ? str(play, "reason") : "no direct audio link");
    cJSON_Delete(j);
out:
    free(body);
    free(s.buf);
    return ok;
}

// ---------- public mirrors, listed on the SD card so dead ones can be swapped ----------
#define HOSTS_FILE "/sdcard/browser/audio_hosts.txt"
#define MIRRORS 8
typedef struct { char kind, url[96]; } mirror_t;        // c = Cobalt, p = Piped, i = Invidious

static int mirrors(mirror_t *m) {
    FILE *f = fopen(HOSTS_FILE, "r");
    int n = 0;
    if (!f && (f = fopen(HOSTS_FILE, "w")) != NULL) {
        fputs("# one per line: piped|invidious|cobalt https://host\n", f);
        for (int i = 0; i < NH; i++) fprintf(f, "piped %s\ninvidious %s\n", PIPED[i], INVID[i]);
        fclose(f);
        f = fopen(HOSTS_FILE, "r");
    }
    if (f) {
        char line[128], kind[12];
        while (n < MIRRORS && fgets(line, sizeof(line), f))
            if (sscanf(line, "%11s %95s", kind, m[n].url) == 2 && (kind[0] == 'p' || kind[0] == 'i' || kind[0] == 'c'))
                m[n++].kind = kind[0];
        fclose(f);
    } else for (int i = 0; i < NH; i++) {               // no card: the built-in list
        m[n].kind = 'p'; snprintf(m[n++].url, sizeof(m->url), "%s", PIPED[i]);
        m[n].kind = 'i'; snprintf(m[n++].url, sizeof(m->url), "%s", INVID[i]);
    }
    return n;
}

// Cobalt: POST the video address, get back {"url": ...}
static int cobalt(const char *host, const char *id) {
    char body[160];
    snprintf(body, sizeof(body), "{\"url\":\"https://youtu.be/%s\",\"downloadMode\":\"audio\",\"audioFormat\":\"mp3\"}", id);
    sink_t s = { alloc_ps(PLAYER_MAX), 0 };
    esp_http_client_config_t cfg = { .url = host, .method = HTTP_METHOD_POST, .timeout_ms = 5000,
        .crt_bundle_attach = esp_crt_bundle_attach, .event_handler = collect, .user_data = &s };
    esp_http_client_handle_t h = s.buf ? esp_http_client_init(&cfg) : NULL;
    int ok = 0;
    if (h) {
        esp_http_client_set_header(h, "Content-Type", "application/json");
        esp_http_client_set_header(h, "Accept", "application/json");
        esp_http_client_set_post_field(h, body, strlen(body));
        esp_err_t e = esp_http_client_perform(h);
        int code = esp_http_client_get_status_code(h);
        esp_http_client_cleanup(h);
        s.buf[s.len] = 0;
        cJSON *j = e == ESP_OK ? cJSON_Parse(s.buf) : NULL;
        if (*str(j, "url")) ok = offer(host, str(j, "url"), "mp3");
        else add(report, REP_MAX, "<li>%s: cobalt HTTP %d, no link", host, code);
        cJSON_Delete(j);
    }
    free(s.buf);
    return ok;
}

static int resolve(const char *id) {
    good_title[0] = 0;
    via_resolver = 0;
    if (settings.resolver[0]) {                         // 1. your own helper
        char url[256];
        snprintf(url, sizeof(url), "%s/stream?id=%s", settings.resolver, id);
        if (offer("resolver", url, "mp3")) {
            strcpy(good_ext, "m4a");
            via_resolver = 1;
            return 1;
        }
    }
    static mirror_t m[MIRRORS];                         // 2. public mirrors
    int n = mirrors(m);
    char path[128];
    for (int i = -2; i < n && !cancel_load; i++) {
        const char *h = i == -2 ? settings.piped : i == -1 ? settings.invid : m[i].url;
        char kind = i == -2 ? 'p' : i == -1 ? 'i' : m[i].kind;
        if (!*h) continue;
        if (kind == 'c') { if (cobalt(h, id)) return 1; continue; }
        if (kind == 'p') snprintf(path, sizeof(path), "/streams/%s", id);
        else snprintf(path, sizeof(path), "/api/v1/videos/%s?local=true", id);
        cJSON *j = api(h, path);
        if (!j) continue;
        snprintf(good_title, sizeof(good_title), "%s", str(j, "title"));
        int ok = pick(h, cJSON_GetObjectItem(j, kind == 'p' ? "audioStreams" : "adaptiveFormats"));
        cJSON_Delete(j);
        if (ok) return 1;
    }
    for (int i = 0; i < 3 && !cancel_load; i++)         // 3. YouTube itself
        if (innertube(id, &CLIENTS[i])) return 1;
    return 0;
}

// Ordinary videos, not the music-only filter. q is already URL encoded.
static void search_page(char *o, const char *q) {
    char path[640];
    const char *host = "";
    cJSON *j = NULL, *list = NULL;
    for (int i = -1; i < NH * 2 && !cancel_load && !cJSON_GetArraySize(list); i++) {
        int piped = i < NH;
        host = i < 0 ? settings.piped : piped ? PIPED[i] : INVID[i - NH];
        if (!*host) continue;
        cJSON_Delete(j);
        if (piped) snprintf(path, sizeof(path), "/search?q=%s&filter=videos", q);
        else snprintf(path, sizeof(path), "/api/v1/search?q=%s&type=video", q);
        j = api(host, path);
        list = !j ? NULL : piped ? cJSON_GetObjectItem(j, "items") : j;
    }
    if (!cJSON_GetArraySize(list)) { add(o, OUT_MAX, "<p>No host returned results:</p><ul>%s</ul>", report); cJSON_Delete(j); return; }
    add(o, OUT_MAX, "<p>Results from %s</p><ul>", host);
    cJSON *it;
    cJSON_ArrayForEach(it, list) {
        const char *id = str(it, "videoId"), *watch = strstr(str(it, "url"), "v=");
        if (!*id && watch) id = watch + 2;
        if (strlen(id) != 11) continue;
        long long sec = num(it, "lengthSeconds") ? num(it, "lengthSeconds") : num(it, "duration");
        add(o, OUT_MAX, "<li><a href='" YT_URL "v?id=%s'>", id);
        text(o, str(it, "title"));
        add(o, OUT_MAX, "</a><br>");
        text(o, *str(it, "author") ? str(it, "author") : str(it, "uploaderName"));
        if (sec > 0) add(o, OUT_MAX, " | %lld:%02lld", sec / 60, sec % 60);
        add(o, OUT_MAX, " | %s", id);
    }
    add(o, OUT_MAX, "</ul>");
    cJSON_Delete(j);
}

static void video_page(char *o, const char *id) {
    autoplay = 0;
    good_id[0] = 0;
    if (!resolve(id)) {
        add(o, OUT_MAX, "<h3>No host would serve this video (%s)</h3><ul>%s</ul>", id, report);
        return;
    }
    snprintf(good_id, sizeof(good_id), "%s", id);
    if (!good_title[0]) snprintf(good_title, sizeof(good_title), "%s", id);
    add(o, OUT_MAX, "<h3>");
    text(o, good_title);
    add(o, OUT_MAX, "</h3><p><b>Starting playback</b> (%s). Volume and Stop are in Settings.</p>"
        "<p><a href='" AU_URL "play?id=%s&n=0'>[Play]</a> <a href='" AU_URL "save?id=%s&n=0'>[Download Audio]</a></p>",
        good_ext, id, id);
    if (report[0]) add(o, OUT_MAX, "<p>Skipped:</p><ul>%s</ul>", report);
    autoplay = 1;
}


char *youtube_page(const char *url) {
    static int hooked;
    if (!hooked) {                                              // keep JSON trees out of internal RAM
        cJSON_Hooks h = { .malloc_fn = alloc_ps, .free_fn = free };
        cJSON_InitHooks(&h);
        hooked = 1;
    }
    if (!report) report = alloc_ps(REP_MAX);
    char *o = alloc_ps(OUT_MAX);
    if (!o || !report) { free(o); return NULL; }
    o[0] = report[0] = 0;
    add(o, OUT_MAX, "<title>YouTube</title>");
    const char *p = url + strlen(YT_URL);
    if (!strncmp(p, "s?q=", 4)) search_page(o, p + 4);
    else if (!strncmp(p, "v?id=", 5) && strlen(p + 5) == 11) video_page(o, p + 5);
    else if (!strncmp(p, "d?u=", 4))
        add(o, OUT_MAX, "<p>Audio link</p><p><a href='" AU_URL "play?u=%s'>[Stream]</a> "
                        "<a href='" AU_URL "save?u=%s'>[Save to SD]</a></p>", p + 4, p + 4);
    stage[0] = 0;
    return o;
}

int youtube_format(const char *id, int i, char *url, char *title, size_t tn, const char **ext) {
    if (i || !good_id[0] || strcmp(id, good_id)) return 0;
    snprintf(url, DL_URL_MAX, "%s", good_url);
    snprintf(title, tn, "%s", good_title);
    *ext = good_ext;
    return 1;
}

int youtube_download(const char *id, char *url, char *title, size_t tn, const char **ext) {
    if (!youtube_format(id, 0, url, title, tn, ext)) return 0;
    if (via_resolver) {
        snprintf(url, DL_URL_MAX, "%s/download?id=%s&fmt=mp3", settings.resolver, id);
        *ext = "mp3";
    }
    return 1;
}

int youtube_autoplay(char *url, char *title, size_t tn) {
    if (!autoplay || cancel_load) return 0;
    autoplay = 0;
    snprintf(url, DL_URL_MAX, "%s", good_url);
    snprintf(title, tn, "%s", good_title);
    return 1;
}
