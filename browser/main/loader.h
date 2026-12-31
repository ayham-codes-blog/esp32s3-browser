// browser/main/loader.h
// Fetches and lays out one page at a time on its own task, so the UI never waits for the network.
#pragma once
#include <stddef.h>
#include "page.h"
#include "url.h"

typedef struct {
    int tab;                    // which request this answers
    page_t page;                // valid if ok: now owned by the caller
    char url[URL_MAX];          // after redirects
    int ok, status;
    char error[48];
} load_result_t;

#define LOADER_TABS 4

void loader_start(void);
// One slot per tab: replaces that tab's earlier request. Tabs are served one at a time, oldest first.
void loader_request(int tab, const char *url, const char *post, int proxied);
void loader_cancel(int tab);
int  loader_busy(int tab);                                             // queued or running
int  loader_poll(load_result_t *out);                                  // 1 = some tab finished

// Builds a page into a fresh PSRAM arena (up to 1.5 MB, trimmed to what it used). 0 = no memory.
int  page_make(page_t *p, const char *html, size_t len, const char *base, int plain, image_cb_t img);
void page_free(page_t *p);
