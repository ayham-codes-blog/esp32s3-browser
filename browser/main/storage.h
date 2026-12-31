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
int  storage_read_wifi(char *ssid, char *pass); // optional /sdcard/wifi.txt: SSID line, password line
void storage_save_settings(void);

int  bookmark_count(void);
const entry_t *bookmark_get(int i);
int  bookmark_has(const char *url);
void bookmark_toggle(const char *url, const char *title);

int  history_count(void);
const entry_t *history_get(int i);              // 0 = newest
void history_add(const char *url, const char *title);
void history_clear(void);
