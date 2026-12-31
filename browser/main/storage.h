// browser/main/storage.h
// Bookmarks, history and settings on the microSD card. They stay in RAM if there is no card.
#pragma once
#include "url.h"

typedef struct { char url[URL_MAX]; char title[48]; } entry_t;
typedef struct { int brightness, dark, engine; } settings_t;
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

int  history_count(void);
const entry_t *history_get(int i);              // 0 = newest
void history_add(const char *url, const char *title);
void history_clear(void);
