// browser/main/main.c - UI, input, navigation
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "board.h"
#include "image.h"
#include "lcd.h"
#include "net.h"
#include "page.h"
#include "ps2.h"
#include "url.h"
#include "esp_http_server.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"

// Optional read-only /wifi.txt on SD (line 1 SSID, line 2 password).
// -1 = not compiled in. Set to the SCK GPIO only after checking your wiring.
#ifndef BROWSER_SD_SCK
#define BROWSER_SD_SCK (-1)
#endif
#if BROWSER_SD_SCK >= 0
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#define SD_CS   10
#define SD_MOSI 11
#define SD_MISO 9
_Static_assert(BROWSER_SD_SCK != 5 && BROWSER_SD_SCK != 6, "SD SCK collides with PS/2");
#endif

#define BAR_H 16
#define VIEW_H (LCD_H - BAR_H)
#define ARENA_SIZE (3 * 1024 * 1024)
#define HIST_MAX 24
#define BODY_MAX 4096
#define GREY RGB565(215, 218, 224)

static const char HOME[] =
    "<title>Start</title><h2>ESP32 Browser</h2>"
    "<form action='https://lite.duckduckgo.com/lite/'><input name='q'> <input type='submit' value='Search'></form>"
    "<p><a href='https://example.com/'>example.com</a> | <a href='https://text.npr.org/'>text.npr.org</a></p>"
    "<hr><p><b>F6</b> or <b>Ctrl+L</b> address &nbsp; <b>F5</b> reload &nbsp; <b>Backspace</b> back<br>"
    "<b>Tab</b> next link &nbsp; <b>Enter</b> open &nbsp; <b>F1</b> home &nbsp; <b>F12</b> exit to menu</p>";

static page_t page;
static char (*history)[URL_MAX];
static int nhist;
static char cur[URL_MAX], bar[URL_MAX], status[64];
static int scroll, focus = -1, editing_bar, dirty = 1, proxy_on;
static int mx = LCD_W / 2, my = LCD_H / 2, have_mouse, buttons;
static size_t bar_c, field_c;               // caret positions
static const ctrl_t *field_k;               // control that field_c belongs to
static int reveal;                          // F1: show password characters

static void draw(void);
static void show(void) { lcd_present(have_mouse ? mx : -1, my); }

static void message(const char *a, const char *b) {
    lcd_clip(0, LCD_H);
    lcd_fill(0, 90, LCD_W, 60, RGB565(20, 30, 50));
    lcd_text(8, 104, a, 51, 0xFFFF, 1, ST_BOLD);
    lcd_text(8, 124, b, 51, GREY, 1, 0);
    show();
}

// ---------- loading ----------
static const uint16_t *load_image(const char *url, int max_w, arena_t *a, int *w, int *h) {
    net_resp_t *r = heap_caps_malloc(sizeof(*r), MALLOC_CAP_SPIRAM);
    const uint16_t *px = NULL;
    if (r && net_fetch(url, NULL, r)) {
        if (r->status == 200) px = image_decode((const uint8_t *)r->body, r->len, max_w, a, w, h);
        free(r->body);
    }
    free(r);
    return px;
}

static void reset_view(void) { scroll = 0; focus = -1; editing_bar = 0; dirty = 1; field_k = NULL; reveal = 0; }

static void sync_caret(const ctrl_t *k) {
    size_t n = strlen(k->value);
    if (field_k != k) { field_k = k; field_c = n; }
    else if (field_c > n) field_c = n;
}

// One-line text box with a 1 px caret; scrolls horizontally to keep the caret visible
static void draw_field(int x, int y, int w, const char *s, size_t caret, int focused, int mask) {
    char vis[64];
    int room = (w - 6) / 6, n = (int)strlen(s), i = 0;
    if (room > 62) room = 62;
    if (room < 1) return;
    int from = focused && (int)caret > room - 1 ? (int)caret - room + 1 : 0;
    for (; i < room && from + i < n; i++) {
        unsigned char c = (unsigned char)s[from + i];
        vis[i] = mask ? '*' : (c < 32 || c > 126) ? '?' : (char)c;
    }
    vis[i] = 0;
    if (i) lcd_text(x + 3, y + 1, vis, i, 0, 1, 0);
    if (focused) lcd_fill(x + 3 + ((int)caret - from) * 6, y + 2, 1, 10, 0);
}

static void show_home(void) {
    cur[0] = 0;
    status[0] = 0;
    page_build(&page, HOME, strlen(HOME), "https://example.com/", 0, NULL);
    reset_view();
}

