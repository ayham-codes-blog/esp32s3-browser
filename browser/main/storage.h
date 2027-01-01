// browser/main/storage.h
// Bookmarks, history and settings on the microSD card. They stay in RAM if there is no card.
#pragma once
#include <stddef.h>
#include "url.h"

typedef struct { char url[URL_MAX]; char title[48]; } entry_t;
#define ENGINE_COUNT 9               // 0..3 web, 4 Commons, 5 SearXNG, 6 Openverse, 7 Mojeek, 8 YouTube
#define ENGINE_YOUTUBE 8
#define ENGINE_GOOGLE 1              // the default
#define ENGINE_FROGFIND 3
#define SEARX_DEFAULT "https://searx.be"
// zoom is the text size step: 0..4 = 0.5x, 1x, 1.5x, 2x, 2.5x
#define ZOOM_STEPS 5
typedef struct { int brightness, dark, engine, zoom; char searx[128], piped[128], invid[128], resolver[128]; int volume, seed; } settings_t;
#define BOOKMARK_MAX 32
#define HISTORY_MAX  64

extern settings_t settings;

void storage_init(void);                        // mount, then load or seed everything
int  storage_ready(void);                       // 1 if the card is usable
void storage_save_settings(void);

// Saved networks: /sdcard/wifi.txt, or RAM only without a card. Alternating SSID and password lines;
// blank lines and # comments are skipped, and an open network has "-" as its password line.
#define WIFI_MAX 6
typedef struct { char ssid[33], pass[64]; } wifi_entry_t;
void wifi_load(void);
void wifi_save(void);
int  wifi_count(void);
const wifi_entry_t *wifi_get(int i);
int  wifi_upsert(const char *ssid, const char *pass);    // "" keeps a known password; 0 = list full
void wifi_remove(const char *ssid);

int  bookmark_count(void);
const entry_t *bookmark_get(int i);
int  bookmark_has(const char *url);
void bookmark_toggle(const char *url, const char *title);
int  bookmark_reset(void);                      // default list; the old file becomes bookmarks.bak. 0 = RAM only

int  history_count(void);
const entry_t *history_get(int i);              // 0 = newest
void history_add(const char *url, const char *title);
void history_clear(void);

// Offline pages in /sdcard/browser/saved, downloads in /sdcard/downloads
int   storage_save_page(const char *title, const char *url, int plain, const char *html, size_t len);
void  storage_list_saved(void (*cb)(const char *name, void *ctx), void *ctx);
char *storage_load_page(const char *name, size_t *len);      // PSRAM, NUL terminated; NULL if missing
void  storage_list_downloads(void (*cb)(const char *name, void *ctx), void *ctx);
void  storage_delete_page(const char *name);
int   storage_save_download(const char *url, const void *data, size_t len, char *path, size_t n);
