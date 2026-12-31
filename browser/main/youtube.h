// browser/main/youtube.h - YouTube audio through Piped / Invidious, shown as built-in pages
#pragma once
#include "download.h"

#define YT_URL  "https://yt.invalid/"      // s?q=  search,  v?id=  formats,  d?u=  direct link
#define AU_URL  "https://au.invalid/"      // button actions, handled in main.c

// Builds the HTML for a YT_URL page (PSRAM, caller frees). Runs on the loader task.
char *youtube_page(const char *url);
// Signed URL of format i from the last formats page, or 0 if that page is for another video
int youtube_format(const char *id, int i, char *url, char *title, size_t tn, const char **ext);