static void load(const char *url, const char *post, int remember) {
    char *target = heap_caps_malloc(URL_MAX, MALLOC_CAP_SPIRAM);
    net_resp_t *r = heap_caps_malloc(sizeof(*r), MALLOC_CAP_SPIRAM);
    if (!target || !r) goto done;
    snprintf(target, URL_MAX, "%s", url);
    message("Loading...", target);

    char *fetch = heap_caps_malloc(URL_MAX * 2, MALLOC_CAP_SPIRAM);
    if (!fetch) goto done;
    int proxied = proxy_on && !post;
    snprintf(fetch, URL_MAX * 2, "%s%s", proxied ? CONFIG_BROWSER_PROXY_PREFIX : "", target);
    int ok = net_fetch(fetch, post, r);
    free(fetch);
    if (!ok) {
        snprintf(status, sizeof(status), "Error: %s", r->error);
        message("Load failed", r->error);
        vTaskDelay(pdMS_TO_TICKS(2500));
        dirty = 1;
        goto done;
    }
    if (remember && cur[0]) {
        if (nhist == HIST_MAX) { memmove(history[0], history[1], (HIST_MAX - 1) * URL_MAX); nhist--; }
        snprintf(history[nhist++], URL_MAX, "%s", cur);
    }
    snprintf(cur, sizeof(cur), "%s", proxied ? target : r->url);
    status[0] = 0;
    if (r->status >= 400) snprintf(status, sizeof(status), "HTTP %d", r->status);

    if (!strncasecmp(r->type, "image/", 6)) {
        static const char wrap[] = "<img alt='unsupported image' src=''>";
        char *img = heap_caps_malloc(URL_MAX + 64, MALLOC_CAP_SPIRAM);
        if (img) {
            snprintf(img, URL_MAX + 64, "<img alt='unsupported image' src=\"%s\">", cur);
            page_build(&page, img, strlen(img), cur, 0, load_image);
            free(img);
        } else {
            page_build(&page, wrap, strlen(wrap), cur, 0, NULL);
        }
    } else {
        int plain = r->type[0] && !strstr(r->type, "html");
        page_build(&page, r->body, r->len, proxied ? cur : r->url, plain, load_image);
    }
    free(r->body);
    reset_view();
done:
    free(target);
    free(r);
}

static void back(void) {
    if (!nhist) { show_home(); return; }
    char *u = heap_caps_malloc(URL_MAX, MALLOC_CAP_SPIRAM);
    if (!u) return;
    snprintf(u, URL_MAX, "%s", history[--nhist]);
    load(u, NULL, 0);
    free(u);
}

static void go_typed(void) {
    static char url[URL_MAX];
    editing_bar = 0;
    dirty = 1;
    if (!bar[0]) return;
    if (strstr(bar, "://")) snprintf(url, sizeof(url), "%s", bar);
    else if (strchr(bar, '.') && !strchr(bar, ' ')) snprintf(url, sizeof(url), "https://%.700s", bar);
    else {
        static char q[600];
        url_encode(bar, q, sizeof(q));
        snprintf(url, sizeof(url), "https://lite.duckduckgo.com/lite/?q=%s", q);
    }
    load(url, NULL, 1);
}

// ---------- forms ----------
static void append_pair(char *body, const char *name, const char *value) {
    static char n[256], v[VALUE_MAX * 3 + 1];
    url_encode(name, n, sizeof(n));
    url_encode(value, v, sizeof(v));
    size_t len = strlen(body);
    if (len + strlen(n) + strlen(v) + 3 < BODY_MAX) sprintf(body + len, "%s%s=%s", len ? "&" : "", n, v);
}

static void submit(int form, int button) {
    if (form < 0) return;
    char *body = heap_caps_calloc(1, BODY_MAX, MALLOC_CAP_SPIRAM);
    char *url = heap_caps_malloc(URL_MAX + BODY_MAX, MALLOC_CAP_SPIRAM);
    if (body && url) {
        for (int i = 0; i < page.nctrls; i++) {
            ctrl_t *k = &page.ctrls[i];
            if (k->form != form || !k->name[0]) continue;
            if ((k->type == C_CHECKBOX || k->type == C_RADIO) && !k->checked) continue;
            if (k->type == C_SUBMIT && i != button) continue;
            const char *v = k->type == C_SELECT ? (k->nopt ? k->opt_val[k->sel] : "") : k->value;
            append_pair(body, k->name, v);
        }
        const form_t *f = &page.forms[form];
        if (f->post) {
            snprintf(url, URL_MAX, "%s", f->action);
            load(url, body, 1);
        } else {
            snprintf(url, URL_MAX + BODY_MAX, "%.*s?%s", (int)strcspn(f->action, "?"), f->action, body);
            if (strlen(url) < URL_MAX) load(url, NULL, 1);
        }
    }
    free(body);
    free(url);
}

static void activate(int i) {
    if (i < 0 || i >= page.nitems) return;
    item_t *it = &page.items[i];
    focus = i;
    dirty = 1;
    if (it->link >= 0) {
        static char url[URL_MAX];
        snprintf(url, sizeof(url), "%s", page.links[it->link]);
        load(url, NULL, 1);
        return;
    }
    if (it->ctrl < 0) return;
    ctrl_t *k = &page.ctrls[it->ctrl];
    if (k->type == C_CHECKBOX) k->checked = !k->checked;
    else if (k->type == C_RADIO) {
        for (int j = 0; j < page.nctrls; j++)
            if (page.ctrls[j].type == C_RADIO && page.ctrls[j].form == k->form && !strcmp(page.ctrls[j].name, k->name))
                page.ctrls[j].checked = 0;
        k->checked = 1;
    } else if (k->type == C_SELECT && k->nopt) k->sel = (k->sel + 1) % k->nopt;
    else if (k->type == C_SUBMIT) submit(k->form, it->ctrl);
}

