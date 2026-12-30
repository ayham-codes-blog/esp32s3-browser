// browser/main/main.c
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "driver/gpio.h"
#include "esp_event.h"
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

// Optional read-only /wifi.txt on SD (line 1 SSID, line 2 password). Off by default: an unverified
// SCK pin can stall start-up. It needs BOTH BROWSER_SD_VERIFIED=1 and BROWSER_SD_SCK=<gpio>.
#ifndef BROWSER_SD_VERIFIED
#define BROWSER_SD_VERIFIED 0
#endif
#ifndef BROWSER_SD_SCK
#define BROWSER_SD_SCK (-1)
#endif
#define BROWSER_SD (BROWSER_SD_VERIFIED && BROWSER_SD_SCK >= 0)
#if BROWSER_SD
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
#define LOOP_TICKS (pdMS_TO_TICKS(8) ? pdMS_TO_TICKS(8) : 1)   // one tick (10 ms) at the default 100 Hz
#define WIFI_TX_POWER 40                                        // quarter-dBm units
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
static int armed_buttons;                   // pressed on this screen, waiting for release
static int press_x, press_y;                // where the left button went down
static size_t bar_c, field_c;               // caret positions
static const ctrl_t *field_k;               // control that field_c belongs to
static int reveal;                          // F1: show password characters

static void draw(void);
static void show(void) { lcd_present(have_mouse ? mx : -1, my); }          // whole frame
static void move_pointer(void) { lcd_cursor(have_mouse ? mx : -1, my); }    // pointer boxes only

// ---------- heartbeat ----------
static unsigned tick;

static void draw_tick(int x, int y) {
    char s[8];
    snprintf(s, sizeof(s), "t%03u", tick % 1000u);
    lcd_fill(x, y, 24, 12, RGB565(20, 30, 50));
    lcd_text(x, y, s, 4, RGB565(0, 255, 120), 1, 0);
}

// Call from every UI loop. Every 500 ms: count and repaint. Also logged to serial.
static void heartbeat(int x, int y) {
    static int64_t next;
    int64_t now = esp_timer_get_time();
    if (now < next) return;
    next = now + 500000;
    tick++;
    printf("tick %u\n", tick);
    lcd_clip(0, LCD_H);
    draw_tick(x, y);
    lcd_flush_rect(x, y, 24, 12);
}

// ---------- leaving the app ----------
#define BOOT_BTN GPIO_NUM_0
#define IDLE_EXIT_S 15

// Crash breadcrumb in RTC RAM (no flash, no NVS). Survives a panic reset; cleared on a clean exit.
#define CRUMB 0xB7C0DE00u
static RTC_NOINIT_ATTR uint32_t crumb;

// otadata is the only thing written; no NVS
static void exit_to_menu(void) {
    crumb = 0;
    const esp_partition_t *menu = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, "boot-menu");
    if (menu) esp_ota_set_boot_partition(menu);
    esp_restart();
}

static void boot_button_init(void) {
    gpio_config_t io = { .pin_bit_mask = 1ULL << BOOT_BTN, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&io);
}

// Short press exits. Acts on release, so GPIO0 is never low during the restart (download mode).
static void boot_button_poll(void) {
    static int armed;
    static int64_t down;
    int64_t now = esp_timer_get_time();
    if (!gpio_get_level(BOOT_BTN)) {
        if (armed && !down) down = now;
        return;
    }
    if (down && now - down > 30000 && now - down < 1500000) exit_to_menu();
    down = 0;
    armed = 1;
}

static void message(const char *a, const char *b) {
    lcd_clip(0, LCD_H);
    lcd_fill(0, 90, LCD_W, 60, RGB565(20, 30, 50));
    lcd_text(8, 104, a, 51, 0xFFFF, 1, ST_BOLD);
    lcd_text(8, 124, b, 51, GREY, 1, 0);
    show();
}

// Shows a failed call on screen for 3 s instead of aborting. Returns 1 on ESP_OK.
static int ok_or_show(const char *what, esp_err_t err) {
    if (err == ESP_OK) return 1;
    char a[52], b[52];
    snprintf(a, sizeof(a), "%s failed", what);
    snprintf(b, sizeof(b), "%s (0x%X)", esp_err_to_name(err), (unsigned)err);
    printf("%s: %s\n", a, b);
    message(a, b);
    vTaskDelay(pdMS_TO_TICKS(3000));
    return 0;
}

static const char *const STEPS[] = { "LCD", "PS2", "WiFi", "UI" };

