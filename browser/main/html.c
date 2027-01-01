// browser/main/html.c - tokenizer, CSS subset and layout in one forward pass (no DOM)
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_heap_caps.h"
#include "page.h"
#include "url.h"
#include "font.h"
#include "html.h"

#define VIEW_W 314                     // the scrollbar takes the right edge
#define PAD 4
#define DEPTH 40
#define MAX_RULES 128
#define MAX_ANCHORS 128
#define IMG_MAX_W 308
#define GEN_MAX (96 * 1024)
#define RAW_MAX (1536 * 1024)
#define SHOTS 12                      // image results per page

int page_zoom = 2;
int page_status;
#define RGB(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

typedef struct {
    int32_t fg, bg;                  // -1 = inherit / none
    int8_t scale, bold, italic, underline, align, display;   // -1 = not set
    int16_t margin, padding;
} decl_t;

typedef struct { char tag[12], cls[24], id[24]; decl_t d; } rule_t;

typedef struct { char id[40]; int y; } anchor_t;
typedef struct { const char *refresh; int n; anchor_t a[MAX_ANCHORS]; } extra_t;   // first block of the arena

typedef struct {
    char tag[12];
    uint16_t fg;
    int32_t bg;
    uint8_t scale, style, align, hidden, pre, block;
    int16_t link, left, gap, list_n;
    uint8_t ordered;
} style_t;

typedef struct {
    page_t *p;
    const char *base;
    image_cb_t img;
    style_t st[DEPTH];
    int depth, overflow;
    rule_t *rules;
    int nrules;
    int x, y, line_h, line_first, space, images;
    int z;                           // page_zoom, fixed for this whole layout
    int glue;                        // a checkbox waits for the image or label after it
    int lone;                        // the last thing placed was an image or label with no checkbox
    struct { int x, y, h, first, items; } prev;      // the line flushed last
    extra_t *extra;
    int offline;
} ctx_t;

void *arena_alloc(arena_t *a, size_t n) {
    n = (n + 7) & ~(size_t)7;
    if (n > a->size - a->used) return NULL;
    void *r = a->base + a->used;
    a->used += n;
    memset(r, 0, n);
    return r;
}

static const char *dup_n(arena_t *a, const char *s, size_t n) {
    char *d = arena_alloc(a, n + 1);
    if (!d) return "";
    memcpy(d, s, n);
    return d;
}

// ---------- text decoding ----------
// ASCII, 1 for a non-breaking space, an Arabic code point (U+0600..U+06FF), or 0 for nothing
static int decode_char(const char **pp, const char *end) {
    const char *s = *pp;
    unsigned cp = (unsigned char)*s;
    if (cp == '&') {
        static const struct { const char *n; unsigned c; } E[] = {
            {"amp;", '&'}, {"lt;", '<'}, {"gt;", '>'}, {"quot;", '"'}, {"apos;", '\''}, {"nbsp;", 0xA0},
            {"copy;", 0xA9}, {"mdash;", 0x2014}, {"ndash;", 0x2013}, {"hellip;", 0x2026}, {"rsquo;", 0x2019},
            {"lsquo;", 0x2018}, {"ldquo;", 0x201C}, {"rdquo;", 0x201D}, {"bull;", 0x2022} };
        if (s + 2 < end && s[1] == '#') {
            char *stop;
            unsigned long v = (s[2] == 'x' || s[2] == 'X') ? strtoul(s + 3, &stop, 16) : strtoul(s + 2, &stop, 10);
            if (stop < end && *stop == ';') { cp = (unsigned)v; *pp = stop + 1; goto map; }
        }
        for (size_t i = 0; i < sizeof(E) / sizeof(E[0]); i++) {
            size_t n = strlen(E[i].n);
            if ((size_t)(end - s - 1) >= n && !memcmp(s + 1, E[i].n, n)) { *pp = s + 1 + n; cp = E[i].c; goto map; }
        }
        if (s + 1 < end && isalpha((unsigned char)s[1])) {      // &eacute; &Uuml; &ccedil; ...
            static const char *const ACC[] = { "acute;", "grave;", "circ;", "uml;", "tilde;", "cedil;", "ring;" };
            for (size_t i = 0; i < sizeof(ACC) / sizeof(ACC[0]); i++) {
                size_t n = strlen(ACC[i]);
                if ((size_t)(end - s - 2) >= n && !memcmp(s + 2, ACC[i], n)) { *pp = s + 2 + n; return (unsigned char)s[1]; }
            }
        }
        *pp = s + 1;
        return '&';
    }
    s++;
    if (cp >= 0x80) {
        int extra = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
        cp &= 0x3F >> extra;
        while (extra-- && s < end && (*s & 0xC0) == 0x80) cp = (cp << 6) | (*s++ & 0x3F);
    }
    *pp = s;
map:
    if (cp < 128) return (int)cp;
    if (cp == 0xA0) return 1;                               // non-breaking space
    if (ar_is(cp)) return (int)cp;
    if ((cp >= 0x200B && cp <= 0x200F) || (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069) || cp == 0xFEFF)
        return 0;                                           // joiners and direction marks
    if (cp == 0x2018 || cp == 0x2019) return '\'';
    if (cp == 0x201C || cp == 0x201D || cp == 0xAB || cp == 0xBB) return '"';
    if (cp >= 0x2010 && cp <= 0x2015) return '-';
    if (cp == 0x2022 || cp == 0xB7) return '*';
    if (cp == 0x2026) return '.';
    return latin_fold(cp);
}

// Plain ASCII (utf8 = 0, for URLs and form data) or with Arabic kept as UTF-8 (utf8 = 1, for titles)
static size_t decode_str(const char *s, const char *end, char *out, size_t n, int utf8) {
    size_t len = 0;
    while (s < end && len + 1 < n) {
        int c = decode_char(&s, end);
        if (!c) continue;
        if (ar_is((unsigned)c)) {
            if (!utf8) out[len++] = '?';
            else if (len + 2 >= n) break;
            else { out[len++] = (char)(0xC0 | c >> 6); out[len++] = (char)(0x80 | (c & 63)); }
        } else out[len++] = c == 1 || c == '\n' || c == '\t' ? ' ' : (char)c;
    }
    out[len] = 0;
    return len;
}

// Shaped and ready for lcd_text(): button labels and menu entries
static void decode_label(const char *s, const char *end, char *out, size_t n) {
    char u[192];
    decode_str(s, end, u, sizeof(u), 1);
    text_visual(u, out, n);
}

// Where the value of attribute "name" sits inside a tag body; returns 0 if absent
static int attr_span(const char *s, const char *end, const char *name, const char **from, const char **to) {
    size_t nl = strlen(name);
    while (s < end) {
        while (s < end && (isspace((unsigned char)*s) || *s == '/')) s++;
        const char *k = s;
        while (s < end && !isspace((unsigned char)*s) && *s != '=' && *s != '/') s++;
        size_t kl = (size_t)(s - k);
        while (s < end && isspace((unsigned char)*s)) s++;
        const char *v = s, *ve = s;
        if (s < end && *s == '=') {
            s++;
            while (s < end && isspace((unsigned char)*s)) s++;
            if (s < end && (*s == '"' || *s == '\'')) {
                char q = *s++;
                v = s;
                while (s < end && *s != q) s++;
                ve = s;
                if (s < end) s++;
            } else {
                v = s;
                while (s < end && !isspace((unsigned char)*s)) s++;
                ve = s;
            }
        }
        if (kl == nl && !strncasecmp(k, name, nl)) { *from = v; *to = ve; return 1; }
        if (!kl) s++;
    }
    return 0;
}

static int attr(const char *s, const char *end, const char *name, char *out, size_t n) {
    const char *v, *ve;
    out[0] = 0;
    if (!attr_span(s, end, name, &v, &ve)) return 0;
    decode_str(v, ve, out, n, 0);
    return 1;
}