static int focusable(int i) {
    const item_t *it = &page.items[i];
    if (it->ctrl >= 0) return 1;
    return it->link >= 0 && (i == 0 || page.items[i - 1].link != it->link);
}

static void next_focus(int dir) {
    int i = focus;
    for (int n = 0; n < page.nitems; n++) {
        i += dir;
        if (i >= page.nitems) i = 0;
        if (i < 0) i = page.nitems - 1;
        if (!focusable(i)) continue;
        focus = i;
        const item_t *it = &page.items[i];
        if (it->y < scroll || it->y + it->h > scroll + VIEW_H) scroll = it->y - VIEW_H / 3;
        dirty = 1;
        return;
    }
}

static void scroll_by(int d) { scroll += d; dirty = 1; }

// ---------- drawing ----------
static void draw_ctrl(const item_t *it, int y, int focused) {
    ctrl_t *k = &page.ctrls[it->ctrl];
    uint16_t edge = focused ? RGB565(230, 120, 0) : RGB565(110, 110, 120);
    lcd_fill(it->x, y, it->w, it->h, k->type == C_SUBMIT ? GREY : 0xFFFF);
    lcd_frame(it->x, y, it->w, it->h, edge);
    int room = (it->w - 6) / 6;
    if (k->type == C_CHECKBOX || k->type == C_RADIO) {
        if (k->checked) lcd_fill(it->x + 3, y + 3, it->w - 6, it->h - 6, 0);
    } else if (k->type == C_SUBMIT) {
        lcd_text(it->x + 5, y + 1, k->label, room, 0, 1, 0);
    } else if (k->type == C_SELECT) {
        if (k->nopt) lcd_text(it->x + 3, y + 1, k->opt_text[k->sel], room - 1, 0, 1, 0);
        lcd_text(it->x + it->w - 8, y + 1, "v", 1, 0, 1, 0);
    } else {
        if (focused) sync_caret(k);
        draw_field(it->x, y, it->w, k->value, field_c, focused, k->type == C_PASSWORD && !reveal);
    }
}

static void draw(void) {
    int max = page.height - VIEW_H;
    if (scroll > max) scroll = max;
    if (scroll < 0) scroll = 0;
    lcd_clip(BAR_H, LCD_H);
    lcd_fill(0, BAR_H, LCD_W, VIEW_H, page.bg);
    for (int i = 0; i < page.nitems; i++) {
        const item_t *it = &page.items[i];
        int y = it->y - scroll + BAR_H;
        if (y + it->h <= BAR_H || y >= LCD_H) continue;
        int focused = focus >= 0 && (i == focus || (it->link >= 0 && it->link == page.items[focus].link));
        if (it->kind == IT_RECT) lcd_fill(it->x, y, it->w, it->h, it->fg);
        else if (it->kind == IT_IMG) {
            lcd_blit(it->x, y, it->w, it->h, it->pix);
            if (focused) lcd_frame(it->x, y, it->w, it->h, RGB565(230, 120, 0));
        } else if (it->kind == IT_CTRL) draw_ctrl(it, y, focused);
        else {
            if (focused) lcd_fill(it->x, y, it->w, it->h, RGB565(255, 230, 150));
            else if (it->bg >= 0) lcd_fill(it->x, y, it->w, it->h, (uint16_t)it->bg);
            lcd_text(it->x, y, it->text, it->len, it->fg, it->scale, it->style);
        }
    }
    if (max > 0) lcd_fill(LCD_W - 2, BAR_H + scroll * (VIEW_H - 20) / max, 2, 20, RGB565(90, 90, 100));

    lcd_clip(0, BAR_H);
    lcd_fill(0, 0, LCD_W, BAR_H, editing_bar ? 0xFFFF : RGB565(30, 40, 60));
    uint16_t fg = editing_bar ? 0 : 0xFFFF;
    lcd_text(3, 2, "<", 1, fg, 1, ST_BOLD);
    const char *s = editing_bar ? bar : status[0] ? status : cur[0] ? cur : "Start page";
    int room = 48;
    int from = editing_bar && (int)bar_c > room - 1 ? (int)bar_c - room + 1 : 0;
    lcd_text(16, 2, s + from, room, fg, 1, 0);
    if (editing_bar) lcd_fill(16 + ((int)bar_c - from) * 6, 3, 1, 10, 0);
    if (proxy_on) lcd_text(310, 2, "P", 1, RGB565(255, 180, 0), 1, ST_BOLD);
    lcd_clip(0, LCD_H);
}