static void step(int n) {
    char s[24];
    crumb = CRUMB | n;
    snprintf(s, sizeof(s), "[%d/4] %s", n, STEPS[n - 1]);
    printf("%s\n", s);
    lcd_clip(0, LCD_H);
    lcd_text(8, 8 + n * 16, s, 23, 0xFFFF, 1, ST_BOLD);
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
    int room = 40;
    int from = editing_bar && (int)bar_c > room - 1 ? (int)bar_c - room + 1 : 0;
    lcd_text(16, 2, s + from, room, fg, 1, 0);
    if (editing_bar) lcd_fill(16 + ((int)bar_c - from) * 6, 3, 1, 10, 0);
    if (proxy_on) lcd_text(286, 2, "P", 1, RGB565(255, 180, 0), 1, ST_BOLD);
    lcd_fill(LCD_W - 22, 0, 22, BAR_H, RGB565(150, 40, 40));        // exit to menu
    lcd_text(LCD_W - 14, 2, "X", 1, 0xFFFF, 1, ST_BOLD);
    draw_tick(258, 2);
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
    if (e->hid == 0x45) exit_to_menu();                                   // F12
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

// True if the left button went down inside the box and the pointer is still inside it on release
static int hit(int x, int y, int w, int h) {
    return mx >= x && mx < x + w && my >= y && my < y + h &&
           press_x >= x && press_x < x + w && press_y >= y && press_y < y + h;
}

static void click(void) {
    dirty = 1;
    status[0] = 0;
    if (my < BAR_H || press_y < BAR_H) {
        if (hit(LCD_W - 22, 0, 22, BAR_H)) exit_to_menu();
        else if (hit(0, 0, 14, BAR_H)) back();
        else if (hit(14, 0, LCD_W - 36, BAR_H)) focus_bar();
        return;
    }
    editing_bar = 0;
    for (int i = page.nitems - 1; i >= 0; i--) {
        const item_t *it = &page.items[i];
        if ((it->link >= 0 || it->ctrl >= 0) && hit(it->x, it->y - scroll + BAR_H, it->w, it->h)) {
            activate(i);
            return;
        }
    }
    focus = -1;
}

// Moves the pointer. Returns the buttons that have just completed a press and release.
static int mouse_event(const ps2_event_t *e) {
    have_mouse = 1;
    mx += e->dx;
    my += e->dy;
    mx = mx < 0 ? 0 : mx >= LCD_W ? LCD_W - 1 : mx;
    my = my < 0 ? 0 : my >= LCD_H ? LCD_H - 1 : my;
    int down = e->buttons & ~buttons, up = buttons & ~e->buttons;
    buttons = e->buttons;
    if (down & 1) { press_x = mx; press_y = my; }
    armed_buttons |= down;
    int clicked = up & armed_buttons;
    armed_buttons &= ~up;
    return clicked;
}

// Forget button state when the screen or the device changes
static void reset_buttons(void) { buttons = 0; armed_buttons = 0; }

// Drains the PS/2 queue, folding motion into one pointer update, and stops at the next key or button
// change. Returns 1 with that event in *e; *clicked holds completed clicks, *moved is set on motion.
static int next_action(ps2_event_t *e, int *clicked, int *moved) {
    while (ps2_poll(e)) {
        *clicked = 0;
        if (e->type != PS2_EV_MOUSE) return 1;
        int held = buttons;
        *clicked = mouse_event(e);
        if (e->dx || e->dy) *moved = 1;
        if (held != buttons) return 1;
    }
    return 0;
}

// Middle click: full panel reset and repaint, for RF glitches
static void repaint(void) { lcd_recover(); move_pointer(); }

// ---------- PS/2 hot-plug ----------
static int ps2_has(int kind) { return ps2_ports[0].kind == kind || ps2_ports[1].kind == kind; }

static int hotplug(void) {
    if (!ps2_hotplug(3)) return 0;
    have_mouse = ps2_has(PS2_MOUSE);
    reset_buttons();
    return 1;
}

// ---------- optional /wifi.txt (never written, never formatted) ----------
#if BROWSER_SD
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
#if BROWSER_SD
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

// ---------- Tablet Setup: temporary WPA2 AP + captive portal ----------
#define AP_NAME "ESP32-Browser-Setup"
#define AP_IP   "192.168.4.1"
#define AP_PASS "12345678"                              // fixed, so it works even if the panel is white
#define PORTAL_BODY_MAX 2048

// ESP-IDF 5.3 sets these at build time, not in httpd_config_t. Phones exceed the 512-byte default (HTTP 431).
_Static_assert(CONFIG_HTTPD_MAX_REQ_HDR_LEN >= 4096, "add CONFIG_HTTPD_MAX_REQ_HDR_LEN=4096 to sdkconfig.defaults");
_Static_assert(CONFIG_HTTPD_MAX_URI_LEN >= 1024, "add CONFIG_HTTPD_MAX_URI_LEN=1024 to sdkconfig.defaults");

static char (*portal_nets)[33];
static int portal_count;
// [0] primary, [1] optional backup. RAM only, wiped when the login screen is left.
static struct { char ssid[2][33], pass[2][64]; } creds;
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
    if (unnamed_ssid(s)) return "[Hidden Network]";
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c > ' ' && c < 0x7F && c != '?') return s;
    }
    return "[Non-ASCII name]";                          // still selectable and connectable
}