// ---------- CSS ----------
static int32_t css_color(const char *v) {
    static const struct { const char *n; uint16_t c; } N[] = {
        {"black", 0}, {"white", 0xFFFF}, {"red", RGB(255,0,0)}, {"green", RGB(0,128,0)}, {"blue", RGB(0,0,255)},
        {"yellow", RGB(255,255,0)}, {"gray", RGB(128,128,128)}, {"grey", RGB(128,128,128)},
        {"silver", RGB(192,192,192)}, {"navy", RGB(0,0,128)}, {"orange", RGB(255,165,0)},
        {"purple", RGB(128,0,128)}, {"maroon", RGB(128,0,0)}, {"teal", RGB(0,128,128)} };
    if (*v == '#') {
        unsigned r, g, b;
        size_t n = strspn(v + 1, "0123456789abcdefABCDEF");
        if (n == 6 && sscanf(v + 1, "%2x%2x%2x", &r, &g, &b) == 3) return RGB(r, g, b);
        if (n == 3 && sscanf(v + 1, "%1x%1x%1x", &r, &g, &b) == 3) return RGB(r * 17, g * 17, b * 17);
    } else if (!strncasecmp(v, "rgb", 3)) {
        int r, g, b;
        const char *o = strchr(v, '(');
        if (o && sscanf(o + 1, "%d ,%d ,%d", &r, &g, &b) == 3) return RGB(r & 255, g & 255, b & 255);
    } else {
        for (size_t i = 0; i < sizeof(N) / sizeof(N[0]); i++)
            if (!strncasecmp(v, N[i].n, strlen(N[i].n))) return N[i].c;
    }
    return -1;
}

static const decl_t NO_DECL = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };

static int css_px(const char *v) {
    int n = atoi(v);
    if (strstr(v, "em")) n *= 12;
    return n < 0 ? 0 : n > 40 ? 40 : n;
}

static void css_decls(const char *s, const char *end, decl_t *d) {
    while (s < end) {
        const char *semi = memchr(s, ';', (size_t)(end - s));
        if (!semi) semi = end;
        const char *colon = memchr(s, ':', (size_t)(semi - s));
        if (colon) {
            char k[24], v[32];
            while (s < colon && isspace((unsigned char)*s)) s++;
            size_t kl = (size_t)(colon - s);
            while (kl && isspace((unsigned char)s[kl - 1])) kl--;
            snprintf(k, sizeof(k), "%.*s", (int)(kl < 23 ? kl : 23), s);
            const char *vs = colon + 1;
            while (vs < semi && isspace((unsigned char)*vs)) vs++;
            size_t vl = (size_t)(semi - vs);
            snprintf(v, sizeof(v), "%.*s", (int)(vl < 31 ? vl : 31), vs);
            if (!strcasecmp(k, "color")) d->fg = css_color(v);
            else if (!strcasecmp(k, "background-color") || !strcasecmp(k, "background")) d->bg = css_color(v);
            else if (!strcasecmp(k, "font-size")) {
                float f = (float)atof(v);
                if (strstr(v, "em")) f *= 14; else if (strchr(v, '%')) f *= 0.14f;
                d->scale = (f >= 18 || strstr(v, "large")) ? 2 : 1;
            }
            else if (!strcasecmp(k, "font-weight")) d->bold = !strncasecmp(v, "bold", 4) || atoi(v) >= 600;
            else if (!strcasecmp(k, "text-align")) d->align = !strncasecmp(v, "center", 6) ? 1 : !strncasecmp(v, "right", 5) ? 2 : 0;
            else if (!strcasecmp(k, "display")) d->display = !strncasecmp(v, "none", 4) ? 0 : !strncasecmp(v, "block", 5) ? 1 : 2;
            else if (!strncasecmp(k, "margin", 6) && (!k[6] || !strcasecmp(k + 6, "-top"))) d->margin = css_px(v);
            else if (!strcasecmp(k, "padding") || !strcasecmp(k, "padding-left")) d->padding = css_px(v);
        }
        s = semi + 1;
    }
}

// Only simple selectors (tag, .class, #id, tag.class); anything with combinators is skipped
static void css_sheet(ctx_t *c, const char *s, const char *end) {
    while (s < end) {
        const char *open = memchr(s, '{', (size_t)(end - s));
        if (!open) return;
        const char *close = open + 1;
        for (int depth = 1; close < end; close++) {
            if (*close == '{') depth++;
            else if (*close == '}' && --depth == 0) break;
        }
        while (s < open && isspace((unsigned char)*s)) s++;
        if (s < open && *s != '@') {
            decl_t d = NO_DECL;
            css_decls(open + 1, close, &d);
            while (s < open) {
                const char *comma = memchr(s, ',', (size_t)(open - s));
                const char *se = comma ? comma : open;
                while (s < se && isspace((unsigned char)*s)) s++;
                const char *t = se;
                while (t > s && isspace((unsigned char)t[-1])) t--;
                rule_t r = { .d = d };
                char *dst = r.tag;
                size_t cap = sizeof(r.tag), n = 0;
                int ok = t > s;
                for (const char *q = s; q < t && ok; q++) {
                    if (*q == '.') { dst = r.cls; cap = sizeof(r.cls); n = 0; }
                    else if (*q == '#') { dst = r.id; cap = sizeof(r.id); n = 0; }
                    else if (isalnum((unsigned char)*q) || *q == '-' || *q == '_') { if (n + 1 < cap) dst[n++] = (char)*q; }
                    else ok = 0;
                }
                if (ok && c->nrules < MAX_RULES) c->rules[c->nrules++] = r;
                s = se + 1;
            }
        }
        s = close + 1;
    }
}

static void apply(style_t *st, const decl_t *d, decl_t *box) {
    if (d->fg >= 0) st->fg = (uint16_t)d->fg;
    if (d->bg >= 0) st->bg = d->bg;
    if (d->scale > 0) st->scale = (uint8_t)d->scale;
    if (d->bold == 1) st->style |= 1; else if (d->bold == 0) st->style &= ~1;
    if (d->align >= 0) st->align = (uint8_t)d->align;
    if (d->display >= 0) box->display = d->display;
    if (d->margin >= 0) box->margin = d->margin;
    if (d->padding >= 0) box->padding = d->padding;
}

// ---------- layout ----------
static style_t *top(ctx_t *c) { return &c->st[c->depth]; }

static item_t *add_item(ctx_t *c, int kind) {
    if (c->p->nitems >= MAX_ITEMS) return NULL;
    item_t *it = &c->p->items[c->p->nitems++];
    memset(it, 0, sizeof(*it));
    it->kind = (uint8_t)kind;
    it->link = top(c)->link;
    it->ctrl = -1;
    it->bg = -1;
    it->scale = 1;
    return it;
}

// Mirrors items a..b inside the horizontal space they take
static void mirror(item_t *it, int a, int b) {
    int sum = it[a].x + it[b].x + it[b].w;
    for (int j = a; j <= b; j++) it[j].x = (int16_t)(sum - it[j].x - it[j].w);
}

// Puts a finished line into reading order. A line with more Arabic than left-to-right words
// runs right to left (returns 1 so it starts at the right); otherwise only its Arabic runs do.
static int order_rtl(ctx_t *c) {
    item_t *it = c->p->items;
    int first = c->line_first, n = c->p->nitems, ar = 0, ltr = 0, other = 0;
    for (int i = first; i < n; i++) {
        if (it[i].kind != IT_TEXT) other = 1;
        else if (it[i].style & ST_RTL) ar++;
        else if (!(it[i].style & ST_NEUTRAL)) ltr++;
    }
    if (!ar) return 0;
    int base = !other && ar > ltr;
    int join = base ? 0 : ST_RTL;                           // the kind of run that reads against the line
    if (base) mirror(it, first, n - 1);
    for (int i = first; i < n; i++) {
        if (it[i].kind != IT_TEXT || (it[i].style & (ST_RTL | ST_NEUTRAL)) != join) continue;
        int end = i;
        for (int j = i + 1; j < n && it[j].kind == IT_TEXT; j++) {
            int k = it[j].style & (ST_RTL | ST_NEUTRAL);
            if (k == join) end = j;
            else if (k != ST_NEUTRAL) break;
        }
        // after mirroring the whole line, a left-to-right run sits reversed: end is its left edge
        if (end > i) {
            if (base) {
                int sum = it[end].x + it[i].x + it[i].w;
                for (int j = i; j <= end; j++) it[j].x = (int16_t)(sum - it[j].x - it[j].w);
            } else mirror(it, i, end);
        }
        i = end;
    }
    return base;
}

