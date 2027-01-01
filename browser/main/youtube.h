// browser/main/youtube.h - YouTube search and audio through Piped / Invidious, shown as built-in pages
#pragma once
#include "download.h"

#define YT_URL  "https://yt.invalid/"      // s?q=  search,  v?id=  resolve + play,  d?u=  direct link
#define AU_URL  "https://au.invalid/"      // button actions, handled in main.c

// Builds the HTML for a YT_URL page (PSRAM, caller frees). Runs on the loader task.
char *youtube_page(const char *url);
// 1 once after a video page found a working stream: main.c starts it
int youtube_autoplay(char *url, char *title, size_t tn);
// Where [Download Audio] fetches from (the resolver can convert to MP3)
int youtube_download(const char *id, char *url, char *title, size_t tn, const char **ext);
int youtube_format(const char *id, int i, char *url, char *title, size_t tn, const char **ext);
const char *youtube_stage(void);           // what the resolver is doing now, "" when idle