static void send_escaped(httpd_req_t *req, const char *s) {
    for (; *s; s++) {
        const char *esc = *s == '&' ? "&amp;" : *s == '<' ? "&lt;" : *s == '>' ? "&gt;" :
                          *s == '"' ? "&quot;" : *s == '\'' ? "&#39;" : NULL;
        if (esc) httpd_resp_sendstr_chunk(req, esc);
        else httpd_resp_send_chunk(req, s, 1);
    }
}

// One network block; k and pk are the form field names of the name and password
static void send_network(httpd_req_t *req, const char *title, char k, char pk, const char *required) {
    char h[420];
    snprintf(h, sizeof(h),
        "<h3>%s</h3>Networks found<select onchange=\"document.getElementById('%c').value=this.value\">"
        "<option value=''>Hidden / other (type below)</option>", title, k);
    httpd_resp_sendstr_chunk(req, h);
    for (int i = 0; i < portal_count; i++) {
        if (unnamed_ssid(portal_nets[i])) continue;
        httpd_resp_sendstr_chunk(req, "<option value=\"");
        send_escaped(req, portal_nets[i]);
        httpd_resp_sendstr_chunk(req, "\">");
        send_escaped(req, portal_nets[i]);
        httpd_resp_sendstr_chunk(req, "</option>");
    }
    snprintf(h, sizeof(h),
        "</select>Network name<input id=%c name=%c maxlength=32 %s autocapitalize=off autocorrect=off>"
        "Password (empty if open)<input id=%c name=%c class=pw type=password maxlength=63 "
        "autocapitalize=off autocorrect=off>", k, k, required, pk, pk);
    httpd_resp_sendstr_chunk(req, h);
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
        "<form method=post action=/save accept-charset=utf-8>");
    send_network(req, "Network 1 (SSID 1 / Password 1)", 's', 'p', "required");
    send_network(req, "Backup network 2 (optional)", 't', 'q', "");
    httpd_resp_sendstr_chunk(req,
        "<label><input type=checkbox onclick=\"for(const e of document.querySelectorAll('.pw'))"
        "e.type=this.checked?'text':'password'\"> Show passwords</label><button>Connect</button></form>");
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
    static char body[PORTAL_BODY_MAX];                  // only the single server task uses it
    size_t got = 0, remaining = req->content_len;
    if (!remaining || remaining >= sizeof(body)) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad form");
    for (int tries = 0; remaining > 0;) {
        int r = httpd_req_recv(req, body + got, remaining);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++tries < 3) continue;
        if (r <= 0) { memset(body, 0, sizeof(body)); return ESP_FAIL; }
        got += r;
        remaining -= r;
    }
    body[got] = 0;
    char ssid[2][33], pass[2][64];
    memset(ssid, 0, sizeof(ssid));
    memset(pass, 0, sizeof(pass));
    int ok = !portal_done &&
             form_value(body, 's', ssid[0], sizeof(ssid[0])) && ssid[0][0] &&
             form_value(body, 'p', pass[0], sizeof(pass[0])) &&
             form_value(body, 't', ssid[1], sizeof(ssid[1])) &&
             form_value(body, 'q', pass[1], sizeof(pass[1]));
    if (ok && !ssid[1][0]) memset(pass[1], 0, sizeof(pass[1]));     // autofill without a backup name
    for (int i = 0; ok && i < 2; i++)
        if (pass[i][0] && strlen(pass[i]) < 8) ok = 0;
    memset(body, 0, sizeof(body));
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    if (ok) {
        memcpy(creds.ssid, ssid, sizeof(ssid));
        memcpy(creds.pass, pass, sizeof(pass));
    }
    memset(pass, 0, sizeof(pass));
    if (!ok) return httpd_resp_sendstr(req, "Name: 1-32 bytes. Password: empty or 8-63. <a href=/>Back</a>");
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