static void flush_line(ctx_t *c) {
    if (c->p->nitems > c->line_first) {
        c->prev.x = c->x;
        c->prev.y = c->y;
        c->prev.h = c->line_h;
        c->prev.first = c->line_first;
        c->prev.items = c->p->nitems;
        int align = top(c)->align;
        if (order_rtl(c) && !align) align = 2;
        int shift = align ? (VIEW_W - PAD - c->x) / (align == 1 ? 2 : 1) : 0;
        if (shift > 0) c->prev.x += shift;
        for (int i = c->line_first; i < c->p->nitems; i++) {
            item_t *it = &c->p->items[i];
            if (it->kind == IT_RECT) continue;
            if (shift > 0) it->x += shift;
            it->y += c->line_h - it->h;                     // bottom-align mixed sizes
        }
    }
    c->y += c->line_h;
    c->line_h = 0;
    c->x = top(c)->left;
    c->space = 0;
    c->line_first = c->p->nitems;
}

static void gap(ctx_t *c, int g) {
    c->glue = c->lone = 0;
    if (c->line_h) flush_line(c);
    c->x = top(c)->left;
    if (c->y > PAD) c->y += g;
}

// Text size in halves: the zoom times the heading size, headings stopping at 3x
static int half_size(ctx_t *c) {
    int hs = c->z * top(c)->scale, cap = c->z > 6 ? c->z : 6;
    return hs > cap ? cap : hs;
}
static int line_px(int hs) { return hs == 1 ? 7 : 5 * hs; }     // glyph rows 2..11 of the 6x12 font

static void place(ctx_t *c, item_t *it, int w, int h) {
    int sp = c->space && c->x > top(c)->left ? text_cw(half_size(c)) : 0;
    if (c->x + sp + w > VIEW_W - PAD && c->x > top(c)->left) {
        c->p->nitems--;                                     // move the item past the line break
        item_t copy = *it;
        flush_line(c);
        it = &c->p->items[c->p->nitems++];
        *it = copy;
        sp = 0;
    }
    it->x = (int16_t)(c->x + sp);
    it->y = c->y;
    it->w = (int16_t)w;
    it->h = (int16_t)h;
    c->x += sp + w;
    c->space = 0;
    if (h > c->line_h) c->line_h = h;
}

static int in_tag(ctx_t *c, const char *tag) {
    for (int i = c->depth; i > 0; i--)
        if (!strcmp(c->st[i].tag, tag)) return 1;
    return 0;
}

// s holds drawable bytes (ASCII or Arabic glyph codes); flags is ST_RTL, ST_NEUTRAL or 0
static void word(ctx_t *c, const char *s, int n, int flags) {
    style_t *st = top(c);
    int hs = half_size(c), cw = text_cw(hs);
    c->glue = 0;
    c->lone = in_tag(c, "label");
    while (n > 0) {
        int fit = (VIEW_W - PAD - st->left) / cw;
        int k = n < fit ? n : (fit > 0 ? fit : 1);
        // Arabic is stored in screen order, so a word too long for one line starts from its right end
        const char *copy = dup_n(&c->p->arena, flags & ST_RTL ? s + n - k : s, (size_t)k);
        item_t *it = add_item(c, IT_TEXT);
        if (!it) return;
        it->text = copy;
        it->len = (uint16_t)strlen(copy);
        it->fg = st->fg;
        it->bg = st->bg;
        it->style = (uint8_t)(st->style | ST_ZOOM | flags);
        it->scale = (uint8_t)hs;
        place(c, it, k * cw, line_px(hs));
        if (!(flags & ST_RTL)) s += k;
        n -= k;
    }
}

// A word of ASCII and Arabic code points: shape it, then place it
static void emit(ctx_t *c, const uint16_t *w, int n) {
    char out[AR_RUN];
    int flags = 0, len = ar_visual(w, n, out, &flags);
    if (len) word(c, out, len, flags);
}

static void text_run(ctx_t *c, const char *s, const char *end) {
    uint16_t w[96];
    int n = 0;
    if (top(c)->hidden) return;
    while (s < end) {
        int ch = decode_char(&s, end);
        if (!ch || ch == '\r') continue;
        if (top(c)->pre) {
            if (ch == '\n') {
                if (n) emit(c, w, n);
                n = 0;
                if (!c->line_h) c->line_h = line_px(half_size(c));
                flush_line(c);
                continue;
            }
            if (ch == '\t') ch = ' ';
        } else if (ch == ' ' || ch == '\n' || ch == '\t' || ch == '\f') {
            if (n) emit(c, w, n);
            n = 0;
            c->space = 1;
            continue;
        }
        w[n++] = (uint16_t)(ch == 1 ? ' ' : ch);
        if (n == (int)(sizeof(w) / sizeof(w[0]))) { emit(c, w, n); n = 0; }
    }
    if (n) emit(c, w, n);
}

static int in_list(const char *tag, const char *list) {
    char key[16];
    snprintf(key, sizeof(key), " %s ", tag);
    return strstr(list, key) != NULL;
}

static void pop_to(ctx_t *c, const char *tag) {
    int i = c->depth;
    while (i > 0 && strcmp(c->st[i].tag, tag)) i--;
    if (i == 0) return;
    while (c->depth >= i) {
        style_t *s = top(c);
        int block = s->block, g = s->gap;
        if (!strcmp(s->tag, "form") || !strcmp(s->tag, "tr") || !strcmp(s->tag, "table")) c->glue = c->lone = 0;
        if (block && c->line_h && !c->glue) flush_line(c);
        c->depth--;
        if (block && !c->glue) { c->x = top(c)->left; c->y += g; c->space = 0; }
    }
}

// ---------- form controls ----------
static ctrl_t *new_ctrl(ctx_t *c, int type, const char *name, const char *value) {
    if (c->p->nctrls >= MAX_CTRLS) return NULL;
    ctrl_t *k = &c->p->ctrls[c->p->nctrls];
    k->value = arena_alloc(&c->p->arena, VALUE_MAX);
    if (!k->value) return NULL;
    snprintf(k->value, VALUE_MAX, "%s", value);
    k->type = (uint8_t)type;
    k->form = (int8_t)(c->p->nforms - 1);
    k->name = dup_n(&c->p->arena, name, strlen(name));
    k->label = "";
    c->p->nctrls++;
    return k;
}

static void show_ctrl(ctx_t *c, int w) {
    item_t *it = add_item(c, IT_CTRL);
    if (!it) return;
    it->ctrl = (int16_t)(c->p->nctrls - 1);
    it->link = -1;
    c->space = 1;
    place(c, it, w, 14);
    c->space = 1;
}

// 1 if an <img> or <label> follows with nothing but whitespace and comments in between
static int image_next(const char *s, const char *end) {
    while (s < end) {
        if (isspace((unsigned char)*s)) s++;
        else if (end - s >= 4 && !memcmp(s, "<!--", 4)) {
            for (s += 4; s + 3 <= end && memcmp(s, "-->", 3); s++) {}
            s += 3;
        } else break;
    }
    return end - s > 6 && (!strncasecmp(s, "<img", 4) || !strncasecmp(s, "<label", 6));
}

