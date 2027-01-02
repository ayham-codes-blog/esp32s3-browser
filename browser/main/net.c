// browser/main/net.c - Wi-Fi (RAM only), HTTP(S), redirects, cookies, gzip/deflate
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "miniz.h"
#include "net.h"
#include "page.h"
#include "storage.h"
#include "imgsearch.h"
#include "youtube.h"
#include "search.h"
#include "hub.h"
#include "chan.h"
#include "js.h"

#define MAX_DOWNLOAD (768 * 1024)
#define MAX_PAGE     (1536 * 1024)
#define MAX_SAVE     (3 * 1024 * 1024)
#define MAX_COOKIES  96                 // all hosts together
#define HOST_COOKIES 16                 // per host
#define IMAGE_MS     10000              // per image attempt; weak Wi-Fi needs it
#define UA_BROWSER "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36"
#define UA_WIKI    "ESP32S3-Browser/2.5 (https://github.com/ayham-codes-blog/esp32s3-browser)"

typedef struct { char host[64], name[48], value[512]; uint8_t secure, host_only; unsigned seq; } cookie_t;
typedef struct { char location[URL_MAX], type[64], encoding[16], host[64]; int close, retry_after; } hdr_t;
typedef struct { char origin[96]; esp_http_client_handle_t c; int once; } conn_t;

volatile bool cancel_load;
int net_timeout_ms;
int net_identity;
static cookie_t *jar;
static unsigned jar_seq;
static conn_t conn;                      // one live connection, so only one TLS session holds memory
static char last_origin[96];             // origin of the previous request
static hdr_t *hdr;                       // used by the client's events; only the loader task fetches
static char doc_url[URL_MAX];           // last page fetched, for Referer
static int64_t wiki_at;                 // last Wikimedia image request
static EventGroupHandle_t events;
static int retries, wanted;

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED && wanted) {
        if (retries++ < 5) esp_wifi_connect();
        else xEventGroupSetBits(events, 2);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        retries = 0;
        xEventGroupSetBits(events, 1);
    }
}

void net_init(void) {
    jar = heap_caps_calloc(MAX_COOKIES, sizeof(cookie_t), MALLOC_CAP_SPIRAM);
    hdr = heap_caps_calloc(1, sizeof(*hdr), MALLOC_CAP_SPIRAM);
    events = xEventGroupCreate();
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.nvs_enable = 0;                                  // shared nvs is never opened
    esp_wifi_init(&cfg);
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, NULL);
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_start();
}

int net_scan(char ssid[][33], int max) {
    if (esp_wifi_scan_start(NULL, true) != ESP_OK) return 0;
    uint16_t n = 20;
    wifi_ap_record_t *ap = calloc(n, sizeof(*ap));
    if (!ap) return 0;
    int out = 0;
    if (esp_wifi_scan_get_ap_records(&n, ap) == ESP_OK) {
        for (int i = 0; i < n && out < max; i++) {
            int dup = !ap[i].ssid[0];
            for (int j = 0; j < out; j++) if (!strcmp(ssid[j], (char *)ap[i].ssid)) dup = 1;
            if (!dup) snprintf(ssid[out++], 33, "%s", (char *)ap[i].ssid);
        }
    }
    free(ap);
    return out;
}

int net_connect(const char *ssid, const char *pass) {
    wifi_config_t wc = { 0 };
    strncpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    strncpy((char *)wc.sta.password, pass, sizeof(wc.sta.password));
    wanted = 0;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    xEventGroupClearBits(events, 3);
    retries = 0;
    wanted = 1;
    esp_wifi_connect();
    return (xEventGroupWaitBits(events, 3, pdTRUE, pdFALSE, pdMS_TO_TICKS(20000)) & 1) != 0;
}

// ---------- cookies (session only) ----------
static int domain_match(const cookie_t *c, const char *host) {
    size_t h = strlen(host), d = strlen(c->host);
    if (!strcasecmp(c->host, host)) return 1;
    return !c->host_only && h > d && host[h - d - 1] == '.' && !strcasecmp(host + h - d, c->host);
}