static void button_box(int x, int y, int w, const char *label, int focused) {
    lcd_fill(x, y, w, 16, focused ? RGB565(230, 120, 0) : GREY);
    lcd_text(x + 6, y + 2, label, (w - 8) / 6, 0, 1, ST_BOLD);
}

// Why Tablet Setup ended; shown on the login screen
static char setup_note[100];

static int setup_ok(const char *fn, esp_err_t err) {
    if (err == ESP_OK) return 1;
    snprintf(setup_note, sizeof(setup_note), "%s: %s", fn, esp_err_to_name(err));
    return ok_or_show(fn, err);
}

static volatile int ap_joined;
static void on_sta_join(void *arg, esp_event_base_t base, int32_t id, void *data) { ap_joined = 1; }

// Also covers any esp_wifi_start() made inside net.c
static void on_wifi_start(void *arg, esp_event_base_t base, int32_t id, void *data) {
    esp_wifi_set_max_tx_power(WIFI_TX_POWER);
}

static void draw_setup_screen(void) {
    lcd_clip(0, LCD_H);
    lcd_fill(0, 0, LCD_W, LCD_H, RGB565(20, 30, 50));
    button_box(8, 1, 56, "[Cancel]", 0);       // clear of the [Tablet Setup] button
    button_box(220, 1, 98, "[Exit to Menu]", 0);
    lcd_text(8, 22, "Tablet Setup", 51, 0xFFFF, 2, ST_BOLD);
    lcd_text(8, 56, "AP: " AP_NAME, 51, 0xFFFF, 2, 0);
    lcd_text(8, 86, "Key: " AP_PASS, 51, RGB565(255, 180, 0), 2, ST_BOLD);
    lcd_text(8, 116, "http://" AP_IP, 51, 0xFFFF, 2, 0);
    lcd_text(8, 150, "Join the AP with the key, then open the URL.", 51, GREY, 1, 0);
    lcd_text(8, 168, "Wrong password? Forget the network, rejoin.", 51, GREY, 1, 0);
    lcd_text(8, 200, "Esc/Right-click cancels. Closes after 5 min.", 51, GREY, 1, 0);
    lcd_text(8, 224, "F12 or BOOT button: menu", 51, GREY, 1, 0);
    draw_tick(292, 22);
}

