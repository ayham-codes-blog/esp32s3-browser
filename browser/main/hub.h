// browser/main/hub.h - Audio Hub pages: podcasts, Internet Archive, radio, feeds and playlists
#pragma once
#include <stddef.h>

#define HUB_URL "https://hub.invalid/"   // (home)  p?q=  f?u=  a?q=  i?id=  r?name=&country=&language=&tag=  m?u=

// Builds the HTML for a HUB_URL page (PSRAM, caller frees). Runs on the loader task.
char *hub_page(const char *url);
// Item n behind a [Play] / [Download] link; 0 if its page has aged out
// Adds item n to the radio favourites file, or removes the line with its address
int hub_favorite(unsigned n, int keep);
int hub_item(unsigned n, char *url, size_t un, char *title, size_t tn, const char **ext);
