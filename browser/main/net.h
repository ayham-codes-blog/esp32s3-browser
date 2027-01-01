// browser/main/net.h
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "url.h"

typedef struct {
    char *body;            // PSRAM, NUL terminated, caller frees
    size_t len;
    int status;
    char url[URL_MAX];     // after redirects
    char type[64];
    char error[48];
} net_resp_t;

extern volatile bool cancel_load;   // set to abort net_fetch() at its next step

void net_init(void);
int  net_scan(char ssid[][33], int max);
int  net_connect(const char *ssid, const char *pass);   // 1 on success
int  net_fetch(const char *url, const char *post_body, net_resp_t *r);   // 1 on success
extern int net_identity;        // 1 = ask for uncompressed pages (scraped search results)
extern int net_timeout_ms;      // 0 = normal; set briefly for hosts that may be dead (no retry)
int  net_fetch_raw(const char *url, const char *post_body, net_resp_t *r);   // no built-in pages
int  net_fetch_image(const char *url, net_resp_t *r);   // 10 s cap, image headers; 1 on success