// Returns 1 with creds filled, 0 on cancel, timeout or error. Leaves Wi-Fi in STA mode.
static int tablet_setup(char (*nets)[33], int count) {
    static esp_netif_t *ap;
    httpd_handle_t srv = NULL;
    int sock = -1, result = 0;
    portal_nets = nets;
    portal_count = count;
    portal_done = 0;
    setup_note[0] = 0;
    message("Starting setup network...", AP_NAME);

    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    memcpy(wc.ap.ssid, AP_NAME, strlen(AP_NAME));
    wc.ap.ssid_len = strlen(AP_NAME);
    wc.ap.channel = 1;
    wc.ap.max_connection = 2;
    wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
    memcpy(wc.ap.password, AP_PASS, strlen(AP_PASS));

    static esp_event_handler_instance_t join_handler;
    if (!join_handler && !setup_ok("esp_event_handler_instance_register", esp_event_handler_instance_register(
            WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, on_sta_join, NULL, &join_handler))) return 0;

    esp_wifi_disconnect();
    // stop first, so the AP never comes up with an old or open config
    if (!setup_ok("esp_wifi_stop", esp_wifi_stop())) goto out;
    if (!ap) ap = esp_netif_create_default_wifi_ap();
    if (!ap) {
        snprintf(setup_note, sizeof(setup_note), "esp_netif_create_default_wifi_ap returned NULL");
        message("Tablet Setup failed", setup_note);
        vTaskDelay(pdMS_TO_TICKS(3000));
        goto out;
    }
    if (!setup_ok("esp_wifi_set_storage", esp_wifi_set_storage(WIFI_STORAGE_RAM)) ||
        !setup_ok("esp_wifi_set_mode", esp_wifi_set_mode(WIFI_MODE_AP)) ||
        !setup_ok("esp_wifi_set_config", esp_wifi_set_config(WIFI_IF_AP, &wc)) ||
        !setup_ok("esp_wifi_start", esp_wifi_start())) goto out;
    esp_wifi_set_max_tx_power(WIFI_TX_POWER);
    ap_joined = 0;
    draw_setup_screen();
    vTaskDelay(pdMS_TO_TICKS(250));                     // let the first TX burst settle
    lcd_recover();
    move_pointer();
    int64_t repaint_at = esp_timer_get_time() + 1000000;    // and once more, 1 s later
    int64_t join_repaint_at = 0;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 8192;
    if (!setup_ok("httpd_start", httpd_start(&srv, &cfg))) goto out;
    const httpd_uri_t get = { .uri = "/*", .method = HTTP_GET, .handler = portal_get };
    const httpd_uri_t post = { .uri = "/save", .method = HTTP_POST, .handler = portal_post };
    if (!setup_ok("httpd_register_uri_handler", httpd_register_uri_handler(srv, &get)) ||
        !setup_ok("httpd_register_uri_handler", httpd_register_uri_handler(srv, &post))) goto out;

    sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(53);
    if (sock < 0 || bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        snprintf(setup_note, sizeof(setup_note), "DNS %s failed: errno %d", sock < 0 ? "socket" : "bind", errno);
        message("Tablet Setup failed", setup_note);
        vTaskDelay(pdMS_TO_TICKS(3000));
        goto out;
    }

    // Drop whatever queued during start-up, including any click made while the screen was busy
    ps2_event_t e;
    while (ps2_poll(&e)) {
        if (e.type == PS2_EV_MOUSE) mouse_event(&e);
        else if (e.hid == 0x45) exit_to_menu();
    }
    armed_buttons = 0;
    show();

    int64_t entered = esp_timer_get_time(), end = entered + 300 * 1000000LL;
    int cancel = 0;
    while (!portal_done && esp_timer_get_time() < end) {
        int clicked, moved = 0;
        while (!cancel && next_action(&e, &clicked, &moved)) {
            if (e.type == PS2_EV_KEY) {
                if (e.hid == 0x45) exit_to_menu();
                if (e.hid == 0x29) cancel = 1;
                continue;
            }
            if (esp_timer_get_time() - entered < 600000) { armed_buttons = 0; continue; }    // too early
            if (clicked & 4) repaint();
            if (clicked & 2) cancel = 1;
            if (clicked & 1) {
                if (hit(8, 1, 56, 16)) cancel = 1;
                else if (hit(220, 1, 98, 16)) exit_to_menu();
            }
        }
        if (cancel) break;
        if (moved) move_pointer();
        if (ap_joined) {                                // a tablet joined: repaint after its burst
            ap_joined = 0;
            join_repaint_at = esp_timer_get_time() + 250000;
        }
        int64_t now = esp_timer_get_time();
        int due = 0;
        if (repaint_at && now >= repaint_at) { repaint_at = 0; due = 1; }
        if (join_repaint_at && now >= join_repaint_at) { join_repaint_at = 0; due = 1; }
        if (due) {
            draw_setup_screen();
            lcd_recover();
            move_pointer();
        }
        heartbeat(292, 22);
        boot_button_poll();
        if (hotplug()) move_pointer();
        dns_poll(sock);
        vTaskDelay(LOOP_TICKS);
    }
    snprintf(setup_note, sizeof(setup_note), "Tablet Setup %s", cancel ? "cancelled" : "timed out");
    if (portal_done) {
        vTaskDelay(pdMS_TO_TICKS(1500));                // let the reply reach the tablet
        result = 1;
    }
out:
    if (sock >= 0) close(sock);
    if (srv) httpd_stop(srv);
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);   // AP off
    if (err != ESP_OK) setup_ok("esp_wifi_set_mode", err);
    lcd_recover();                                      // mode change
    return result;
}

// ---------- Wi-Fi login (RAM only) ----------
enum { F_LIST, F_SSID, F_PASS, F_CONNECT, F_RESCAN, F_TABLET, F_EXIT, F_COUNT };
#define ROWS 8
#define MAX_NETS 12

// Non-blocking scan, so input, the BOOT button and the countdown stay alive
static volatile int scan_done;
static void on_scan_done(void *arg, esp_event_base_t base, int32_t id, void *data) { scan_done = 1; }

