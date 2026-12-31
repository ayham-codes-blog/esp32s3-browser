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
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "miniz.h"
#include "net.h"

#define MAX_DOWNLOAD (768 * 1024)
#define MAX_PAGE     (1536 * 1024)
#define MAX_COOKIES  32

typedef struct { char host[64], name[48], value[256]; uint8_t secure, host_only; } cookie_t;
typedef struct { char location[URL_MAX], type[64], encoding[16], host[64]; } hdr_t;

volatile bool cancel_load;
static cookie_t *jar;
static int jar_next;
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
    int slot = -1;
    for (int i = 0; i < MAX_COOKIES; i++)
        if (!strcmp(jar[i].name, c.name) && !strcasecmp(jar[i].host, c.host)) slot = i;
    if (slot < 0) { slot = jar_next; jar_next = (jar_next + 1) % MAX_COOKIES; }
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

int net_fetch(const char *url, const char *post_body, net_resp_t *r) {
    memset(r, 0, sizeof(*r));
    snprintf(r->url, sizeof(r->url), "%s", url);
    hdr_t *h = heap_caps_malloc(sizeof(*h), MALLOC_CAP_SPIRAM);
    char *cookies = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM);
    int ok = 0;
    if (!h || !cookies) goto done;

    for (int hop = 0; hop < 8; hop++) {
        if (cancel_load) break;
        memset(h, 0, sizeof(*h));
        const char *host = strstr(r->url, "://");
        if (!host) break;
        snprintf(h->host, sizeof(h->host), "%.*s", (int)strcspn(host + 3, "/:?"), host + 3);
        esp_http_client_config_t cfg = {
            .url = r->url,
            .method = post_body ? HTTP_METHOD_POST : HTTP_METHOD_GET,
            .timeout_ms = 15000,
            .buffer_size = 4096,
            .buffer_size_tx = 4096,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .event_handler = on_http,
            .user_data = h,
            .user_agent = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36",
            .disable_auto_redirect = true,
        };
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        if (!c) { strcpy(r->error, "bad URL"); break; }
        esp_http_client_set_header(c, "Accept", "text/html,application/xhtml+xml,text/plain;q=0.9,image/png,image/jpeg,*/*;q=0.5");
        esp_http_client_set_header(c, "Accept-Language", "en-US,en;q=0.9");
        esp_http_client_set_header(c, "Accept-Encoding", "gzip, deflate");
        cookie_header(h->host, !strncasecmp(r->url, "https", 5), cookies, 2048);
        if (cookies[0]) esp_http_client_set_header(c, "Cookie", cookies);
        if (post_body) esp_http_client_set_header(c, "Content-Type", "application/x-www-form-urlencoded");
        int blen = post_body ? (int)strlen(post_body) : 0;

        esp_err_t err = esp_http_client_open(c, blen);
        if (err != ESP_OK) {
            snprintf(r->error, sizeof(r->error), "connect: %s", esp_err_to_name(err));
            esp_http_client_cleanup(c);
            break;
        }
        if (cancel_load) { esp_http_client_cleanup(c); break; }
        if ((blen && esp_http_client_write(c, post_body, blen) != blen) || esp_http_client_fetch_headers(c) < 0) {
            strcpy(r->error, "no response");
            esp_http_client_cleanup(c);
            break;
        }
        r->status = esp_http_client_get_status_code(c);
        int redirect = r->status == 301 || r->status == 302 || r->status == 303 || r->status == 307 || r->status == 308;
        if (redirect && h->location[0]) {
            char next[URL_MAX];
            int good = url_resolve(r->url, h->location, next, sizeof(next));
            esp_http_client_cleanup(c);
            if (!good) { strcpy(r->error, "bad redirect"); break; }
            snprintf(r->url, sizeof(r->url), "%s", next);
            if (r->status <= 303) post_body = NULL;
            continue;
        }

        r->body = heap_caps_malloc(MAX_DOWNLOAD + 1, MALLOC_CAP_SPIRAM);
        if (r->body) {
            while (r->len < MAX_DOWNLOAD && !cancel_load) {
                size_t want = MAX_DOWNLOAD - r->len;            // small reads keep cancel responsive
                int got = esp_http_client_read(c, r->body + r->len, want > 2048 ? 2048 : want);
                if (got <= 0) break;
                r->len += got;
            }
            r->body[r->len] = 0;
            char *small = heap_caps_realloc(r->body, r->len + 1, MALLOC_CAP_SPIRAM);
            if (small) r->body = small;
            snprintf(r->type, sizeof(r->type), "%s", h->type);
            if (!cancel_load) {
                ok = decompress(r, h->encoding);
                if (!ok) strcpy(r->error, "bad compressed data");
            }
        } else {
            strcpy(r->error, "out of memory");
        }
        esp_http_client_cleanup(c);
        break;
    }
    if (!ok && cancel_load) strcpy(r->error, "cancelled");
    if (!ok && !r->error[0]) strcpy(r->error, "too many redirects");
done:
    free(h);
    free(cookies);
    if (!ok) { free(r->body); r->body = NULL; }
    return ok;
}