// Keeps a checkbox on the same line as its picture or label
static void pair_checkbox(ctx_t *c, const char *after, const char *end) {
    if (image_next(after, end) || !c->lone) { c->glue = 1; c->lone = 0; return; }
    c->lone = 0;
    if (!c->line_h && c->prev.items == c->p->nitems && c->p->nitems) {   // reopen the line just ended
        c->x = c->prev.x;
        c->y = c->prev.y;
        c->line_h = c->prev.h;
        c->line_first = c->p->nitems;                       // what is on it stays where it was put
    }
}

static const char *find_close(const char *s, const char *end, const char *tag) {
    size_t n = strlen(tag);
    for (; s + n + 2 <= end; s++)
        if (s[0] == '<' && s[1] == '/' && !strncasecmp(s + 2, tag, n)) return s;
    return end;
}

static void select_options(ctx_t *c, ctrl_t *k, const char *s, const char *end) {
    k->opt_val = arena_alloc(&c->p->arena, MAX_OPTS * sizeof(char *));
    k->opt_text = arena_alloc(&c->p->arena, MAX_OPTS * sizeof(char *));
    if (!k->opt_val || !k->opt_text) return;
    while (s < end && k->nopt < MAX_OPTS) {
        const char *lt = memchr(s, '<', (size_t)(end - s));
        if (!lt || lt + 7 >= end) break;
        const char *gt = memchr(lt, '>', (size_t)(end - lt));
        if (!gt) break;
        s = gt + 1;
        if (strncasecmp(lt + 1, "option", 6)) continue;
        const char *te = memchr(s, '<', (size_t)(end - s));
        if (!te) te = end;
        char text[48], val[96], sel[16];
        const char *a = s;
        while (a < te && isspace((unsigned char)*a)) a++;
        const char *b = te;
        while (b > a && isspace((unsigned char)b[-1])) b--;
        decode_label(a, b, text, sizeof(text));
        if (!attr(lt + 7, gt, "value", val, sizeof(val))) decode_str(a, b, val, sizeof(val), 0);
        if (attr(lt + 7, gt, "selected", sel, sizeof(sel))) k->sel = k->nopt;
        k->opt_text[k->nopt] = dup_n(&c->p->arena, text, strlen(text));
        k->opt_val[k->nopt] = dup_n(&c->p->arena, val, strlen(val));
        k->nopt++;
    }
}

// ---------- anchors and meta refresh ----------
static void add_anchor(ctx_t *c, const char *id) {
    extra_t *x = c->extra;
    if (!id[0] || x->n >= MAX_ANCHORS) return;
    snprintf(x->a[x->n].id, sizeof(x->a[0].id), "%s", id);
    x->a[x->n++].y = c->y + c->line_h;
}

static void meta_refresh(ctx_t *c, const char *a, const char *ae) {
    char eq[16], v[URL_MAX], url[URL_MAX];
    if (!attr(a, ae, "http-equiv", eq, sizeof(eq)) || strcasecmp(eq, "refresh")) return;
    if (!attr(a, ae, "content", v, sizeof(v)) || atoi(v) > 5 || atoi(v) < 2) return;   // long = page reload, < 2 s = bounce
    const char *s = v;
    while (*s && strncasecmp(s, "url=", 4)) s++;
    if (!*s) return;
    s += 4;
    if (*s == '\'' || *s == '"') s++;
    char target[URL_MAX];
    snprintf(target, sizeof(target), "%s", s);
    target[strcspn(target, "'\"")] = 0;
    if (!c->offline && url_resolve(c->base, target, url, sizeof(url)) && !strstr(url, ".invalid/")) c->extra->refresh = dup_n(&c->p->arena, url, strlen(url));
}

// ---------- tags ----------
static const char BLOCKS[] = " p div h1 h2 h3 h4 h5 h6 ul ol li blockquote pre table tr form section article "
                             "nav header footer main aside center figure dl dt dd fieldset body ";
static const char VOIDS[] = " br hr img input meta link area base col embed source track wbr ";

// Formats image_decode() cannot read: not worth a request
static int undecodable(const char *url) {
    size_t n = strcspn(url, "?#");
    static const char *const EXT[] = { ".svg", ".gif", ".webp", ".avif", ".ico" };
    for (size_t i = 0; i < sizeof(EXT) / sizeof(EXT[0]); i++) {
        size_t e = strlen(EXT[i]);
        if (n > e && !strncasecmp(url + n - e, EXT[i], e)) return 1;
    }
    return 0;
}