static int scan_start(void) {
    static esp_event_handler_instance_t handler;
    if (!handler && !ok_or_show("Scan handler", esp_event_handler_instance_register(
            WIFI_EVENT, WIFI_EVENT_SCAN_DONE, on_scan_done, NULL, &handler))) return 0;
    esp_wifi_disconnect();                              // a pending connect would block the scan
    if (!ok_or_show("Wi-Fi storage", esp_wifi_set_storage(WIFI_STORAGE_RAM)) ||
        !ok_or_show("Wi-Fi STA mode", esp_wifi_set_mode(WIFI_MODE_STA)) ||
        !ok_or_show("Wi-Fi start", esp_wifi_start())) return 0;
    esp_wifi_set_max_tx_power(WIFI_TX_POWER);
    scan_done = 0;
    return ok_or_show("Wi-Fi scan", esp_wifi_scan_start(NULL, false));
}

// Copies unique names (strongest first) and frees the driver's scan list
static int scan_collect(char (*nets)[33], int max) {
    uint16_t count = 24;
    wifi_ap_record_t *rec = heap_caps_calloc(count, sizeof(*rec), MALLOC_CAP_SPIRAM);
    int n = 0;
    if (!rec) { esp_wifi_clear_ap_list(); return 0; }
    if (esp_wifi_scan_get_ap_records(&count, rec) != ESP_OK) count = 0;
    for (int i = 0; i < count && n < max; i++) {
        const char *name = (const char *)rec[i].ssid;
        int dup = 0;
        // records arrive strongest first, so the first one kept is the strongest
        for (int j = 0; j < n; j++) dup |= !strcmp(nets[j], name) || (unnamed_ssid(nets[j]) && unnamed_ssid(name));
        if (!dup) snprintf(nets[n++], 33, "%s", name);
    }
    free(rec);
    return n;
}

// Seconds until the automatic return to the menu, or -1 once anyone is using the device
static int idle_countdown(void) {
    wifi_sta_list_t clients;
    wifi_mode_t mode;
    if (ps2_input_count) return -1;
    if (esp_wifi_get_mode(&mode) == ESP_OK && (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA) &&
        esp_wifi_ap_get_sta_list(&clients) == ESP_OK && clients.num) return -1;
    int left = IDLE_EXIT_S - (int)(esp_timer_get_time() / 1000000);
    if (left <= 0) exit_to_menu();
    return left;
}