static void cookie_store(const char *host, const char *line) {
    const char *eq = strchr(line, '=');
    if (!eq || eq == line) return;
    cookie_t c = { .host_only = 1 };
    snprintf(c.name, sizeof(c.name), "%.*s", (int)(eq - line), line);
    snprintf(c.value, sizeof(c.value), "%.*s", (int)strcspn(eq + 1, ";"), eq + 1);
    snprintf(c.host, sizeof(c.host), "%s", host);
    for (const char *p = strchr(line, ';'); p; p = strchr(p, ';')) {
        p++;
        while (*p == ' ') p++;
        if (!strncasecmp(p, "secure", 6)) c.secure = 1;
        else if (!strncasecmp(p, "domain=", 7)) {
            cookie_t d = c;
            p += 7;
            if (*p == '.') p++;
            snprintf(d.host, sizeof(d.host), "%.*s", (int)strcspn(p, ";"), p);
            d.host_only = 0;
            if (strchr(d.host, '.') && domain_match(&d, host)) c = d;   // only parents of this host
        }
    }
    int slot = -1, empty = -1, oldest = 0, host_oldest = -1, n = 0;
    for (int i = 0; i < MAX_COOKIES; i++) {
        if (!jar[i].name[0]) { if (empty < 0) empty = i; continue; }
        if (jar[i].seq < jar[oldest].seq) oldest = i;
        if (strcasecmp(jar[i].host, c.host)) continue;
        n++;
        if (host_oldest < 0 || jar[i].seq < jar[host_oldest].seq) host_oldest = i;
        if (!strcmp(jar[i].name, c.name)) slot = i;
    }
    if (slot < 0) slot = n >= HOST_COOKIES ? host_oldest : empty >= 0 ? empty : oldest;
    c.seq = ++jar_seq;
    jar[slot] = c;
}

static void cookie_header(const char *host, int https, char *out, size_t n) {
    size_t len = 0;
    out[0] = 0;
    for (int i = 0; i < MAX_COOKIES; i++) {
        cookie_t *c = &jar[i];
        if (!c->name[0] || (c->secure && !https) || !domain_match(c, host)) continue;
        size_t need = strlen(c->name) + strlen(c->value) + 4;
        if (len + need >= n) break;
        len += sprintf(out + len, "%s%s=%s", len ? "; " : "", c->name, c->value);
    }
}

static esp_err_t on_http(esp_http_client_event_t *e) {
    hdr_t *h = e->user_data;
    if (e->event_id != HTTP_EVENT_ON_HEADER) return ESP_OK;
    if (!strcasecmp(e->header_key, "Location")) snprintf(h->location, sizeof(h->location), "%s", e->header_value);
    else if (!strcasecmp(e->header_key, "Content-Type")) snprintf(h->type, sizeof(h->type), "%s", e->header_value);
    else if (!strcasecmp(e->header_key, "Content-Encoding")) snprintf(h->encoding, sizeof(h->encoding), "%s", e->header_value);
    else if (!strcasecmp(e->header_key, "Set-Cookie")) cookie_store(h->host, e->header_value);
    else if (!strcasecmp(e->header_key, "Connection")) h->close = !strcasecmp(e->header_value, "close");
    else if (!strcasecmp(e->header_key, "Retry-After")) h->retry_after = atoi(e->header_value);
    return ESP_OK;
}