static const char *start_tag(ctx_t *c, const char *tag, const char *a, const char *ae,
                             const char *after, const char *end) {
    char v[URL_MAX], url[URL_MAX];

    if (!strcmp(tag, "meta")) { meta_refresh(c, a, ae); return after; }
    if (!strcmp(tag, "script") || !strcmp(tag, "template") || !strcmp(tag, "svg") || !strcmp(tag, "iframe"))
        return find_close(after, end, tag);
    if (!strcmp(tag, "style")) {
        const char *e = find_close(after, end, tag);
        css_sheet(c, after, e);
        return e;
    }
    if (!strcmp(tag, "title")) {
        const char *e = find_close(after, end, tag);
        decode_str(after, e, c->p->title, sizeof(c->p->title), 1);      // UTF-8: shaped where drawn
        return e;
    }

    int block = in_list(tag, BLOCKS);
    if (block && !strcmp(top(c)->tag, "p")) pop_to(c, "p");
    if (!strcmp(tag, "li") || !strcmp(tag, "tr")) {
        const char *stop = tag[0] == 'l' ? " ul ol " : " table ";
        for (int i = c->depth; i > 0 && !in_list(c->st[i].tag, stop); i--)
            if (!strcmp(c->st[i].tag, tag)) { pop_to(c, tag); break; }
    }

    style_t st = *top(c);
    snprintf(st.tag, sizeof(st.tag), "%s", tag);
    st.gap = 0;
    decl_t box = NO_DECL;
    int indent = 0, vgap = 0;

    if (tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6' && !tag[2]) { st.scale = tag[1] <= '2' ? 2 : 1; st.style |= 1; vgap = 6; }
    else if (!strcmp(tag, "p") || !strcmp(tag, "table") || !strcmp(tag, "form")) vgap = 4;
    else if (!strcmp(tag, "b") || !strcmp(tag, "strong")) st.style |= 1;
    else if (!strcmp(tag, "i") || !strcmp(tag, "em")) st.style |= 2;
    else if (!strcmp(tag, "u")) st.style |= 4;
    else if (!strcmp(tag, "code")) st.fg = RGB(150, 40, 40);
    else if (!strcmp(tag, "pre")) { st.pre = 1; st.bg = RGB(232, 232, 232); vgap = 4; }
    else if (!strcmp(tag, "blockquote")) { indent = 14; st.fg = RGB(80, 80, 80); vgap = 4; }
    else if (!strcmp(tag, "ul") || !strcmp(tag, "ol")) { indent = 14; st.list_n = 0; st.ordered = tag[0] == 'o'; vgap = 3; }
    else if (!strcmp(tag, "th")) st.style |= 1;
    else if (!strcmp(tag, "center")) st.align = 1;
    else if (!strcmp(tag, "a") && attr(a, ae, "href", v, sizeof(v))) {
        const char *frag = strchr(v, '#');
        int ok = 0;
        if (v[0] == '#') { snprintf(url, sizeof(url), "%s", v); ok = v[1] != 0; }       // jump within this page
        else if (url_resolve(c->base, v, url, sizeof(url))) {
            ok = 1;
            if (frag && strlen(url) + strlen(frag) < sizeof(url)) strcat(url, frag);
        }
        if (c->p->nlinks < MAX_LINKS && ok) {
            st.link = (int16_t)c->p->nlinks;
            c->p->links[c->p->nlinks++] = dup_n(&c->p->arena, url, strlen(url));
            st.fg = RGB(0, 60, 200);
            st.style |= 4;
        }
    }

    // stylesheet (tag, then class, then id), then inline style
    char cls[96], id[32];
    attr(a, ae, "class", cls, sizeof(cls));
    attr(a, ae, "id", id, sizeof(id));
    add_anchor(c, id);
    if (!strcmp(tag, "a") && attr(a, ae, "name", v, sizeof(v))) add_anchor(c, v);
    for (int pass = 0; pass < 3; pass++) {
        for (int i = 0; i < c->nrules; i++) {
            rule_t *r = &c->rules[i];
            if ((r->id[0] ? 2 : r->cls[0] ? 1 : 0) != pass) continue;
            if (r->tag[0] && strcasecmp(r->tag, tag)) continue;
            if (r->id[0] && strcmp(r->id, id)) continue;
            if (r->cls[0]) {
                char pad[100], key[28];
                snprintf(pad, sizeof(pad), " %s ", cls);
                snprintf(key, sizeof(key), " %s ", r->cls);
                if (!strstr(pad, key)) continue;
            }
            apply(&st, &r->d, &box);
        }
    }
    if (attr(a, ae, "style", v, sizeof(v))) {
        decl_t d = NO_DECL;
        css_decls(v, v + strlen(v), &d);
        apply(&st, &d, &box);
    }
    if (attr(a, ae, "hidden", v, sizeof(v)) || box.display == 0) st.hidden = 1;
    if (box.display == 1) block = 1; else if (box.display == 2) block = 0;
    if (!strcmp(tag, "body") && st.bg >= 0) { c->p->bg = (uint16_t)st.bg; st.bg = -1; }
    if (box.margin >= 0) vgap = box.margin;
    if (box.padding > 0) indent += box.padding;
    st.block = (uint8_t)block;

    if (!strcmp(tag, "br")) {
        if (!st.hidden && !c->glue) { if (!c->line_h) c->line_h = line_px(half_size(c)); flush_line(c); }
        return after;
    }
    if (in_list(tag, VOIDS)) {
        if (st.hidden) {
            char type[16];
            attr(a, ae, "type", type, sizeof(type));
            if (strcmp(tag, "input") || strcasecmp(type, "hidden")) return after;
        }
        if (!strcmp(tag, "hr")) {
            gap(c, 4);
            item_t *it = add_item(c, IT_RECT);
            if (it) { it->x = PAD; it->y = c->y; it->w = VIEW_W - 2 * PAD; it->h = 1; it->fg = RGB(150, 150, 150); it->link = -1; }
            c->y += 5;
            c->line_first = c->p->nitems;
        } else if (!strcmp(tag, "img")) {
            int w = 0, h = 0;
            const uint16_t *px = NULL;
            char num[8];
            const char *alt = NULL, *alt_end = NULL;
            attr_span(a, ae, "alt", &alt, &alt_end);
            int tiny = (attr(a, ae, "width", num, sizeof(num)) && atoi(num) <= 2 && atoi(num) >= 0 && isdigit((unsigned char)num[0])) ||
                       (attr(a, ae, "height", num, sizeof(num)) && atoi(num) <= 2 && isdigit((unsigned char)num[0]));
            if (tiny) return after;                             // tracking pixel
            int room = VIEW_W - PAD - st.left;
            if (c->glue) room -= 16;                            // leave space for its checkbox
            if (room > IMG_MAX_W) room = IMG_MAX_W;
            if (attr(a, ae, "data-w", num, sizeof(num)) && atoi(num) > 0 && atoi(num) < room) room = atoi(num);
            if (c->img && c->images < SHOTS) {
                int counted = 0;
                for (int pass = 0; pass < 2 && !px; pass++) {
                    if (!attr(a, ae, pass ? "data-fallback" : "src", v, sizeof(v)) || !v[0] ||
                        !url_resolve(c->base, v, url, sizeof(url)) || undecodable(url)) continue;
                    if (!counted++) c->images++;
                    px = c->img(url, room, &c->p->arena, &w, &h);
                }
            }
            if (px && w <= 2 && h <= 2) return after;
            if (px) {
                item_t *it = add_item(c, IT_IMG);
                if (it) { it->pix = px; it->text = dup_n(&c->p->arena, url, strlen(url)); place(c, it, w, h); c->glue = 0; c->lone = 1; }
            } else if (alt != alt_end) {
                word(c, "[", 1, ST_NEUTRAL);
                text_run(c, alt, alt_end);
                word(c, "]", 1, ST_NEUTRAL);
                c->lone = 1;
            }
        } else if (!strcmp(tag, "input")) {
            char type[16], name[64], val[VALUE_MAX], tmp[8];
            attr(a, ae, "type", type, sizeof(type));
            attr(a, ae, "name", name, sizeof(name));
            attr(a, ae, "value", val, sizeof(val));
            int t = !strcasecmp(type, "hidden") ? C_HIDDEN : !strcasecmp(type, "checkbox") ? C_CHECKBOX
                  : !strcasecmp(type, "radio") ? C_RADIO : !strcasecmp(type, "password") ? C_PASSWORD
                  : (!strcasecmp(type, "submit") || !strcasecmp(type, "button") || !strcasecmp(type, "image")) ? C_SUBMIT : C_TEXT;
            if (!strcasecmp(type, "file") || !strcasecmp(type, "reset")) return after;
            if (!val[0] && (t == C_CHECKBOX || t == C_RADIO)) strcpy(val, "on");
            ctrl_t *k = new_ctrl(c, t, name, val);
            if (!k) return after;
            k->checked = (uint8_t)attr(a, ae, "checked", tmp, sizeof(tmp));
            if (t == C_CHECKBOX) pair_checkbox(c, after, end);
            if (t == C_SUBMIT) {
                char shown[64] = "Submit";
                const char *v0, *v1;
                if (val[0] && attr_span(a, ae, "value", &v0, &v1)) decode_label(v0, v1, shown, sizeof(shown));
                const char *label = shown;
                k->label = dup_n(&c->p->arena, label, strlen(label));
                int w = (int)strlen(label) * 6 + 10;
                show_ctrl(c, w > 200 ? 200 : w);
            } else if (t != C_HIDDEN) {
                show_ctrl(c, (t == C_CHECKBOX || t == C_RADIO) ? 12 : 150);
            }
        }
        return after;
    }

    if (!strcmp(tag, "form") && c->p->nforms < MAX_FORMS) {
        form_t *f = &c->p->forms[c->p->nforms++];
        char m[8];
        attr(a, ae, "method", m, sizeof(m));
        f->post = !strcasecmp(m, "post");
        attr(a, ae, "action", v, sizeof(v));
        if (!url_resolve(c->base, v, url, sizeof(url))) snprintf(url, sizeof(url), "%s", c->base);
        f->action = dup_n(&c->p->arena, url, strlen(url));
    }

    int is_select = !strcmp(tag, "select"), is_area = !strcmp(tag, "textarea"), is_button = !strcmp(tag, "button");
    if (is_select || is_area || is_button) {
        const char *e = find_close(after, end, tag);
        char name[64], text[VALUE_MAX];
        attr(a, ae, "name", name, sizeof(name));
        if (st.hidden) return e;
        if (is_select) {
            ctrl_t *k = new_ctrl(c, C_SELECT, name, "");
            if (k) { select_options(c, k, after, e); show_ctrl(c, 120); }
        } else if (is_area) {
            decode_str(after, e, text, sizeof(text), 0);
            if (new_ctrl(c, C_TEXTAREA, name, text)) show_ctrl(c, 220);
        } else {
            size_t n = 0;
            int in = 0;
            for (const char *q = after; q < e && n + 1 < 40; q++) {
                if (*q == '<') in = 1;
                else if (*q == '>') in = 0;
                else if (!in && !(isspace((unsigned char)*q) && (!n || text[n - 1] == ' ')))
                    text[n++] = isspace((unsigned char)*q) ? ' ' : *q;
            }
            char label[40], val[96];
            decode_label(text, text + n, label, sizeof(label));
            attr(a, ae, "value", val, sizeof(val));
            ctrl_t *k = new_ctrl(c, C_SUBMIT, name, val);
            if (k) {
                k->label = dup_n(&c->p->arena, label, strlen(label));
                show_ctrl(c, (int)strlen(label) * 6 + 10);
            }
        }
        return e;
    }

    if (c->depth + 1 >= DEPTH) { c->overflow++; return after; }
    if (block && !st.hidden) {
        if (c->line_h && !c->glue) flush_line(c);
        if (c->y > PAD && !c->glue) c->y += vgap;
        st.gap = (int16_t)vgap;
    } else if (st.hidden) {
        st.block = 0;
    }
    st.left = (int16_t)(st.left + indent > 160 ? 160 : st.left + indent);
    c->st[++c->depth] = st;
    if (block && !st.hidden && !c->glue) c->x = st.left;

    if (!strcmp(tag, "li") && !st.hidden) {
        char mark[12] = "*";
        if (st.ordered) {
            for (int i = c->depth - 1; i > 0; i--)
                if (!strcmp(c->st[i].tag, "ol")) { snprintf(mark, sizeof(mark), "%d.", ++c->st[i].list_n); break; }
        }
        word(c, mark, (int)strlen(mark), ST_NEUTRAL);
        c->space = 1;
    } else if ((!strcmp(tag, "td") || !strcmp(tag, "th")) && !st.hidden && c->line_h) {
        c->space = 1;
        word(c, "|", 1, ST_NEUTRAL);
        c->space = 1;
    }
    return after;
}

// ---------- image search: results and preview become a small HTML page ----------
typedef struct { char img[URL_MAX], thumb[URL_MAX], src[URL_MAX], title[48]; int order; } shot_t;
typedef struct { char *p; size_t n; } out_t;

static void put(out_t *o, const char *s) {
    size_t n = strlen(s);
    if (o->n + n + 1 > GEN_MAX) return;
    memcpy(o->p + o->n, s, n + 1);
    o->n += n;
}

// Attribute- and text-safe; URLs also get non-ASCII percent-encoded, which attr() would otherwise fold
static void put_esc(out_t *o, const char *s, int is_url) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        char one[4] = { *s, 0 };
        if (is_url && (c >= 128 || c <= 32)) snprintf(one, sizeof(one), "%%%02X", c);
        put(o, c == '&' ? "&amp;" : c == '<' ? "&lt;" : c == '>' ? "&gt;" : c == '"' ? "&quot;" : c == '\'' ? "&#39;" : one);
    }
}