static void wifi_login(void) {
    static char nets[MAX_NETS][33], ssid[33], pass[64];     // kept across failed attempts
    static size_t ssid_c, pass_c;
    const char *note = "";
    int n = 0, sel = 0, top = 0, f = F_SSID, rescan = 1, auto_try = 0;
    int scanning = 0, redraw = 1, countdown = -1, portal_used = 0;
    int64_t scan_end = 0;

    if (read_wifi_txt(ssid, pass)) auto_try = 1;
    ssid_c = strlen(ssid);
    pass_c = strlen(pass);
    reset_buttons();

    for (;;) {
        int connect = 0, tablet = 0, pick = 0;
        if (auto_try) { auto_try = 0; rescan = 0; connect = 1; }

        if (rescan && scanning) rescan = 0;             // one is already running
        if (rescan) {
            rescan = n = sel = top = 0;
            scanning = scan_start();
            lcd_recover();                              // the radio just powered up
            scan_end = esp_timer_get_time() + 10 * 1000000LL;
            if (!scanning) note = "Scan failed: F5 retries";
            redraw = 1;
        }
        if (scanning && (scan_done || esp_timer_get_time() > scan_end)) {
            if (!scan_done) esp_wifi_scan_stop();
            n = scan_collect(nets, MAX_NETS);
            scanning = 0;
            lcd_recover();                              // scan bursts are over
            sel = top = 0;
            if (n && f == F_SSID && !ssid[0]) f = F_LIST;
            redraw = 1;
        }

        boot_button_poll();
        heartbeat(292, 22);
        int left = portal_used ? -1 : idle_countdown();
        if (left != countdown) { countdown = left; redraw = 1; }
        if (hotplug()) redraw = 1;

        ps2_event_t e;
        int clicked = 0, moved = 0;
        int got = !connect && next_action(&e, &clicked, &moved);
        if (got) {
            if (e.type == PS2_EV_MOUSE) {
                if (clicked & 4) repaint();
                if (clicked & 2) { rescan = 1; note = ""; redraw = 1; }
                if (clicked & 1) {
                    redraw = 1;
                    if (hit(92, 1, 124, 16)) tablet = 1;
                    else if (hit(220, 1, 98, 16)) exit_to_menu();
                    else if (hit(0, 20, LCD_W, ROWS * 14)) {
                        int row = (my - 20) / 14;
                        if (row == (press_y - 20) / 14 && top + row < n) { sel = top + row; pick = 1; }
                    }
                    else if (hit(0, 136, LCD_W, 15)) f = F_SSID;
                    else if (hit(0, 154, LCD_W, 15)) f = F_PASS;
                    else if (hit(8, 176, 150, 16)) connect = 1;
                    else if (hit(166, 176, 100, 16)) { rescan = 1; note = ""; }
                }
            } else {
                redraw = 1;
                if (e.hid == 0x45) exit_to_menu();                        // F12
                else if (e.hid == 0x3B) tablet = 1;                       // F2
                else if (e.hid == 0x3E) { rescan = 1; note = ""; }        // F5
                else if (e.hid == 0x3A) reveal = !reveal;                 // F1
                else if (e.hid == 0x2B) f = (f + ((e.mods & PS2_MOD_SHIFT) ? F_COUNT - 1 : 1)) % F_COUNT;
                else if (e.hid == 0x28 || e.hid == 0x58) {
                    if (f == F_LIST && n) pick = 1;
                    else if (f == F_TABLET) tablet = 1;
                    else if (f == F_EXIT) exit_to_menu();
                    else if (f == F_RESCAN) { rescan = 1; note = ""; }
                    else connect = 1;
                }
                else if (f == F_SSID) line_edit(ssid, sizeof(ssid), &ssid_c, &e);
                else if (f == F_PASS) line_edit(pass, sizeof(pass), &pass_c, &e);
                else if (f == F_LIST && e.hid == 0x52 && sel > 0) sel--;
                else if (f == F_LIST && e.hid == 0x51 && sel < n - 1) sel++;
            }
        }
        if (moved && !redraw) move_pointer();           // pointer only: nothing else changed
        if (!got && !connect && !redraw) vTaskDelay(LOOP_TICKS);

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
        if ((tablet || connect) && scanning) {
            esp_wifi_scan_stop();
            n = scan_collect(nets, MAX_NETS);
            scanning = 0;
        }
        if (tablet) {
            portal_used = 1;                            // no idle exit during or after setup
            if (tablet_setup(nets, n)) {
                connect = 1;
                snprintf(ssid, sizeof(ssid), "%s", creds.ssid[0]);
                snprintf(pass, sizeof(pass), "%s", creds.pass[0]);
                ssid_c = strlen(ssid);
                pass_c = strlen(pass);
                note = "";
            } else note = setup_note;
            redraw = 1;
        }
        if (connect) {
            redraw = 1;
            if (!ssid[0]) { note = "Enter a network name first"; f = F_SSID; }
            else if (pass[0] && strlen(pass) < 8) { note = "Password: 8+ characters, or empty if open"; f = F_PASS; }
            else {
                message("Connecting...", ssid_label(ssid));
                int joined = net_connect(ssid, pass);
                esp_wifi_set_max_tx_power(WIFI_TX_POWER);
                // Backup applies while the fields still hold network 1 from Tablet Setup
                if (!joined && creds.ssid[1][0] && !strcmp(ssid, creds.ssid[0]) && !strcmp(pass, creds.pass[0])) {
                    lcd_recover();
                    message("Trying backup network...", ssid_label(creds.ssid[1]));
                    esp_wifi_disconnect();
                    vTaskDelay(pdMS_TO_TICKS(500));         // let the old attempt's events pass
                    joined = net_connect(creds.ssid[1], creds.pass[1]);
                    esp_wifi_set_max_tx_power(WIFI_TX_POWER);
                }
                lcd_recover();
                if (joined) break;
                note = "Connection failed. Check and try again";
                f = F_PASS;
            }
        }

        if (!redraw) continue;
        redraw = 0;
        if (sel < top) top = sel;
        if (sel >= top + ROWS) top = sel - ROWS + 1;

        lcd_clip(0, LCD_H);
        lcd_fill(0, 0, LCD_W, LCD_H, RGB565(20, 30, 50));
        lcd_text(4, 4, "Wi-Fi login", 11, 0xFFFF, 1, ST_BOLD);
        button_box(92, 1, 124, "[Tablet Setup (F2)]", f == F_TABLET);
        button_box(220, 1, 98, "[Exit to Menu]", f == F_EXIT);
        if (scanning) lcd_text(8, 24, "Scanning Wi-Fi...", 51, GREY, 1, 0);
        else if (!n) lcd_text(8, 24, "No networks found (F5 rescans)", 51, GREY, 1, 0);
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
        button_box(8, 176, 150, "Connect (Enter)", f == F_CONNECT);
        button_box(166, 176, 100, "Rescan (F5)", f == F_RESCAN);
        lcd_text(8, 196, note, 51, RGB565(255, 180, 0), 1, 0);
        if (strlen(note) > 51) lcd_text(8, 210, note + 51, 51, RGB565(255, 180, 0), 1, 0);
        if (countdown > 0) {
            char line[40];
            snprintf(line, sizeof(line), "Returning to menu in %ds", countdown);
            lcd_text(8, 210, line, 51, 0xFFFF, 1, ST_BOLD);
        }
        lcd_text(8, 224, "Tab focus  F1 show  F12/BOOT menu", 51, GREY, 1, 0);
        draw_tick(292, 22);
        show();
    }
    if (scanning) esp_wifi_scan_stop();
    memset(pass, 0, sizeof(pass));
    memset(&creds, 0, sizeof(creds));
    reveal = 0;
}