// ---------- content decoding ----------
static int decompress(net_resp_t *r, const char *encoding) {
    const uint8_t *in = (const uint8_t *)r->body;
    size_t n = r->len;
    int flags = TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF;
    if (strstr(encoding, "gzip")) {
        if (n < 18 || in[0] != 0x1F || in[1] != 0x8B) return 0;
        int f = in[3];
        size_t p = 10;
        if (f & 4) p += 2 + in[10] + (in[11] << 8);
        if (f & 8) while (p < n && in[p++]) {}
        if (f & 16) while (p < n && in[p++]) {}
        if (f & 2) p += 2;
        if (p >= n) return 0;
        in += p;
        n -= p;
    } else if (strstr(encoding, "deflate")) {
        if (n > 2 && (in[0] & 0x0F) == 8 && ((in[0] << 8) | in[1]) % 31 == 0) flags |= TINFL_FLAG_PARSE_ZLIB_HEADER;
    } else {
        return 1;
    }
    uint8_t *out = heap_caps_malloc(MAX_PAGE + 1, MALLOC_CAP_SPIRAM);
    tinfl_decompressor *inf = heap_caps_malloc(sizeof(*inf), MALLOC_CAP_SPIRAM);
    int ok = 0;
    if (out && inf) {
        size_t used = n, got = MAX_PAGE;
        tinfl_init(inf);
        tinfl_status s = tinfl_decompress(inf, in, &used, out, out, &got, flags);
        if (s == TINFL_STATUS_DONE || (s == TINFL_STATUS_HAS_MORE_OUTPUT && got)) {   // truncate huge pages
            out[got] = 0;
            free(r->body);
            uint8_t *small = heap_caps_realloc(out, got + 1, MALLOC_CAP_SPIRAM);   // give the rest back
            r->body = (char *)(small ? small : out);
            r->len = got;
            out = NULL;
            ok = 1;
        }
    }
    free(out);
    free(inf);
    return ok;
}

// ---------- requests ----------
static int is_wiki(const char *host) {
    static const char *const D[] = { "wikipedia.org", "wikimedia.org" };
    size_t h = strlen(host);
    for (int i = 0; i < 2; i++) {
        size_t d = strlen(D[i]);
        if (h >= d && !strcasecmp(host + h - d, D[i]) && (h == d || host[h - d - 1] == '.')) return 1;
    }
    return 0;
}

static void drop(conn_t *k) {
    if (k->c) esp_http_client_cleanup(k->c);
    memset(k, 0, sizeof(*k));
}

// Keeps the connection only if the whole response was consumed and neither side asked to close
static void release(conn_t *k) {
    if (k->once || hdr->close || !esp_http_client_is_complete_data_received(k->c)) drop(k);
}

static void drain(conn_t *k, int64_t deadline) {
    char tmp[512];
    for (int total = 0; total < 64 * 1024 && !cancel_load && esp_timer_get_time() < deadline;) {
        int got = esp_http_client_read(k->c, tmp, sizeof(tmp));
        if (got <= 0) break;
        total += got;
    }
    release(k);
}

// The kept-alive client if it is for exactly this scheme://host:port, else a new one. The old
// connection is closed first: nothing is ever reused across hosts.
static conn_t *acquire(const char *url, const char *origin, int fresh, int *reused) {
    conn_t *k = &conn;
    *reused = k->c && !fresh && !strcasecmp(k->origin, origin) && esp_http_client_set_url(k->c, url) == ESP_OK;
    if (!*reused) {
        drop(k);
        esp_http_client_config_t cfg = {
            .url = url,
            .timeout_ms = 15000,
            .buffer_size = 4096,
            .buffer_size_tx = 6144,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .event_handler = on_http,
            .user_data = hdr,
            .disable_auto_redirect = true,
            .keep_alive_enable = true,
        };
        k->c = esp_http_client_init(&cfg);
        if (!k->c) return NULL;
        snprintf(k->origin, sizeof(k->origin), "%s", origin);
    }
    return k;
}