// --- just enough JSON: values are found in place, nothing is allocated
static const char *js_ws(const char *s, const char *e) {
    while (s < e && (isspace((unsigned char)*s) || *s == ',' || *s == ':')) s++;
    return s;
}

static const char *js_skip(const char *s, const char *e) {
    int depth = 0, q = 0;
    for (; s < e; s++) {
        if (q) {
            if (*s == '\\') s++;
            else if (*s == '"') { q = 0; if (!depth) return s + 1; }
        } else if (*s == '"') q = 1;
        else if (*s == '{' || *s == '[') depth++;
        else if (*s == '}' || *s == ']') { if (!depth) return s; if (!--depth) return s + 1; }
        else if (!depth && (*s == ',' || isspace((unsigned char)*s))) return s;
    }
    return e;
}

// Value of "key" in the object at s, or NULL
static const char *js_get(const char *s, const char *e, const char *key) {
    if (!s || s >= e || *s != '{') return NULL;
    size_t kl = strlen(key);
    for (s = js_ws(s + 1, e); s < e && *s == '"';) {
        const char *k = s + 1, *after = js_skip(s, e), *v = js_ws(after, e);
        if ((size_t)(after - k) == kl + 1 && !memcmp(k, key, kl)) return v;
        s = js_ws(js_skip(v, e), e);
    }
    return NULL;
}

// Copies a string value, undoing escapes; \uXXXX becomes UTF-8
static void js_str(const char *s, const char *e, char *out, size_t n) {
    size_t len = 0;
    out[0] = 0;
    if (!s || s >= e || *s != '"') return;
    for (s++; s < e && *s != '"' && len + 4 < n; s++) {
        if (*s != '\\') { out[len++] = *s; continue; }
        if (++s >= e) break;
        if (*s == 'u' && s + 4 < e) {
            char hex[5] = { s[1], s[2], s[3], s[4], 0 };
            unsigned cp = (unsigned)strtoul(hex, NULL, 16);
            s += 4;
            if (cp < 0x80) out[len++] = (char)cp;
            else if (cp < 0x800) { out[len++] = (char)(0xC0 | cp >> 6); out[len++] = (char)(0x80 | (cp & 63)); }
            else { out[len++] = (char)(0xE0 | cp >> 12); out[len++] = (char)(0x80 | ((cp >> 6) & 63)); out[len++] = (char)(0x80 | (cp & 63)); }
        } else out[len++] = *s == 'n' || *s == 't' || *s == 'r' ? ' ' : *s;
    }
    out[len] = 0;
}

static int undecodable(const char *url);

static int searx_json(const char *s, const char *e, shot_t *sh) {
    const char *a = js_get(js_ws(s, e), e, "results");
    int n = 0;
    if (!a || *a != '[') return 0;
    for (a = js_ws(a + 1, e); a < e && *a == '{' && n < SHOTS; a = js_ws(js_skip(a, e), e)) {
        shot_t *x = &sh[n];
        js_str(js_get(a, e, "img_src"), e, x->img, sizeof(x->img));
        int openverse = !x->img[0];                             // Openverse: url is the image
        if (openverse) js_str(js_get(a, e, "url"), e, x->img, sizeof(x->img));
        js_str(js_get(a, e, "thumbnail_src"), e, x->thumb, sizeof(x->thumb));
        if (!x->thumb[0]) js_str(js_get(a, e, "thumbnail"), e, x->thumb, sizeof(x->thumb));
        js_str(js_get(a, e, openverse ? "foreign_landing_url" : "url"), e, x->src, sizeof(x->src));
        js_str(js_get(a, e, "title"), e, x->title, sizeof(x->title));
        if (x->img[0]) n++;
    }
    return n;
}

static int shot_cmp(const void *a, const void *b) { return ((const shot_t *)a)->order - ((const shot_t *)b)->order; }

// *matches counts every result the API returned, whether or not it can be shown
static int commons_json(const char *s, const char *e, shot_t *sh, int *matches) {
    const char *pages = js_get(js_get(js_ws(s, e), e, "query"), e, "pages");
    int n = 0;
    if (!pages || *pages != '{') return 0;
    for (const char *k = js_ws(pages + 1, e); k < e && *k == '"' && n < SHOTS;) {
        const char *v = js_ws(js_skip(k, e), e), *info = js_get(v, e, "imageinfo");
        k = js_ws(js_skip(v, e), e);
        (*matches)++;
        if (!info || *info != '[') continue;
        info = js_ws(info + 1, e);
        shot_t *x = &sh[n];
        js_str(js_get(info, e, "thumburl"), e, x->img, sizeof(x->img));
        js_str(js_get(info, e, "url"), e, x->thumb, sizeof(x->thumb));           // the original
        if (!x->img[0] || (undecodable(x->img) && !undecodable(x->thumb))) snprintf(x->img, sizeof(x->img), "%s", x->thumb);
        if (undecodable(x->img)) continue;                                        // nothing we can draw
        js_str(js_get(info, e, "descriptionurl"), e, x->src, sizeof(x->src));
        js_str(js_get(v, e, "title"), e, x->title, sizeof(x->title));
        const char *idx = js_get(v, e, "index");
        x->order = idx ? atoi(idx) : 99;
        snprintf(x->thumb, sizeof(x->thumb), "%s", x->img);
        char *w = strstr(x->thumb, "/330px-");                  // grid tiles need less
        if (w) memcpy(w, "/250px-", 7);
        if (x->img[0]) n++;
    }
    qsort(sh, (size_t)n, sizeof(*sh), shot_cmp);
    return n;
}