// ---------- input ----------
// Caret editing shared by the URL bar, page fields and the login screen. Returns 1 if consumed.
static int line_edit(char *s, size_t cap, size_t *c, const ps2_event_t *e) {
    size_t n = strlen(s);
    if (*c > n) *c = n;
    if (e->mods & (PS2_MOD_CTRL | PS2_MOD_ALT)) return 0;
    switch (e->hid) {
        case 0x50: if (*c) (*c)--; return 1;                                   // Left
        case 0x4F: if (*c < n) (*c)++; return 1;                               // Right
        case 0x52: case 0x4A: *c = 0; return 1;                                // Up, Home
        case 0x51: case 0x4D: *c = n; return 1;                                // Down, End
        case 0x2A:                                                             // Backspace
            if (*c) { memmove(s + *c - 1, s + *c, n - *c + 1); (*c)--; }
            return 1;
        case 0x4C: if (*c < n) memmove(s + *c, s + *c + 1, n - *c); return 1;  // Delete
        default: break;
    }
    if (!e->ch) return 0;
    if (n + 1 < cap) { memmove(s + *c + 1, s + *c, n - *c + 1); s[(*c)++] = e->ch; }
    return 1;
}

static void focus_bar(void) { editing_bar = 1; bar[0] = 0; bar_c = 0; }

static void reload(void) {
    if (!cur[0]) { show_home(); return; }
    static char u[URL_MAX];
    snprintf(u, sizeof(u), "%s", cur);
    load(u, NULL, 0);
}

static void on_key(const ps2_event_t *e) {
    dirty = 1;
    status[0] = 0;
    if (e->hid == 0x45) esp_restart();                                    // F12
    if (e->hid == 0x3E) { editing_bar = 0; reload(); return; }            // F5
    if (e->hid == 0x3F || ((e->mods & PS2_MOD_CTRL) && e->hid == 0x0F)) { focus_bar(); return; }
    if ((e->mods & PS2_MOD_ALT) && e->hid == 0x50) { editing_bar = 0; back(); return; }
    if (editing_bar) {
        if (e->hid == 0x28 || e->hid == 0x58) go_typed();
        else if (e->hid == 0x29) editing_bar = 0;
        else if (e->hid == 0x2B) { editing_bar = 0; next_focus((e->mods & PS2_MOD_SHIFT) ? -1 : 1); }
        else line_edit(bar, sizeof(bar), &bar_c, e);
        return;
    }
    if (e->hid == 0x2B) { next_focus((e->mods & PS2_MOD_SHIFT) ? -1 : 1); return; }

    ctrl_t *k = focus >= 0 && page.items[focus].ctrl >= 0 ? &page.ctrls[page.items[focus].ctrl] : NULL;
    if (k && (k->type == C_TEXT || k->type == C_PASSWORD || k->type == C_TEXTAREA)) {
        if (e->hid == 0x28 || e->hid == 0x58) { submit(k->form, -1); return; }
        if (e->hid == 0x29) { focus = -1; return; }
        if (e->hid == 0x3A && k->type == C_PASSWORD) { reveal = !reveal; return; }
        sync_caret(k);
        if (line_edit(k->value, VALUE_MAX, &field_c, e)) return;
    }
    if (e->hid == 0x3A) { nhist = 0; show_home(); return; }               // F1
    if (e->hid == 0x3B && CONFIG_BROWSER_PROXY_PREFIX[0]) { proxy_on = !proxy_on; return; }
    switch (e->hid) {
        case 0x28: case 0x58: activate(focus); break;
        case 0x2A: back(); break;
        case 0x29: focus = -1; break;
        case 0x52: scroll_by(-24); break;
        case 0x51: scroll_by(24); break;
        case 0x4B: scroll_by(-(VIEW_H - 24)); break;
        case 0x4E: case 0x2C: scroll_by(VIEW_H - 24); break;
        case 0x4A: scroll_by(-scroll); break;
        case 0x4D: scroll_by(page.height); break;
        default: break;
    }
}

static void click(void) {
    dirty = 1;
    status[0] = 0;
    if (my < BAR_H) {
        if (mx < 14) back();
        else focus_bar();
        return;
    }
    editing_bar = 0;
    int y = my - BAR_H + scroll;
    for (int i = page.nitems - 1; i >= 0; i--) {
        const item_t *it = &page.items[i];
        if ((it->link >= 0 || it->ctrl >= 0) && mx >= it->x && mx < it->x + it->w && y >= it->y && y < it->y + it->h) {
            activate(i);
            return;
        }
    }
    focus = -1;
}

// Moves the pointer; returns the buttons that have just gone down
static int mouse_event(const ps2_event_t *e) {
    have_mouse = 1;
    mx += e->dx;
    my += e->dy;
    mx = mx < 0 ? 0 : mx >= LCD_W ? LCD_W - 1 : mx;
    my = my < 0 ? 0 : my >= LCD_H ? LCD_H - 1 : my;
    int pressed = e->buttons & ~buttons;
    buttons = e->buttons;
    return pressed;
}

// ---------- PS/2 hot-plug ----------
static int ps2_has(int kind) { return ps2_ports[0].kind == kind || ps2_ports[1].kind == kind; }