static int request(const char *url, const char *post_body, net_resp_t *r, int image, size_t max) {
    memset(r, 0, sizeof(*r));
    snprintf(r->url, sizeof(r->url), "%s", url);
    char *cookies = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    int ok = 0, retried = 0, waited = 0;
    int64_t deadline = esp_timer_get_time() + (image ? IMAGE_MS : net_timeout_ms ? net_timeout_ms * 2 : 60000) * 1000LL;
    if (!cookies || !hdr) goto done;

    for (int hop = 0; hop < 8; hop++) {
        if (cancel_load) break;
        if (image && esp_timer_get_time() > deadline) { strcpy(r->error, "image timed out"); break; }
        const char *sep = strstr(r->url, "://");
        if (!sep) break;
        memset(hdr, 0, sizeof(*hdr));
        snprintf(hdr->host, sizeof(hdr->host), "%.*s", (int)strcspn(sep + 3, "/:?"), sep + 3);
        char origin[96];
        snprintf(origin, sizeof(origin), "%.*s", (int)(sep + 3 - r->url + strcspn(sep + 3, "/?")), r->url);
        int wiki = is_wiki(hdr->host);
        if (wiki && image) {                                    // pace sub-resources gently
            int64_t wait = wiki_at + 300000 - esp_timer_get_time();
            if (wait > 0) { vTaskDelay(pdMS_TO_TICKS(wait / 1000) + 1); deadline += wait; }
            wiki_at = esp_timer_get_time();
        }

        int reused;
        conn_t *k = acquire(r->url, origin, post_body != NULL, &reused);   // a POST is never replayed
        if (!k) { strcpy(r->error, "bad URL"); break; }
        esp_http_client_handle_t c = k->c;
        esp_http_client_set_method(c, post_body ? HTTP_METHOD_POST : HTTP_METHOD_GET);
        esp_http_client_set_timeout_ms(c, image ? IMAGE_MS : net_timeout_ms ? net_timeout_ms : 15000);
        esp_http_client_set_header(c, "User-Agent", wiki ? UA_WIKI : UA_BROWSER);
        esp_http_client_set_header(c, "Accept", image ? "image/jpeg,image/png;q=0.9,*/*;q=0.1" :
            "text/html,application/xhtml+xml,application/json;q=0.9,text/plain;q=0.9,image/png,image/jpeg,*/*;q=0.5");
        esp_http_client_set_header(c, "Accept-Language", "en-US,en;q=0.9");
        esp_http_client_set_header(c, "Accept-Encoding", image || net_identity ? "identity" : "gzip, deflate");
        esp_http_client_delete_header(c, "Cookie");
        esp_http_client_delete_header(c, "Referer");
        esp_http_client_delete_header(c, "Content-Type");
        cookie_header(hdr->host, !strncasecmp(r->url, "https", 5), cookies, 4096);
        if (cookies[0]) esp_http_client_set_header(c, "Cookie", cookies);
        // Referer: the full page URL on the same origin, only its origin for cross-site images
        const char *ds = strstr(doc_url, "://");
        if (ds) {
            char ref[URL_MAX];
            size_t ol = (size_t)(ds + 3 - doc_url) + strcspn(ds + 3, "/?");
            int same = ol == strlen(origin) && !strncasecmp(doc_url, origin, ol);
            int downgrade = !strncasecmp(doc_url, "https:", 6) && !strncasecmp(r->url, "http:", 5);
            if (same) esp_http_client_set_header(c, "Referer", doc_url);
            else if (image && !downgrade) {
                snprintf(ref, sizeof(ref), "%.*s/", (int)ol, doc_url);
                esp_http_client_set_header(c, "Referer", ref);
            }
        }
        if (post_body) esp_http_client_set_header(c, "Content-Type", "application/x-www-form-urlencoded");
        // Page navigations and the first request to another host do not keep the connection
        k->once = !image || strcasecmp(origin, last_origin) != 0;
        snprintf(last_origin, sizeof(last_origin), "%s", origin);
        if (k->once) esp_http_client_set_header(c, "Connection", "close");
        else esp_http_client_delete_header(c, "Connection");
        int blen = post_body ? (int)strlen(post_body) : 0;

        esp_err_t err = esp_http_client_open(c, blen);
        int64_t head = -1;
        if (err == ESP_OK && (!blen || esp_http_client_write(c, post_body, blen) == blen))
            head = esp_http_client_fetch_headers(c);
        if (head < 0) {
            drop(k);
            int transient = err == ESP_ERR_HTTP_CONNECT || err == ESP_ERR_HTTP_EAGAIN || head == -ESP_ERR_HTTP_EAGAIN;
            // A POST is sent again only if the first attempt never connected
            if (!retried && !cancel_load && !net_timeout_ms && (transient || reused) && (!post_body || err == ESP_ERR_HTTP_CONNECT)) {
                retried = 1;
                vTaskDelay(pdMS_TO_TICKS(300));
                if (image) deadline = esp_timer_get_time() + IMAGE_MS * 1000LL;
                hop--;
                continue;
            }
            if (err != ESP_OK) snprintf(r->error, sizeof(r->error), "connect: %s", esp_err_to_name(err));
            else strcpy(r->error, head == -ESP_ERR_HTTP_EAGAIN ? "timed out" : "no response");
            break;
        }
        r->status = esp_http_client_get_status_code(c);

        if (r->status == 429 && wiki && !waited) {
            int sec = hdr->retry_after > 0 && hdr->retry_after < 3 ? hdr->retry_after : 2;
            drain(k, deadline);
            vTaskDelay(pdMS_TO_TICKS(sec * 1000));
            deadline += sec * 1000000LL;
            waited = 1;
            hop--;
            continue;
        }
        int redirect = r->status == 301 || r->status == 302 || r->status == 303 || r->status == 307 || r->status == 308;
        if (redirect && hdr->location[0]) {
            char next[URL_MAX];
            int good = url_resolve(r->url, hdr->location, next, sizeof(next)) && !strstr(next, ".invalid/");
            drain(k, deadline);
            if (!good) { strcpy(r->error, "bad redirect"); break; }
            snprintf(r->url, sizeof(r->url), "%s", next);
            if (r->status <= 303) post_body = NULL;
            continue;
        }
        // SearXNG with JSON disabled or limited: ask once more for the HTML page
        char *json = strstr(r->url, "&format=json");
        if (json && strstr(r->url, "categories=images") && (r->status == 403 || r->status == 429)) {
            drain(k, deadline);
            memmove(json, json + 12, strlen(json + 12) + 1);
            continue;
        }

        // An audio reply (web radio) is never buffered: offer the Stream / Save page instead
        if (!image && max == MAX_DOWNLOAD && !strncasecmp(hdr->type, "audio/", 6)) {
            snprintf(r->type, sizeof(r->type), "text/html");
            r->body = heap_caps_malloc(URL_MAX * 8, MALLOC_CAP_SPIRAM);
            char *enc = heap_caps_malloc(URL_MAX * 3, MALLOC_CAP_SPIRAM);
            drop(k);
            if (r->body && enc) {
                url_encode(r->url, enc, URL_MAX * 3);
                r->len = snprintf(r->body, URL_MAX * 8, "<title>Audio</title><p><a href='" YT_URL "d?u=%s'>Open audio link</a></p>", enc);
                ok = 1;
            }
            free(enc);
            break;
        }
        r->body = heap_caps_malloc(max + 1, MALLOC_CAP_SPIRAM);
        if (!r->body) { strcpy(r->error, "out of memory"); drop(k); break; }
        int late = 0;
        while (r->len < max && !cancel_load) {
            if (image && esp_timer_get_time() > deadline) { late = 1; break; }
            size_t want = max - r->len;                         // small reads keep cancel responsive
            int got = esp_http_client_read(c, r->body + r->len, want > 2048 ? 2048 : want);
            if (got == -ESP_ERR_HTTP_EAGAIN && image) continue;     // weak signal: wait up to the deadline
            if (got <= 0) break;
            r->len += got;
        }
        // Half an image cannot be decoded: fetch it once more
        int64_t total = esp_http_client_get_content_length(c);
        int short_body = image && !late && !cancel_load && r->len < max &&
            (total > 0 ? (int64_t)r->len < total
                       : esp_http_client_is_chunked_response(c) && !esp_http_client_is_complete_data_received(c));
        if (short_body) {
            drop(k);
            free(r->body);
            r->body = NULL;
            r->len = 0;
            if (retried) { strcpy(r->error, "image cut off"); break; }
            retried = 1;
            deadline = esp_timer_get_time() + IMAGE_MS * 1000LL;
            hop--;
            continue;
        }
        r->body[r->len] = 0;
        char *small = heap_caps_realloc(r->body, r->len + 1, MALLOC_CAP_SPIRAM);
        if (small) r->body = small;
        snprintf(r->type, sizeof(r->type), "%s", hdr->type);
        int cut = max == MAX_SAVE && !esp_http_client_is_complete_data_received(c);   // no half files
        release(k);
        if (cut) strcpy(r->error, "download cut off");
        else if (late) strcpy(r->error, "image timed out");
        else if (!cancel_load) {
            ok = decompress(r, hdr->encoding);
            if (!ok) strcpy(r->error, "bad compressed data");
        }
        break;
    }
    if (!ok && cancel_load) strcpy(r->error, "cancelled");
    if (!ok && !r->error[0]) strcpy(r->error, "too many redirects");
done:
    free(cookies);
    if (!ok) { free(r->body); r->body = NULL; r->len = 0; }
    return ok;
}