// Next <name ...> tag at or after s: returns its end, with the attribute span in a/ae
static const char *next_tag(const char *s, const char *e, const char *name, const char **a, const char **ae) {
    size_t nl = strlen(name);
    for (; s + nl + 2 < e; s++) {
        if (*s != '<' || strncasecmp(s + 1, name, nl) || !isspace((unsigned char)s[1 + nl])) continue;
        const char *q = s + 1 + nl;
        char quote = 0;
        *a = q;
        while (q < e && (quote || *q != '>')) {
            if (quote) { if (*q == quote) quote = 0; }
            else if (*q == '"' || *q == '\'') quote = *q;
            q++;
        }
        *ae = q;
        return q < e ? q + 1 : e;
    }
    return NULL;
}

// SearXNG's HTML results (JSON off), and any plain page of linked thumbnails such as Mojeek's
static int html_shots(const char *s, const char *e, const char *base, shot_t *sh) {
    int n = 0;
    const char *a, *ae, *q = s;
    char v[URL_MAX], cls[64];
    int searx = strstr(base, "categories=images") != NULL;
    while (n < SHOTS && (q = next_tag(q, e, "a", &a, &ae)) != NULL) {
        const char *close = find_close(q, e, "a"), *ia, *iae;
        char href[URL_MAX];
        if (!attr(a, ae, "href", href, sizeof(href)) || !next_tag(q, close, "img", &ia, &iae)) continue;
        shot_t *x = &sh[n];
        if (!attr(ia, iae, "data-src", v, sizeof(v))) attr(ia, iae, "src", v, sizeof(v));
        attr(ia, iae, "class", cls, sizeof(cls));
        if (searx && !strstr(cls, "image_thumbnail")) continue;
        if (!v[0] || strstr(v, "logo") || strstr(v, "favicon") || strstr(v, ".svg")) continue;
        if (!url_resolve(base, v, x->thumb, sizeof(x->thumb))) continue;
        if (!url_resolve(base, href, x->src, sizeof(x->src))) continue;
        attr(ia, iae, "alt", x->title, sizeof(x->title));
        int direct = searx || strstr(x->src, ".jpg") || strstr(x->src, ".jpeg") || strstr(x->src, ".png");
        snprintf(x->img, sizeof(x->img), "%s", direct ? x->src : x->thumb);
        if (searx) {                                            // the source page follows in the detail box
            const char *u = strstr(q, "result-url"), *ua, *uae, *next = strstr(q, "<article");
            if (u && (!next || u < next) && next_tag(u, e, "a", &ua, &uae) && attr(ua, uae, "href", v, sizeof(v)))
                url_resolve(base, v, x->src, sizeof(x->src));
        }
        n++;
    }
    return n;
}

static int hexd(char c) { return isdigit((unsigned char)c) ? c - '0' : (c | 32) - 'a' + 10; }

static void query_value(const char *url, char key, char *out, size_t n) {
    size_t len = 0;
    out[0] = 0;
    for (const char *p = strchr(url, '?'); p; p = strchr(p + 1, '&')) {
        if (p[1] != key || p[2] != '=') continue;
        for (p += 3; *p && *p != '&' && len + 1 < n; p++) {
            if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
                out[len++] = (char)(hexd(p[1]) << 4 | hexd(p[2]));
                p += 2;
            } else out[len++] = *p == '+' ? ' ' : *p;
        }
        out[len] = 0;
        return;
    }
}

// Link to the preview page, dropping the least useful fields if it would not fit in URL_MAX
static void preview_url(const shot_t *x, char *out, char *tmp) {
    static const char KEY[] = "itsn";
    const char *val[4] = { x->img, x->thumb, x->src, x->title };
    size_t len = (size_t)snprintf(out, URL_MAX, "%s?", IMGVIEW_URL);
    int order[4] = { 0, 2, 1, 3 };
    for (int j = 0; j < 4; j++) {
        int i = order[j];
        url_encode(val[i], tmp, URL_MAX * 3);
        if (len + strlen(tmp) + 4 < URL_MAX - 8) len += (size_t)snprintf(out + len, URL_MAX - len, "%c=%s&", KEY[i], tmp);
        else if (i == 0) { snprintf(out, URL_MAX, "%s", x->img); return; }   // too long: open the image itself
    }
    out[len - 1] = 0;
}

// Returns a generated page for image-search URLs, else NULL
static char *image_page(const char *body, size_t len, const char *base, size_t *out_len) {
    int view = !strncmp(base, IMGVIEW_URL, strlen(IMGVIEW_URL));
    int commons = strstr(base, "commons.wikimedia.org/w/api.php") != NULL;
    int searx = strstr(base, "/search?") && strstr(base, "categories=images");
    int mojeek = strstr(base, "mojeek.com/search") && strstr(base, "fmt=images");
    int openverse = strstr(base, "api.openverse.org/v1/images") != NULL;
    if (!view && !commons && !searx && !mojeek && !openverse) return NULL;

    out_t o = { heap_caps_malloc(GEN_MAX, MALLOC_CAP_SPIRAM), 0 };
    shot_t *sh = heap_caps_calloc(SHOTS, sizeof(*sh), MALLOC_CAP_SPIRAM);
    char *link = heap_caps_malloc(URL_MAX * 4, MALLOC_CAP_SPIRAM);
    if (!o.p || !sh || !link) { free(o.p); free(sh); free(link); return NULL; }
    o.p[0] = 0;

    if (view) {
        shot_t *x = sh;
        query_value(base, 'i', x->img, sizeof(x->img));
        query_value(base, 't', x->thumb, sizeof(x->thumb));
        query_value(base, 's', x->src, sizeof(x->src));
        query_value(base, 'n', x->title, sizeof(x->title));
        put(&o, "<title>Image: ");
        put_esc(&o, x->title, 0);
        put(&o, "</title><p>");
        if (x->src[0]) { put(&o, "<a href='"); put_esc(&o, x->src, 1); put(&o, "'>[Open Source Page]</a> "); }
        put(&o, "<a href='" COPY_URL "'>[Copy Image URL]</a> <a href='" SAVE_URL "'>[Save Image]</a></p><p>");
        put_esc(&o, x->title, 0);
        put(&o, "</p><img alt='preview unavailable' data-w='308' src='");
        put_esc(&o, x->img, 1);
        put(&o, "' data-fallback='");
        put_esc(&o, x->thumb, 1);
        put(&o, "'>");
    } else {
        const char *e = body + len, *first = js_ws(body, e);
        int json = first < e && *first == '{';
        int matches = 0;
        int n = json ? (commons ? commons_json(body, e, sh, &matches) : searx_json(body, e, sh))
                     : commons ? 0 : html_shots(body, e, base, sh);
        put(&o, "<title>Images</title>");
        if (searx) {                                            // which host answered
            char host[96];
            snprintf(host, sizeof(host), "<p>%.*s, HTTP %d</p>", (int)(strstr(base, "/search?") - base), base, page_status);
            put(&o, host);
        }
        if (searx && !json && n) put(&o, "<p>JSON is off here: showing the HTML results.</p>");
        if (!n) {
            char line[160], why[96] = "";
            if (commons && json) js_str(js_get(js_get(js_ws(body, e), e, "error"), e, "info"), e, why, sizeof(why));
            if (commons && !json) snprintf(line, sizeof(line), "<p><b>HTTP %d</b>: the reply is not JSON (%u bytes).</p>",
                                           page_status, (unsigned)len);
            else snprintf(line, sizeof(line), "<p><b>HTTP %d</b>, %d matches, none that can be shown.</p>", page_status, matches);
            put(&o, line);
            if (why[0]) { put(&o, "<p>API error: "); put_esc(&o, why, 0); put(&o, "</p>"); }
            if (searx) put(&o, "<p>This SearXNG instance may be rate-limiting, blocking bots or have JSON disabled. "
                              "Change it in Settings (gear) &gt; SearXNG, or pick another image engine.</p>");
            else put(&o, "<p>Try other words or another image engine.</p>");
        }
        for (int i = 0; i < n; i++) {
            shot_t *x = &sh[i];
            preview_url(x, link, link + URL_MAX);
            put(&o, "<a href='");
            put_esc(&o, link, 1);
            put(&o, "'><img data-w='148' src='");
            put_esc(&o, x->thumb[0] ? x->thumb : x->img, 1);
            put(&o, "' data-fallback='");
            put_esc(&o, x->img, 1);
            put(&o, "' alt='");
            put_esc(&o, x->title[0] ? x->title : "image", 0);
            put(&o, "'></a> ");
        }
    }
    free(sh);
    free(link);
    *out_len = o.n;
    return o.p;
}