// One port per second, only while both are quiet. Returns 1 if something was (un)plugged.
static int ps2_hotplug(void) {
    static int64_t last;
    static int port, misses[2];
    int64_t now = esp_timer_get_time();
    if (now - last < 1000000 || now - ps2_ports[0].last_us < 1000000 || now - ps2_ports[1].last_us < 1000000) return 0;
    last = now;
    port ^= 1;
    ps2_port_t *p = &ps2_ports[port];
    int before = p->kind;
    if (p->kind == PS2_NONE) {
        ps2_init_port(port, port ? PIN_PS2B_DATA : PIN_PS2A_DATA, port ? PIN_PS2B_CLK : PIN_PS2A_CLK);
    } else if (ps2_send(p, 0xF4)) {             // "enable" is ACKed by keyboards and mice
        misses[port] = 0;
        p->pkt_n = 0;
    } else if (++misses[port] >= 2) {
        misses[port] = 0;
        ps2_release(p);
    }
    if (p->kind == before) return 0;
    have_mouse = ps2_has(PS2_MOUSE);
    buttons = 0;
    return 1;
}

// ---------- optional /wifi.txt (never written, never formatted) ----------
#if BROWSER_SD_SCK >= 0
static int read_trimmed(FILE *f, char *out, size_t cap) {
    char line[128];
    out[0] = 0;
    if (!fgets(line, sizeof(line), f)) return 0;
    char *a = line;
    if (!strncmp(a, "\xEF\xBB\xBF", 3)) a += 3;                   // Notepad BOM
    while (*a == ' ' || *a == '\t') a++;
    size_t n = strlen(a);
    while (n && strchr(" \t\r\n", a[n - 1])) n--;
    if (n >= cap) return 0;
    memcpy(out, a, n);
    out[n] = 0;
    return 1;
}
#endif

static int read_wifi_txt(char *ssid, char *pass) {
    int ok = 0;
#if BROWSER_SD_SCK >= 0
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;
    spi_bus_config_t bus = { .mosi_io_num = SD_MOSI, .miso_io_num = SD_MISO, .sclk_io_num = BROWSER_SD_SCK,
                             .quadwp_io_num = -1, .quadhd_io_num = -1 };
    if (spi_bus_initialize(SPI3_HOST, &bus, SDSPI_DEFAULT_DMA) != ESP_OK) return 0;
    sdspi_device_config_t dev = SDSPI_DEVICE_CONFIG_DEFAULT();
    dev.gpio_cs = SD_CS;
    dev.host_id = SPI3_HOST;
    esp_vfs_fat_mount_config_t mc = { .format_if_mount_failed = false, .max_files = 1 };
    sdmmc_card_t *card = NULL;
    if (esp_vfs_fat_sdspi_mount("/sd", &host, &dev, &mc, &card) == ESP_OK) {
        FILE *f = fopen("/sd/wifi.txt", "r");
        if (f) {
            ok = read_trimmed(f, ssid, 33) && ssid[0];
            if (!read_trimmed(f, pass, 64)) pass[0] = 0;
            fclose(f);
        }
        esp_vfs_fat_sdcard_unmount("/sd", card);
    }
    spi_bus_free(SPI3_HOST);
#else
    (void)ssid; (void)pass;
#endif
    return ok;
}

// ---------- Tablet Setup: temporary open AP + captive portal ----------
#define AP_NAME "ESP32-Browser-Setup"
#define AP_IP   "192.168.4.1"

static char (*portal_nets)[33];
static int portal_count;
static char portal_ssid[33], portal_pass[64];
static volatile int portal_done;

// Nothing usable to connect to: empty, or only '?' / control characters
static int unnamed_ssid(const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c > ' ' && c != 0x7F && c != '?') return 0;
    }
    return 1;
}

// Name for the 6x8 LCD font, which only has ASCII
static const char *ssid_label(const char *s) {
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c > ' ' && c < 0x7F && c != '?') return s;
    }
    return "[Hidden Network]";
}

static void send_escaped(httpd_req_t *req, const char *s) {
    for (; *s; s++) {
        const char *esc = *s == '&' ? "&amp;" : *s == '<' ? "&lt;" : *s == '>' ? "&gt;" :
                          *s == '"' ? "&quot;" : *s == '\'' ? "&#39;" : NULL;
        if (esc) httpd_resp_sendstr_chunk(req, esc);
        else httpd_resp_send_chunk(req, s, 1);
    }
}

