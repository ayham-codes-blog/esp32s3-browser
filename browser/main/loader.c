// browser/main/loader.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "html.h"
#include "image.h"
#include "loader.h"
#include "net.h"

#define ARENA_MAX (1536 * 1024)

typedef struct { char url[URL_MAX]; char *post; int proxied; unsigned seq, order; } job_t;

static SemaphoreHandle_t lock;
static TaskHandle_t task;
static job_t *pending, *job;                    // pending[LOADER_TABS]
static load_result_t *work, *done;              // done[LOADER_TABS]
static int have_pending[LOADER_TABS], have_done[LOADER_TABS], running = -1;
static unsigned latest[LOADER_TABS], order;

int page_make(page_t *p, const char *html, size_t len, const char *base, int plain, image_cb_t img) {
    memset(p, 0, sizeof(*p));
    for (size_t size = ARENA_MAX; size >= 384 * 1024 && !p->arena.base; size /= 2) {
        p->arena.base = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
        p->arena.size = size;
    }
    if (!p->arena.base) return 0;
    page_build(p, html, len, base, plain, img);
#if !CONFIG_HEAP_POISONING_COMPREHENSIVE
    // Shrinking happens in place, so the pointers into the arena stay valid
    if (p->arena.used && heap_caps_realloc(p->arena.base, p->arena.used, MALLOC_CAP_SPIRAM))
        p->arena.size = p->arena.used;
#endif
    return 1;
}

void page_free(page_t *p) {
    free(p->arena.base);
    free(p->raw);
    memset(p, 0, sizeof(*p));
}

static const uint16_t *load_image(const char *url, int max_w, arena_t *a, int *w, int *h) {
    if (cancel_load) return NULL;
    net_resp_t *r = heap_caps_malloc(sizeof(*r), MALLOC_CAP_SPIRAM);
    const uint16_t *px = NULL;
    if (r && net_fetch_image(url, r)) {
        if (r->status == 200 && !cancel_load) px = image_decode((const uint8_t *)r->body, r->len, max_w, a, w, h);
        free(r->body);
    }
    free(r);
    return px;
}

static void run(job_t *j, load_result_t *res) {
    memset(res, 0, sizeof(*res));
    net_resp_t *r = heap_caps_malloc(sizeof(*r), MALLOC_CAP_SPIRAM);
    char *fetch = heap_caps_malloc(URL_MAX * 2, MALLOC_CAP_SPIRAM);
    if (!r || !fetch) { strcpy(res->error, "out of memory"); goto out; }

    for (int hop = 0; hop < 4 && !cancel_load; hop++) {
        url_unwrap(j->url, sizeof(j->url));
        snprintf(fetch, URL_MAX * 2, "%s%s", j->proxied ? CONFIG_BROWSER_PROXY_PREFIX : "", j->url);
        if (!net_fetch(fetch, j->post, r)) { snprintf(res->error, sizeof(res->error), "%s", r->error); break; }
        const char *url = j->proxied ? j->url : r->url;
        snprintf(res->url, sizeof(res->url), "%s", url);
        res->status = r->status;

        int made;
        page_status = r->status;
        if (!strncasecmp(r->type, "image/", 6)) {
            char *wrap = heap_caps_malloc(URL_MAX + 64, MALLOC_CAP_SPIRAM);
            if (wrap) snprintf(wrap, URL_MAX + 64, "<img alt='unsupported image' src=\"%s\">", res->url);
            made = wrap && page_make(&res->page, wrap, strlen(wrap), res->url, 0, load_image);
            free(wrap);
        } else {
            int plain = r->type[0] && !strstr(r->type, "html");
            made = page_make(&res->page, r->body, r->len, url, plain, load_image);
        }
        free(r->body);
        if (!made) { strcpy(res->error, "out of memory"); break; }

        const char *next = page_refresh_url(&res->page);
        if (next && hop < 3 && strcmp(next, res->url)) {
            snprintf(j->url, sizeof(j->url), "%s", next);
            free(j->post);
            j->post = NULL;
            page_free(&res->page);
            continue;
        }
        res->ok = 1;
        break;
    }
out:
    free(r);
    free(fetch);
}

static void worker(void *arg) {
    for (;;) {
        xSemaphoreTake(lock, portMAX_DELAY);
        int tab = -1;
        for (int i = 0; i < LOADER_TABS; i++)
            if (have_pending[i] && (tab < 0 || pending[i].order < pending[tab].order)) tab = i;
        if (tab < 0) {
            xSemaphoreGive(lock);
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        *job = pending[tab];
        pending[tab].post = NULL;
        have_pending[tab] = 0;
        running = tab;
        cancel_load = false;
        xSemaphoreGive(lock);

        run(job, work);
        free(job->post);
        job->post = NULL;

        xSemaphoreTake(lock, portMAX_DELAY);
        running = -1;
        if (job->seq == latest[tab]) {              // not stopped or replaced meanwhile
            work->tab = tab;
            done[tab] = *work;
            have_done[tab] = 1;
        } else if (work->ok) {
            page_free(&work->page);
        }
        xSemaphoreGive(lock);
    }
}

// Call with the lock held: forgets this tab's earlier request
static void supersede(int tab) {
    latest[tab]++;
    if (running == tab) cancel_load = true;
    free(pending[tab].post);
    pending[tab].post = NULL;
    have_pending[tab] = 0;
    if (have_done[tab] && done[tab].ok) page_free(&done[tab].page);
    have_done[tab] = 0;
}

void loader_start(void) {
    lock = xSemaphoreCreateMutex();
    pending = heap_caps_calloc(LOADER_TABS, sizeof(*pending), MALLOC_CAP_SPIRAM);
    job = heap_caps_calloc(1, sizeof(*job), MALLOC_CAP_SPIRAM);
    work = heap_caps_calloc(1, sizeof(*work), MALLOC_CAP_SPIRAM);
    done = heap_caps_calloc(LOADER_TABS, sizeof(*done), MALLOC_CAP_SPIRAM);
    if (!lock || !pending || !job || !work || !done ||
        xTaskCreatePinnedToCore(worker, "loader", 24576, NULL, 1, &task, 1) != pdPASS) task = NULL;
}

void loader_request(int tab, const char *url, const char *post, int proxied) {
    if (!task) return;
    char *copy = NULL;
    if (post) {
        size_t n = strlen(post) + 1;
        copy = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
        if (!copy) return;
        memcpy(copy, post, n);
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    supersede(tab);
    job_t *p = &pending[tab];
    snprintf(p->url, sizeof(p->url), "%s", url);
    p->post = copy;
    p->proxied = proxied;
    p->seq = latest[tab];
    p->order = ++order;
    have_pending[tab] = 1;
    xSemaphoreGive(lock);
    xTaskNotifyGive(task);
}

void loader_cancel(int tab) {
    if (!task) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    supersede(tab);
    xSemaphoreGive(lock);
}

int loader_busy(int tab) {
    if (!task) return 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    int busy = have_pending[tab] || (running == tab && !cancel_load);
    xSemaphoreGive(lock);
    return busy;
}

int loader_poll(load_result_t *out) {
    if (!task) return 0;
    int got = 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (int i = 0; i < LOADER_TABS && !got; i++)
        if (have_done[i]) { *out = done[i]; have_done[i] = 0; got = 1; }
    xSemaphoreGive(lock);
    return got;
}
