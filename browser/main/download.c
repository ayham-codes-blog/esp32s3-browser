// browser/main/download.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "download.h"
#include "storage.h"
#include "net.h"

#define UA "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36"
#define CHUNK (12 * 1024)

struct dl_stream {
    esp_http_client_handle_t c;
    const volatile bool *cancel;
    int64_t pos, total;
    int resumes, ranged, metaint;
    char type[48];
};

static esp_err_t on_event(esp_http_client_event_t *e) {
    dl_stream_t *s = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(e->header_key, "Content-Type"))
        snprintf(s->type, sizeof(s->type), "%s", e->header_value);
    if (e->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(e->header_key, "icy-metaint"))
        s->metaint = atoi(e->header_value);
    return ESP_OK;
}
const char *dl_type(const dl_stream_t *s) { return s->type[0] ? s->type : "unknown type"; }

// (Re)opens at s->pos. The client keeps its URL, so a resume goes to the redirected address.
static int reopen(dl_stream_t *s, char *err, size_t n) {
    for (int hop = 0; hop < 10 && !*s->cancel; hop++) {
        esp_http_client_close(s->c);
        s->metaint = 0;
        if (s->pos) {
            char range[40];
            snprintf(range, sizeof(range), "bytes=%lld-", (long long)s->pos);
            esp_http_client_set_header(s->c, "Range", range);
        }
        esp_err_t e = esp_http_client_open(s->c, 0);
        if (e != ESP_OK) { snprintf(err, n, "connect: %s", esp_err_to_name(e)); return 0; }
        int64_t len = esp_http_client_fetch_headers(s->c);
        if (len < 0) { snprintf(err, n, "no response"); return 0; }
        int st = esp_http_client_get_status_code(s->c);
        if (st == 301 || st == 302 || st == 303 || st == 307 || st == 308) {
            if (esp_http_client_set_redirection(s->c) != ESP_OK) { snprintf(err, n, "bad redirect"); return 0; }
            continue;
        }
        if (st == 403 && !s->pos && !s->ranged) {          // some media hosts insist on a Range
            s->ranged = 1;
            esp_http_client_set_header(s->c, "Range", "bytes=0-");
            continue;
        }
        if (st != (s->pos ? 206 : 200) && !(s->ranged && st == 206)) {
            snprintf(err, n, st == 403 || st == 410 ? "refused (HTTP %d)" : "HTTP %d", st);
            return 0;
        }
        if (!s->pos) s->total = len > 0 ? len : -1;
        return 1;
    }
    snprintf(err, n, *s->cancel ? "cancelled" : "too many redirects");
    return 0;
}

static dl_stream_t *open_stream(const char *url, const char *referer, int icy, const volatile bool *cancel, char *err, size_t n) {
    dl_stream_t *s = heap_caps_calloc(1, sizeof(*s), MALLOC_CAP_SPIRAM);
    if (!s) { snprintf(err, n, "out of memory"); return NULL; }
    s->cancel = cancel;
    s->total = -1;
    esp_http_client_config_t cfg = {
        .url = url,
        // a resolver converts before it answers
        .timeout_ms = strstr(url, "/download?id=") ? 120000 : 8000,
        .buffer_size = 4096,
        .buffer_size_tx = 6144,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        .user_agent = UA,
        .event_handler = on_event,
        .user_data = s,
    };
    s->c = esp_http_client_init(&cfg);
    if (!s->c) { snprintf(err, n, "bad URL"); free(s); return NULL; }
    esp_http_client_set_header(s->c, "Accept-Encoding", "identity");
    if (referer && *referer) esp_http_client_set_header(s->c, "Referer", referer);
    if (icy) esp_http_client_set_header(s->c, "Icy-MetaData", "1");
    if (!reopen(s, err, n)) { dl_close(s); return NULL; }
    return s;
}
dl_stream_t *dl_open(const char *url, const char *referer, const volatile bool *cancel, char *err, size_t n) {
    return open_stream(url, referer, 0, cancel, err, n);
}
dl_stream_t *dl_open_icy(const char *url, const volatile bool *cancel, char *err, size_t n) {
    return open_stream(url, NULL, 1, cancel, err, n);
}
int dl_metaint(const dl_stream_t *s) { return s->metaint; }

int dl_read(dl_stream_t *s, void *buf, int len) {
    int stalls = 0;
    while (!*s->cancel) {
        int got = esp_http_client_read(s->c, buf, len);
        if (got > 0) { s->pos += got; s->resumes = 0; return got; }
        if (got == -ESP_ERR_HTTP_EAGAIN && ++stalls < 3) continue;
        if (s->total > 0 && s->pos >= s->total) return 0;
        if (s->total < 0 && got == 0)                 // no length: radio or chunked
            return esp_http_client_is_chunked_response(s->c) &&
                   !esp_http_client_is_complete_data_received(s->c) ? -1 : 0;
        if (s->total < 0 || ++s->resumes > 3) return -1;
        char err[48];
        if (!reopen(s, err, sizeof(err))) return -1;
        stalls = 0;
    }
    return -1;
}

int64_t dl_length(const dl_stream_t *s) { return s->total; }

void dl_close(dl_stream_t *s) {
    if (!s) return;
    esp_http_client_cleanup(s->c);
    free(s);
}