// A page made on the device: no network
static int local_page(net_resp_t *r, const char *url, const char *html) {
    memset(r, 0, sizeof(*r));
    snprintf(r->url, sizeof(r->url), "%s", url);
    snprintf(r->type, sizeof(r->type), "text/html");
    r->len = strlen(html);
    r->body = heap_caps_malloc(r->len + 1, MALLOC_CAP_SPIRAM);
    if (!r->body) { strcpy(r->error, "out of memory"); return 0; }
    memcpy(r->body, html, r->len + 1);
    r->status = 200;
    return 1;
}

static int hexv(char c) {
    return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1;
}

// "https://save.invalid/?i=<encoded image URL>&..." -> download it to /sdcard/downloads
static int save_image(const char *url, net_resp_t *r) {
    char src[URL_MAX], path[128] = "", msg[256];
    size_t n = 0;
    const char *p = strstr(url, "?i=");
    for (p = p ? p + 3 : ""; *p && *p != '&' && n + 1 < sizeof(src); p++) {
        if (*p == '%' && hexv(p[1]) >= 0 && hexv(p[2]) >= 0) { src[n++] = (char)(hexv(p[1]) << 4 | hexv(p[2])); p += 2; }
        else src[n++] = *p == '+' ? ' ' : *p;
    }
    src[n] = 0;
    int ok = 0;
    if (request(src, NULL, r, 0, MAX_SAVE))
        ok = r->status == 200 && r->len < MAX_SAVE && storage_save_download(src, r->body, r->len, path, sizeof(path));
    free(r->body);
    snprintf(msg, sizeof(msg), "<title>Save image</title><h2>%s</h2><p>%s</p><p>Backspace goes back.</p>",
             ok ? "Saved" : "Not saved",
             ok ? path : storage_ready() ? "Download failed, not an image, or 3 MB or larger." : "No SD card.");
    return local_page(r, url, msg);
}

