// browser/main/loader.h
// Fetches and lays out one page at a time on its own task, so the UI never waits for the network.
#pragma once
#include <stddef.h>
#include "page.h"
#include "url.h"

typedef struct {
    page_t page;                // valid if ok: now owned by the caller
    char url[URL_MAX];          // after redirects
    int ok, status;
    char error[48];
} load_result_t;

void loader_start(void);
void loader_request(const char *url, const char *post, int proxied);   // replaces any load in flight
void loader_cancel(void);
int  loader_busy(void);
int  loader_poll(load_result_t *out);                                  // 1 = the newest request finished

// Builds a page into a fresh PSRAM arena (up to 1.5 MB, trimmed to what it used). 0 = no memory.
int  page_make(page_t *p, const char *html, size_t len, const char *base, int plain, image_cb_t img);
void page_free(page_t *p);