// Everything runs here: the default main-task stack is too small for Wi-Fi, TLS and page layout
#define APP_STACK 16384

static void browser_task(void *arg) {
    uint32_t last = crumb;
    crumb = CRUMB | 1;
    proxy_on = CONFIG_BROWSER_PROXY_PREFIX[0] != 0;
    lcd_init();
    lcd_clip(0, LCD_H);
    lcd_fill(0, 0, LCD_W, LCD_H, RGB565(20, 30, 50));       // never leave the panel white
    show();
    if ((last & ~0xFFu) == CRUMB && (last & 0xFF) >= 1 && (last & 0xFF) <= 4) {
        char s[52];
        snprintf(s, sizeof(s), "Stopped at step [%d/4] %s", (int)(last & 0xFF), STEPS[(last & 0xFF) - 1]);
        message("Last run ended unexpectedly", s);
        vTaskDelay(pdMS_TO_TICKS(3000));
        lcd_fill(0, 0, LCD_W, LCD_H, RGB565(20, 30, 50));
    }
    step(1);
    vTaskDelay(pdMS_TO_TICKS(400));                  // devices need time after power-on
    step(2);
    int a = ps2_init_port(0, PIN_PS2A_DATA, PIN_PS2A_CLK);
    int b = ps2_init_port(1, PIN_PS2B_DATA, PIN_PS2B_CLK);
    have_mouse = a == PS2_MOUSE || b == PS2_MOUSE;   // nothing found is fine: hot-plug continues
    page.arena.base = heap_caps_malloc(ARENA_SIZE, MALLOC_CAP_SPIRAM);
    page.arena.size = ARENA_SIZE;
    history = heap_caps_malloc(HIST_MAX * URL_MAX, MALLOC_CAP_SPIRAM);
    if (!page.arena.base || !history) {
        ok_or_show("PSRAM allocation", ESP_ERR_NO_MEM);
        exit_to_menu();
    }

    step(3);
    net_init();
    ok_or_show("AP start handler", esp_event_handler_instance_register(
        WIFI_EVENT, WIFI_EVENT_AP_START, on_wifi_start, NULL, NULL));
    ok_or_show("STA start handler", esp_event_handler_instance_register(
        WIFI_EVENT, WIFI_EVENT_STA_START, on_wifi_start, NULL, NULL));
    lcd_recover();
    step(4);
    wifi_login();
    show_home();

    for (;;) {
        ps2_event_t e;
        int moved = 0;
        while (ps2_poll(&e)) {
            if (e.type == PS2_EV_KEY) { on_key(&e); continue; }
            int clicked = mouse_event(&e);
            if (e.wheel) scroll_by(e.wheel * 36);
            if (clicked & 1) click();
            if (clicked & 2) back();
            if (clicked & 4) repaint();
            if (e.dx || e.dy) moved = 1;
        }
        boot_button_poll();
        if (hotplug()) moved = 1;
        if (dirty) { dirty = 0; draw(); show(); }
        else if (moved) move_pointer();
        heartbeat(258, 2);
        vTaskDelay(LOOP_TICKS);
    }
}

void app_main(void) {
    // Next reset goes back to the menu. Only otadata is written.
    const esp_partition_t *menu = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, "boot-menu");
    esp_err_t err = menu ? esp_ota_set_boot_partition(menu) : ESP_ERR_NOT_FOUND;
    boot_button_init();
    if (err == ESP_OK && xTaskCreatePinnedToCore(browser_task, "browser", APP_STACK, NULL, 1, NULL, 0) == pdPASS) return;
    lcd_init();
    ok_or_show(err == ESP_OK ? "Browser task" : "Boot menu select", err == ESP_OK ? ESP_ERR_NO_MEM : err);
    exit_to_menu();
}