// ---------- download task ----------
static struct { char url[DL_URL_MAX], referer[URL_MAX]; int image; } job;
static dl_status_t status;
static volatile bool stop;
static volatile bool running;

// UTF-8 (Arabic etc.) is kept; only characters FAT rejects are replaced
static void make_path(const char *dir, const char *title, const char *ext, char *out, size_t n) {
    char name[80];
    size_t len = 0;
    for (const unsigned char *p = (const unsigned char *)title; *p && len + 1 < sizeof(name); p++)
        name[len++] = *p < 32 || strchr("\\/:*?\"<>|", *p) ? '_' : (char)*p;
    if (title[len])                                   // cut on a UTF-8 boundary
        while (len && ((unsigned char)title[len] & 0xC0) == 0x80) len--;
    while (len && (name[len - 1] == ' ' || name[len - 1] == '.')) len--;
    name[len] = 0;
    struct stat st;
    for (int i = 1; i < 100; i++) {                   // never overwrite
        if (i == 1) snprintf(out, n, "%s/%s.%s", dir, len ? name : "file", ext);
        else snprintf(out, n, "%s/%s (%d).%s", dir, len ? name : "file", i, ext);
        if (stat(out, &st)) return;
    }
}

static void task(void *arg) {
    char err[48] = "out of memory";
    char *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    dl_stream_t *s = buf ? dl_open(job.url, job.referer, &stop, err, sizeof(err)) : NULL;
    int first = 0, got1 = 0;
    // an image's extension comes from its content, so read the start before naming it
    while (s && job.image && first < 12 && (got1 = dl_read(s, buf + first, CHUNK - first)) > 0) first += got1;
    if (s && job.image) {
        const unsigned char *d = (const unsigned char *)buf;
        const char *ext = first < 12 ? NULL : d[0] == 0xFF && d[1] == 0xD8 ? "jpg" : !memcmp(d, "\x89PNG", 4) ? "png" :
                          !memcmp(d, "GIF8", 4) ? "gif" : !memcmp(d + 8, "WEBP", 4) ? "webp" : NULL;
        if (!ext) { snprintf(err, sizeof(err), "not an image"); dl_close(s); s = NULL; }
        else {
            char name[64];
            const char *end = job.url + strcspn(job.url, "?#"), *slash = end;
            while (slash > job.url && slash[-1] != '/') slash--;
            snprintf(name, sizeof(name), "%.*s", (int)(end - slash), slash);
            char *dot = strrchr(name, '.');
            if (dot) *dot = 0;
            mkdir("/sdcard/browser", 0775);
            mkdir("/sdcard/browser/downloads", 0775);
            make_path("/sdcard/browser/downloads", name, ext, status.path, sizeof(status.path));
        }
    }
    FILE *f = s ? fopen(status.path, "wb") : NULL;
    int ok = 0;
    if (s && !f) snprintf(err, sizeof(err), "cannot write to SD");
    if (f) {
        status.total_kb = dl_length(s) > 0 ? (uint32_t)(dl_length(s) / 1024) : 0;
        uint64_t done = 0;
        int got;
        if (first && fwrite(buf, 1, first, f) == (size_t)first) done = first;
        while ((got = dl_read(s, buf, CHUNK)) > 0) {
            if (fwrite(buf, 1, got, f) != (size_t)got) break;
            done += got;
            status.kb = (uint32_t)(done / 1024);
        }
        ok = got == 0 && done > 0;
        if (stop && done && dl_length(s) < 0) ok = 1;    // cancelling a live stream keeps the recording
        if (fclose(f)) ok = 0;
        if (!ok) {
            snprintf(err, sizeof(err), got > 0 ? "SD card full or write error" : "download cut off");
            unlink(status.path);                      // no half files
        }
    }
    dl_close(s);
    free(buf);
    snprintf(status.error, sizeof(status.error), "%s", ok ? "" : err);
    status.state = ok ? DL_DONE : stop ? DL_CANCELLED : DL_FAILED;
    running = false;
    vTaskDelete(NULL);
}

static int start(const char *url, const char *title, const char *ext, const char *referer, int image) {
    if (running || !storage_ready() || strlen(url) >= DL_URL_MAX) return 0;
    snprintf(job.url, sizeof(job.url), "%s", url);
    snprintf(job.referer, sizeof(job.referer), "%s", referer ? referer : "");
    memset(&status, 0, sizeof(status));
    job.image = image;
    if (!image) {
        mkdir("/sdcard/browser", 0775);
        mkdir("/sdcard/browser/downloads", 0775);
        make_path("/sdcard/browser/downloads", title, ext, status.path, sizeof(status.path));
    }
    status.state = DL_RUNNING;
    stop = false;
    running = true;
    if (xTaskCreate(task, "download", 10240, NULL, 4, NULL) != pdPASS) {
        running = false;
        status.state = DL_FAILED;
        return 0;
    }
    return 1;
}

int download_start(const char *url, const char *title, const char *ext, const char *referer) {
    return start(url, title, ext, referer, 0);
}
int download_image(const char *url, const char *referer) { return start(url, "", "", referer, 1); }

void download_cancel(void) { stop = true; }
void download_status(dl_status_t *out) { *out = status; }
