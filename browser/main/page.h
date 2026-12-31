// browser/main/page.h - flat display list built by the single-pass HTML layout
#pragma once
#include <stddef.h>
#include <stdint.h>

enum { IT_TEXT, IT_RECT, IT_IMG, IT_CTRL };
enum { C_TEXT, C_PASSWORD, C_HIDDEN, C_CHECKBOX, C_RADIO, C_SUBMIT, C_SELECT, C_TEXTAREA };
#define VALUE_MAX 192
#define MAX_ITEMS 12000
#define MAX_LINKS 1500
#define MAX_CTRLS 96
#define MAX_FORMS 16
#define MAX_OPTS  48

#define ST_ZOOM 8                     // item style bit: scale is in halves (page text)
extern int page_zoom;                 // text size of new pages in halves: 1 = 0.5x ... 5 = 2.5x
extern int page_status;               // HTTP status of the page being built (image search messages)
// Pseudo hosts for built-in pages; they never reach the network
#define IMGVIEW_URL "https://image.invalid/"
#define SAVE_URL    "https://save.invalid/"
#define SAVED_URL   "https://saved.invalid/"
#define COPY_URL    "https://copy.invalid/"
#define DELETE_URL  "https://delete.invalid/"

typedef struct { uint8_t *base; size_t size, used; } arena_t;

typedef struct {
    uint8_t kind, style, scale;
    int16_t x, w, h, link, ctrl;      // link / ctrl are -1 when unused
    int32_t y, bg;                    // bg is -1 when transparent
    uint16_t fg, len;
    const char *text;
    const uint16_t *pix;
} item_t;

typedef struct {
    uint8_t type, checked;
    int8_t form;
    const char *name, *label;
    char *value;                      // VALUE_MAX bytes
    const char **opt_val, **opt_text;
    int nopt, sel;
} ctrl_t;

typedef struct { const char *action; uint8_t post; } form_t;

// Fetches and decodes an image no wider than max_w; pixels must come from the arena.
typedef const uint16_t *(*image_cb_t)(const char *url, int max_w, arena_t *a, int *w, int *h);

typedef struct {
    arena_t arena;
    item_t *items;  int nitems;
    const char **links; int nlinks;
    ctrl_t *ctrls;  int nctrls;
    form_t forms[MAX_FORMS]; int nforms;
    int height;
    uint16_t bg;
    char title[64];
    char *raw;                        // PSRAM copy of the laid-out source, for Save page offline
    size_t raw_len;
    uint8_t raw_plain;
} page_t;

void *arena_alloc(arena_t *a, size_t n);
void page_build(page_t *p, const char *html, size_t len, const char *base, int is_plain, image_cb_t img);