static void parse(ctx_t *c, const char *s, const char *end, int is_plain) {
    while (s < end && c->p->nitems < MAX_ITEMS - 1) {
        if (is_plain) { text_run(c, s, end); break; }
        const char *lt = memchr(s, '<', (size_t)(end - s));
        if (!lt) lt = end;
        if (lt > s) text_run(c, s, lt);
        if (lt + 1 >= end) break;
        s = lt + 1;
        if (end - s >= 3 && !memcmp(s, "!--", 3)) {
            const char *q = s + 3;
            while (q + 3 <= end && memcmp(q, "-->", 3)) q++;
            s = q + 3 <= end ? q + 3 : end;
            continue;
        }
        int closing = *s == '/';
        if (closing) s++;
        if (s >= end) break;
        if (!isalpha((unsigned char)*s) && *s != '!' && *s != '?') { text_run(c, lt, s); continue; }
        char tag[12];
        int n = 0;
        while (s < end && (isalnum((unsigned char)*s) || *s == '!' || *s == '?' || *s == '-')) {
            if (n < 11) tag[n++] = (char)tolower((unsigned char)*s);
            s++;
        }
        tag[n] = 0;
        const char *a = s;
        char quote = 0;
        while (s < end && (quote || *s != '>')) {
            if (quote) { if (*s == quote) quote = 0; }
            else if ((*s == '"' || *s == '\'') && s > a && s[-1] == '=') quote = *s;
            s++;
        }
        const char *ae = s;
        if (s < end) s++;
        if (closing) {
            if (c->overflow) c->overflow--;
            else pop_to(c, tag);
        } else {
            s = start_tag(c, tag, a, ae, s, end);
        }
    }
}

// ---------- DuckDuckGo's bot check ----------
static int contains(const char *s, size_t len, const char *what) {
    size_t n = strlen(what);
    for (const char *e = s + len; s + n <= e; s++)
        if (!memcmp(s, what, n)) return 1;
    return 0;
}

// The duck puzzle cannot be passed from here, so say why and offer other search engines
static int ddg_note(const char *html, size_t len, const char *base, char *out, size_t n) {
    const char *sep = strstr(base, "://");
    if (!sep) return 0;
    size_t hl = strcspn(sep + 3, "/?#");
    if (hl < 14 || strncasecmp(sep + 3 + hl - 14, "duckduckgo.com", 14)) return 0;
    if (contains(html, len, "result-link")) return 0;      // ordinary results
    if (!contains(html, len, "anomaly-modal") && !contains(html, len, "anomaly.js") &&
        !contains(html, len, "error-lite") && !contains(html, len, "challenge-form")) return 0;
    char q[96], enc[300];
    query_value(base, 'q', q, sizeof(q));
    url_encode(q, enc, sizeof(enc));
    snprintf(out, n, "<p><b>DuckDuckGo's bot check</b> runs on its server and blocks non-browser clients like this "
                     "one, so solving it here just loops. Try instead:</p><p>"
                     "<a href='http://frogfind.com/%s%s'>FrogFind</a> | "
                     "<a href='https://search.marginalia.nu/%s%s'>Marginalia</a> | "
                     "<a href='https://wiby.me/%s%s'>Wiby</a></p><hr>",
             enc[0] ? "?q=" : "", enc, enc[0] ? "search?query=" : "", enc, enc[0] ? "?q=" : "", enc);
    return 1;
}

void page_build(page_t *p, const char *html, size_t len, const char *base, int is_plain, image_cb_t img) {
    ctx_t c;                        // on the stack: the loader task and the UI both build pages
    memset(&c, 0, sizeof(c));
    p->arena.used = 0;
    p->nitems = p->nlinks = p->nctrls = p->nforms = 0;
    p->title[0] = 0;
    p->bg = 0xFFFF;
    c.extra = arena_alloc(&p->arena, sizeof(extra_t));        // must stay the first allocation
    p->items = arena_alloc(&p->arena, MAX_ITEMS * sizeof(item_t));
    p->links = arena_alloc(&p->arena, MAX_LINKS * sizeof(char *));
    p->ctrls = arena_alloc(&p->arena, MAX_CTRLS * sizeof(ctrl_t));
    c.rules = arena_alloc(&p->arena, MAX_RULES * sizeof(rule_t));
    if (!c.extra || !p->items || !p->links || !p->ctrls || !c.rules) { p->height = 0; return; }
    char *made = NULL, saved_base[URL_MAX];
    if (!strncmp(base, SAVED_URL, strlen(SAVED_URL))) {       // offline copy: resolve against where it came from
        int plain = 0, used = 0;
        const char *nl = memchr(html, '\n', len);
        if (nl && sscanf(html, "<!--saved-from:%d %767s%n", &plain, saved_base, &used) == 2) {
            base = saved_base;
            is_plain = plain;
            len -= (size_t)(nl + 1 - html);
            html = nl + 1;
            c.offline = 1;
            img = NULL;                                        // works with Wi-Fi off
        }
    } else if ((made = image_page(html, len, base, &len)) != NULL) {
        html = made;
        is_plain = 0;
    }
    if (len && len <= RAW_MAX && strncmp(base, "https://about.invalid/", 22) &&
        (p->raw = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM)) != NULL) {
        memcpy(p->raw, html, len);
        p->raw[len] = 0;
        p->raw_len = len;
        p->raw_plain = (uint8_t)(is_plain != 0);
    }
    c.p = p;
    c.z = page_zoom < 1 ? 1 : page_zoom > 5 ? 5 : page_zoom;
    c.base = base;
    c.img = img;
    c.y = PAD;
    c.st[0] = (style_t){ .fg = 0, .bg = -1, .scale = 1, .link = -1, .left = PAD, .pre = (uint8_t)is_plain };
    c.x = PAD;

    char note[1400];
    if (ddg_note(html, len, base, note, sizeof(note))) parse(&c, note, note + strlen(note), 0);
    parse(&c, html, html + len, is_plain);
    if (c.line_h) flush_line(&c);
    p->height = c.y + PAD;
    free(made);
}

int page_anchor_y(const page_t *p, const char *id) {
    if (!p->arena.base || p->arena.used < sizeof(extra_t)) return -1;
    const extra_t *x = (const extra_t *)p->arena.base;
    for (int i = 0; i < x->n; i++)
        if (!strcmp(x->a[i].id, id)) return x->a[i].y;
    return -1;
}

const char *page_refresh_url(const page_t *p) {
    if (!p->arena.base || p->arena.used < sizeof(extra_t)) return NULL;
    return ((const extra_t *)p->arena.base)->refresh;
}
