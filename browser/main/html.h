// browser/main/html.h
// Extras that page_build() records next to the page (kept at the start of its arena).
#pragma once
#include "page.h"
int page_anchor_y(const page_t *p, const char *id);       // y of an id / <a name>, or -1
const char *page_refresh_url(const page_t *p);            // <meta refresh> target, or NULL