static esp_err_t portal_get(httpd_req_t *req) {
    char host[32] = "";
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    if (strncmp(host, AP_IP, strlen(AP_IP))) {          // captive-portal probes land here
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://" AP_IP "/");
        return httpd_resp_sendstr(req, "Open http://" AP_IP "/");
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req,
        "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>ESP32 Wi-Fi</title><style>:root{color-scheme:light dark}body{font:18px sans-serif;max-width:26em;"
        "margin:auto;padding:1em}input:not([type=checkbox]),select,button{box-sizing:border-box;width:100%;"
        "font:inherit;padding:.5em;margin:.3em 0 1em}</style><h2>Wi-Fi setup</h2>"
        "<form method=post action=/save accept-charset=utf-8>"
        "Networks found<select onchange=\"document.getElementById('s').value=this.value\">"
        "<option value=''>Hidden / other (type below)</option>");
    for (int i = 0; i < portal_count; i++) {
        if (unnamed_ssid(portal_nets[i])) continue;
        httpd_resp_sendstr_chunk(req, "<option value=\"");
        send_escaped(req, portal_nets[i]);
        httpd_resp_sendstr_chunk(req, "\">");
        send_escaped(req, portal_nets[i]);
        httpd_resp_sendstr_chunk(req, "</option>");
    }
    httpd_resp_sendstr_chunk(req,
        "</select>Network name<input id=s name=s maxlength=32 required autocapitalize=off autocorrect=off>"
        "Password (empty if open)<input id=p name=p type=password maxlength=63 autocapitalize=off autocorrect=off>"
        "<label><input type=checkbox onclick=\"document.getElementById('p').type=this.checked?'text':'password'\">"
        " Show password</label><button>Connect</button></form>");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static int hexval(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// Decodes one x-www-form-urlencoded value. 0 = missing, malformed or too long.
static int form_value(const char *body, char key, char *out, size_t cap) {
    const char *p = body;
    while (p && !(p[0] == key && p[1] == '=')) { p = strchr(p, '&'); if (p) p++; }
    if (!p) return 0;
    size_t n = 0;
    for (p += 2; *p && *p != '&'; p++) {
        char c = *p == '+' ? ' ' : *p;
        if (*p == '%') {
            int hi = hexval(p[1]), lo = hi < 0 ? -1 : hexval(p[2]);
            if (lo < 0 || !(hi | lo)) return 0;
            c = (char)(hi << 4 | lo);
            p += 2;
        }
        if (n + 1 >= cap) return 0;
        out[n++] = c;
    }
    out[n] = 0;
    return 1;
}

static esp_err_t portal_post(httpd_req_t *req) {
    char body[512];
    size_t got = 0, len = req->content_len;
    if (!len || len >= sizeof(body)) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad form");
    for (int tries = 0; got < len;) {
        int r = httpd_req_recv(req, body + got, len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++tries < 3) continue;
        if (r <= 0) return ESP_FAIL;
        got += r;
    }
    body[got] = 0;
    char s[33], p[64];
    int ok = !portal_done && form_value(body, 's', s, sizeof(s)) && s[0] &&
             form_value(body, 'p', p, sizeof(p)) && (!p[0] || strlen(p) >= 8);
    memset(body, 0, sizeof(body));
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    if (!ok) return httpd_resp_sendstr(req, "Name: 1-32 bytes. Password: empty or 8-63. <a href=/>Back</a>");
    strcpy(portal_ssid, s);
    strcpy(portal_pass, p);
    memset(p, 0, sizeof(p));
    portal_done = 1;
    return httpd_resp_sendstr(req, "Received. The ESP32 is connecting; you can leave this network.");
}

// Every name resolves to the portal
static void dns_poll(int sock) {
    uint8_t b[300];
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    int n = recvfrom(sock, b, 256, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
    if (n < 17 || (b[2] & 0x80) || b[4] || b[5] != 1) return;
    int i = 12;
    while (i < n && b[i]) i += b[i] + 1;
    i += 5;                                             // root label, type, class
    if (i > n) return;
    int is_a = b[i - 4] == 0 && b[i - 3] == 1;
    b[2] = 0x81; b[3] = 0x80;
    b[6] = 0; b[7] = is_a;
    memset(b + 8, 0, 4);
    if (is_a) {
        static const uint8_t ans[16] = { 0xC0, 12, 0, 1, 0, 1, 0, 0, 0, 0, 0, 4, 192, 168, 4, 1 };
        memcpy(b + i, ans, sizeof(ans));
        i += sizeof(ans);
    }
    sendto(sock, b, i, 0, (struct sockaddr *)&from, fl);
}

// Returns 1 with ssid/pass filled, 0 on Esc, timeout or error. Leaves Wi-Fi in STA mode.
static int tablet_setup(char (*nets)[33], int count, char *ssid, char *pass) {
    static esp_netif_t *ap;
    httpd_handle_t srv = NULL;
    int sock = -1, result = 0;
    portal_nets = nets;
    portal_count = count;
    portal_done = 0;
    message("Starting setup network...", AP_NAME);

    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    memcpy(wc.ap.ssid, AP_NAME, strlen(AP_NAME));
    wc.ap.ssid_len = strlen(AP_NAME);
    wc.ap.channel = 1;
    wc.ap.max_connection = 2;
    wc.ap.authmode = WIFI_AUTH_OPEN;

    esp_wifi_disconnect();
    if (!ap) ap = esp_netif_create_default_wifi_ap();
    if (!ap || esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK || esp_wifi_set_mode(WIFI_MODE_AP) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_AP, &wc) != ESP_OK || esp_wifi_start() != ESP_OK) goto out;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 8192;
    if (httpd_start(&srv, &cfg) != ESP_OK) goto out;
    const httpd_uri_t get = { .uri = "/*", .method = HTTP_GET, .handler = portal_get };
    const httpd_uri_t post = { .uri = "/save", .method = HTTP_POST, .handler = portal_post };
    httpd_register_uri_handler(srv, &get);
    httpd_register_uri_handler(srv, &post);

    sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(53);
    if (sock < 0 || bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) goto out;

    lcd_fill(0, 0, LCD_W, LCD_H, RGB565(20, 30, 50));
    lcd_text(8, 20, "Tablet Setup", 51, 0xFFFF, 2, ST_BOLD);
    lcd_text(8, 66, "1. Join Wi-Fi: " AP_NAME, 51, 0xFFFF, 1, 0);
    lcd_text(8, 86, "2. Open http://" AP_IP, 51, 0xFFFF, 1, 0);
    lcd_text(8, 120, "This setup network is open: the password", 51, GREY, 1, 0);
    lcd_text(8, 134, "you send is not encrypted.", 51, GREY, 1, 0);
    lcd_text(8, 200, "Esc cancels (auto-off after 5 minutes)", 51, GREY, 1, 0);
    show();

    int64_t end = esp_timer_get_time() + 300 * 1000000LL;
    while (!portal_done && esp_timer_get_time() < end) {
        ps2_event_t e;
        int cancel = 0;
        while (ps2_poll(&e)) {
            if (e.type == PS2_EV_MOUSE) { mouse_event(&e); show(); continue; }
            if (e.hid == 0x45) esp_restart();
            if (e.hid == 0x29) cancel = 1;
        }
        if (cancel) break;
        if (ps2_hotplug()) show();
        dns_poll(sock);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (portal_done) {
        vTaskDelay(pdMS_TO_TICKS(1500));                // let the reply reach the tablet
        strcpy(ssid, portal_ssid);
        strcpy(pass, portal_pass);
        result = 1;
    }
out:
    if (sock >= 0) close(sock);
    if (srv) httpd_stop(srv);
    memset(portal_pass, 0, sizeof(portal_pass));
    esp_wifi_set_mode(WIFI_MODE_STA);                   // AP off
    return result;
}

// ---------- Wi-Fi login (RAM only) ----------
enum { F_LIST, F_SSID, F_PASS, F_CONNECT, F_TABLET, F_COUNT };
#define ROWS 8

static void button_box(int x, int w, const char *label, int focused) {
    lcd_fill(x, 176, w, 16, focused ? RGB565(230, 120, 0) : GREY);
    lcd_text(x + 6, 178, label, (w - 8) / 6, 0, 1, ST_BOLD);
}

static void wifi_login(void) {
    static char nets[12][33], ssid[33], pass[64];       // kept across failed attempts
    static size_t ssid_c, pass_c;
    const char *note = "";
    int n = 0, sel = 0, top = 0, f = F_SSID, rescan = 1, auto_try = 0;

    if (read_wifi_txt(ssid, pass)) auto_try = 1;
    ssid_c = strlen(ssid);
    pass_c = strlen(pass);

    for (;;) {
        int connect = 0, tablet = 0, pick = 0;
        if (auto_try) { auto_try = 0; connect = 1; }
        else {
            if (rescan) {
                message("Scanning Wi-Fi...", "");
                n = net_scan(nets, 12);
                if (n < 0) n = 0;
                rescan = sel = top = 0;
                f = n ? F_LIST : F_SSID;
            }
            if (sel < top) top = sel;
            if (sel >= top + ROWS) top = sel - ROWS + 1;

            lcd_clip(0, LCD_H);
            lcd_fill(0, 0, LCD_W, LCD_H, RGB565(20, 30, 50));
            lcd_text(8, 4, "Wi-Fi login", 51, 0xFFFF, 1, ST_BOLD);
            if (!n) lcd_text(8, 24, "No networks found (F5 rescans)", 51, GREY, 1, 0);
            for (int i = top; i < n && i < top + ROWS; i++) {
                int y = 20 + (i - top) * 14;
                if (i == sel) lcd_fill(4, y, LCD_W - 8, 14, f == F_LIST ? RGB565(40, 90, 160) : RGB565(45, 55, 75));
                lcd_text(8, y + 1, ssid_label(nets[i]), 32, 0xFFFF, 1, 0);
            }
            lcd_text(8, 139, "Name:", 5, 0xFFFF, 1, 0);
            lcd_text(8, 157, "Pass:", 5, 0xFFFF, 1, 0);
            lcd_fill(46, 136, 270, 15, 0xFFFF);
            lcd_fill(46, 154, 270, 15, 0xFFFF);
            draw_field(46, 137, 270, ssid, ssid_c, f == F_SSID, 0);
            draw_field(46, 155, 270, pass, pass_c, f == F_PASS, !reveal);
            button_box(8, 130, "Connect (Enter)", f == F_CONNECT);
            button_box(150, 154, "[Tablet Setup (F2)]", f == F_TABLET);
            lcd_text(8, 198, note, 51, RGB565(255, 180, 0), 1, 0);
            lcd_text(8, 224, "Tab focus  F1 show  F5 rescan  F12 menu", 51, GREY, 1, 0);
            show();

            ps2_event_t e;
            for (;;) {
                if (ps2_poll(&e)) {
                    if (e.type == PS2_EV_KEY) break;
                    if (mouse_event(&e) & 1) break;
                    show();
                } else {
                    if (ps2_hotplug()) show();
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
            }

            if (e.type == PS2_EV_MOUSE) {
                if (my >= 20 && my < 20 + ROWS * 14 && top + (my - 20) / 14 < n) {
                    sel = top + (my - 20) / 14;
                    pick = 1;
                } else if (my >= 136 && my < 151) f = F_SSID;
                else if (my >= 154 && my < 169) f = F_PASS;
                else if (my >= 176 && my < 192 && mx >= 8 && mx < 138) connect = 1;
                else if (my >= 176 && my < 192 && mx >= 150 && mx < 304) tablet = 1;
            } else {
                if (e.hid == 0x45) esp_restart();
                else if (e.hid == 0x3B) tablet = 1;                       // F2
                else if (e.hid == 0x3E) { rescan = 1; note = ""; }        // F5
                else if (e.hid == 0x3A) reveal = !reveal;                 // F1
                else if (e.hid == 0x2B) f = (f + ((e.mods & PS2_MOD_SHIFT) ? F_COUNT - 1 : 1)) % F_COUNT;
                else if (e.hid == 0x28 || e.hid == 0x58) {
                    if (f == F_LIST && n) pick = 1;
                    else if (f == F_TABLET) tablet = 1;
                    else connect = 1;
                }
                else if (f == F_SSID) line_edit(ssid, sizeof(ssid), &ssid_c, &e);
                else if (f == F_PASS) line_edit(pass, sizeof(pass), &pass_c, &e);
                else if (f == F_LIST && e.hid == 0x52 && sel > 0) sel--;
                else if (f == F_LIST && e.hid == 0x51 && sel < n - 1) sel++;
            }
        }

        if (pick) {
            if (unnamed_ssid(nets[sel])) {
                ssid[0] = 0;
                f = F_SSID;
                note = "Hidden network: type its name";
            } else {
                snprintf(ssid, sizeof(ssid), "%s", nets[sel]);
                f = F_PASS;
                note = "";
            }
            ssid_c = strlen(ssid);
            pass_c = strlen(pass);
        }
        if (tablet) {
            if (tablet_setup(nets, n, ssid, pass)) {
                connect = 1;
                ssid_c = strlen(ssid);
                pass_c = strlen(pass);
            } else note = "Tablet Setup closed";
        }
        if (connect) {
            if (!ssid[0]) { note = "Enter a network name first"; f = F_SSID; }
            else if (pass[0] && strlen(pass) < 8) { note = "Password: 8+ characters, or empty if open"; f = F_PASS; }
            else {
                message("Connecting...", ssid_label(ssid));
                if (net_connect(ssid, pass)) break;
                note = "Connection failed. Check and try again";
                f = F_PASS;
            }
        }
    }
    memset(pass, 0, sizeof(pass));
    reveal = 0;
}

void app_main(void) {
    // Next reset goes back to the menu. Only otadata is written.
    const esp_partition_t *menu = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, "boot-menu");
    if (menu) esp_ota_set_boot_partition(menu);

    proxy_on = CONFIG_BROWSER_PROXY_PREFIX[0] != 0;
    lcd_init();
    message("ESP32 Browser", "Looking for PS/2 devices...");
    vTaskDelay(pdMS_TO_TICKS(400));                  // devices need time after power-on
    int a = ps2_init_port(0, PIN_PS2A_DATA, PIN_PS2A_CLK);
    int b = ps2_init_port(1, PIN_PS2B_DATA, PIN_PS2B_CLK);
    have_mouse = a == PS2_MOUSE || b == PS2_MOUSE;
    if (!ps2_has(PS2_KEYBOARD)) {
        message("No PS/2 keyboard found", "Plug one in (F12 later returns to menu)");
        while (!ps2_has(PS2_KEYBOARD)) { ps2_hotplug(); vTaskDelay(pdMS_TO_TICKS(100)); }
    }

    page.arena.base = heap_caps_malloc(ARENA_SIZE, MALLOC_CAP_SPIRAM);
    page.arena.size = ARENA_SIZE;
    history = heap_caps_malloc(HIST_MAX * URL_MAX, MALLOC_CAP_SPIRAM);
    if (!page.arena.base || !history) { message("PSRAM allocation failed", ""); for (;;) vTaskDelay(1000); }

    net_init();
    wifi_login();
    show_home();

    buttons = 0;
    for (;;) {
        ps2_event_t e;
        int moved = 0;
        while (ps2_poll(&e)) {
            if (e.type == PS2_EV_KEY) { on_key(&e); continue; }
            int pressed = mouse_event(&e);
            if (e.wheel) scroll_by(e.wheel * 36);
            if (pressed & 1) click();
            if (pressed & 2) back();
            moved = 1;
        }
        if (ps2_hotplug()) moved = 1;
        if (dirty) { dirty = 0; draw(); show(); }
        else if (moved) show();
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}