int net_fetch_raw(const char *url, const char *post_body, net_resp_t *r) {
    return request(url, post_body, r, 0, strstr(url, "://a.4cdn.org/") ? 2 * 1024 * 1024 : MAX_DOWNLOAD);
}

// ---------- blocked search engines ----------
static int is_search(const char *u) {
    return !strstr(u, "fmt=images") && (strstr(u, "duckduckgo.com/") || strstr(u, "google.com/search") ||
                                        strstr(u, "bing.com/search?") || strstr(u, "search.yahoo.com/search"));
}
static int blocked(int ok, const net_resp_t *r) {
    if (!ok || !r->len || r->status == 202 || r->status == 403 || r->status == 429) return 1;
    return strstr(r->body, "anomaly-modal") || strstr(r->body, "anomaly.js") || strstr(r->body, "challenge-form") ||
           strstr(r->body, "g-recaptcha") || strstr(r->body, "/sorry/index") || strstr(r->body, "httpservice/retry/enablejs");
}

static int ends(const char *u, const char *ext) {          // path extension, before any ?
    size_t n = strcspn(u, "?#"), k = strlen(ext);
    return n > k && !strncasecmp(u + n - k, ext, k);
}
// A feed or playlist is shown as an Audio Hub page with Play / Download buttons
static int hub_route(const char *kind, const char *url, net_resp_t *r) {
    char *hub = heap_caps_malloc(URL_MAX * 5, MALLOC_CAP_SPIRAM);
    if (!hub) return 0;
    char *enc = hub + URL_MAX;
    url_encode(url, enc, URL_MAX * 3);
    snprintf(hub, URL_MAX, HUB_URL "%s?u=%s", kind, enc);
    char *h = hub_page(hub);
    int made = local_page(r, hub, h ? h : "Out of memory");
    free(h);
    free(hub);
    return made;
}

int net_fetch(const char *url, const char *post_body, net_resp_t *r) {
    if (!strncmp(url, HUB_URL, strlen(HUB_URL))) {
        char *h = hub_page(url);
        int made = local_page(r, url, h ? h : "Out of memory");
        free(h);
        return made;
    }
    if (!post_body && chan_fetch(url, r)) return 1;
    if (!post_body && ends(url, ".rss")) return hub_route("f", url, r);
    if (!post_body && (ends(url, ".m3u") || ends(url, ".pls"))) return hub_route("m", url, r);
    // YouTube links go to the built-in player page
    const char *vid = strstr(url, "youtube.com/watch?v=");
    if (vid) vid += 20;
    else if ((vid = strstr(url, "youtu.be/")) != NULL) vid += 9;
    if (vid && strcspn(vid, "?&#/") == 11 && strncmp(url, YT_URL, strlen(YT_URL))) {
        char yt[64];
        snprintf(yt, sizeof(yt), YT_URL "v?id=%.11s", vid);
        char *h = youtube_page(yt);
        int made = local_page(r, yt, h ? h : "Out of memory");
        free(h);
        return made;
    }
    if (!strncmp(url, YT_URL, strlen(YT_URL))) {
        char *h = youtube_page(url);
        int made = local_page(r, url, h ? h : "Out of memory");
        free(h);
        return made;
    }
    if (!strncmp(url, IMGVIEW_URL, strlen(IMGVIEW_URL))) return local_page(r, url, " ");
    if (!strncmp(url, SAVE_URL, strlen(SAVE_URL))) return save_image(url, r);
    if (!strncmp(url, SAVED_URL, strlen(SAVED_URL))) {
        size_t len = 0;
        char *d = storage_load_page(url + strlen(SAVED_URL), &len);
        if (!d) return local_page(r, url, "<title>Offline page</title><p>That saved page is not on the card.</p>");
        local_page(r, url, "");
        free(r->body);
        r->body = d;
        r->len = len;
        return 1;
    }
    int ok = imgsearch_fetch(url, post_body, r);
    // Google: keep its own page only if it really holds result links, else show plain results
    if (!post_body && is_search(url) && !cancel_load && !strstr(url, "tbm=") && !strstr(url, "udm=2") && !strstr(url, "images.search") &&
        (blocked(ok, r) || strstr(url, "bing.com/search?") || strstr(url, "search.yahoo.com/") ||
         (strstr(url, "google.com/search") && !strstr(r->body, "href=\"/url?q=")))) {
        if (ok) free(r->body);
        ok = search_results(url, r);
    }
    if (ok && !cancel_load && !post_body && r->len > 100 && !strncmp(r->body + strspn(r->body, "\xEF\xBB\xBF \r\n"), "<?xml", 5) &&
        strstr(r->body, "<rss") && strstr(r->body, "<enclosure")) {
        free(r->body);
        return hub_route("f", url, r);
    }
    if (ok && !cancel_load) js_process(r);
    if (ok) snprintf(doc_url, sizeof(doc_url), "%s", r->url);
    return ok;
}

int net_fetch_image(const char *url, net_resp_t *r) {
    if (strstr(url, ".invalid/")) { memset(r, 0, sizeof(*r)); return 0; }
    return request(url, NULL, r, 1, MAX_DOWNLOAD);
}
