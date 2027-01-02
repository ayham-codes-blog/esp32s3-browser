// browser/main/main.c
#include <errno.h>
#include <ctype.h>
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
#include "font.h"
#include "html.h"
#include "image.h"
#include "lcd.h"
#include "loader.h"
#include "net.h"
#include "page.h"
#include "ps2.h"
#include "storage.h"
#include "audio.h"
#include "youtube.h"
#include "hub.h"
#include "spectrum.h"
#include "font.h"
#include "url.h"
#include "esp_http_server.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"

#define BAR_H 32                                                // tab strip + toolbar
#define VK_H  84                                                // on-screen keyboard
#define VK_Y  (LCD_H - VK_H)
#define VIEW_H (LCD_H - BAR_H - (vk_open ? VK_H : 0) - (spec_on ? SPEC_H : 0))
#define BODY_MAX 4096
#define LOOP_TICKS (pdMS_TO_TICKS(8) ? pdMS_TO_TICKS(8) : 1)   // one tick (10 ms) at the default 100 Hz
#define WIFI_TX_POWER 40                                        // quarter-dBm units
#define GREY RGB565(215, 218, 224)

static int mx = LCD_W / 2, my = LCD_H / 2, have_mouse, buttons;
static int armed_buttons;                   // pressed on this screen, waiting for release
static int press_x, press_y;                // where the left button went down
static int reveal;                          // F1: show password characters
static int spec_on, ar_mode, bar_all;
static int vk_open, vk_shift, vk_sym;       // on-screen keyboard
#define CLIP_MAX 16384
static char *clip;                          // clipboard, UTF-8 in PSRAM
static int64_t right_down;                  // when the right button went down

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
    move_pointer();
}

// ---------- leaving the app ----------
#define BOOT_BTN GPIO_NUM_0
#define IDLE_EXIT_S 15

// Crash breadcrumb in RTC RAM (no flash, no NVS). Survives a panic reset; cleared on a clean exit.
#define CRUMB 0xB7C0DE00u
static RTC_NOINIT_ATTR uint32_t crumb;

// otadata is the only thing written; no NVS
static void exit_to_menu(void) {
    audio_stop();
    vTaskDelay(pdMS_TO_TICKS(100));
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

// One-line text box with a 1 px caret; scrolls horizontally to keep the caret visible
static void draw_field(int x, int y, int w, const char *s, size_t caret, int focused, int mask, uint16_t fg) {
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
    if (i) lcd_text(x + 3, y + 1, vis, i, fg, 1, 0);
    if (focused) lcd_fill(x + 3 + ((int)caret - from) * 6, y + 2, 1, 10, fg);
}

// ---------- input ----------
// Caret editing shared by the URL bar, page fields and the login screen. Returns 1 if consumed.
static int line_edit(char *s, size_t cap, size_t *c, const ps2_event_t *e) {
    size_t n = strlen(s);
    if (*c > n) *c = n;
    if (e->mods & (PS2_MOD_CTRL | PS2_MOD_ALT)) return 0;
    switch (e->hid) {
        case 0x50: while (*c && ((unsigned char)s[--*c] & 0xC0) == 0x80) {} return 1;                                   // Left
        case 0x4F: if (*c < n) do (*c)++; while (((unsigned char)s[*c] & 0xC0) == 0x80); return 1;                               // Right
        case 0x52: case 0x4A: *c = 0; return 1;                                // Up, Home
        case 0x51: case 0x4D: *c = n; return 1;                                // Down, End
        case 0x2A:                                                             // Backspace
            if (*c) {
                size_t from = *c;
                while (from && ((unsigned char)s[--from] & 0xC0) == 0x80) {}
                memmove(s + from, s + *c, n - *c + 1);
                *c = from;
            }
            return 1;
        case 0x4C:
            if (*c < n) {
                size_t to = *c + 1;
                while (((unsigned char)s[to] & 0xC0) == 0x80) to++;
                memmove(s + *c, s + to, n - to + 1);
            }
            return 1;  // Delete
        default: break;
    }
    if (!e->ch) return 0;
    if (n + 1 < cap) { memmove(s + *c + 1, s + *c, n - *c + 1); s[(*c)++] = e->ch; }
    return 1;
}

// True if the left button went down inside the box and the pointer is still inside it on release
static int hit(int x, int y, int w, int h) {
    return mx >= x && mx < x + w && my >= y && my < y + h &&
           press_x >= x && press_x < x + w && press_y >= y && press_y < y + h;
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
    if (down & 2) right_down = esp_timer_get_time();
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

// Ctrl+Alt+R: full panel reset and repaint, for RF glitches (dark for about 0.5 s)
static void repaint(void) { lcd_recover(); move_pointer(); }
static int repaint_key(const ps2_event_t *e) {
    return e->type == PS2_EV_KEY && e->hid == 0x15 && (e->mods & PS2_MOD_CTRL) && (e->mods & PS2_MOD_ALT);
}

// ---------- PS/2 hot-plug ----------
static int ps2_has(int kind) { return ps2_ports[0].kind == kind || ps2_ports[1].kind == kind; }

static int hotplug(void) {
    if (!ps2_hotplug(3)) return 0;
    have_mouse = ps2_has(PS2_MOUSE);
    reset_buttons();
    return 1;
}

// ---------- clipboard and on-screen keyboard ----------
// Inserts UTF-8 at the caret, never cutting a character in half
static void insert_utf8(char *dst, size_t cap, size_t *c, const char *s) {
    size_t n = strlen(dst), add = strlen(s);
    if (*c > n) *c = n;
    if (n + add >= cap) {
        add = cap > n + 1 ? cap - n - 1 : 0;
        while (add && ((unsigned char)s[add] & 0xC0) == 0x80) add--;
    }
    memmove(dst + *c + add, dst + *c, n - *c + 1);
    memcpy(dst + *c, s, add);
    *c += add;
}

// Six rows of 14 px. Digit and letter rows have ten 32 px cells.
static const char *const VK_ABC[3] = { "qwertyuiop", "asdfghjkl/", "zxcvbnm." };
static const char *const VK_SYM[3] = { "!@#$%^&*()", "-_:;=+[]{}", "?,'\"<>|~" };
static const char *const VK_AR[2][3][10] = {
    { { "ض", "ص", "ث", "ق", "ف", "غ", "ع", "ه", "خ", "ح" }, { "ش", "س", "ي", "ب", "ل", "ا", "ت", "ن", "م", "ك" },
      { "ج", "د", "ر", "ز", "و", "ة", "ى", "ط" } },
    { { "أ", "إ", "آ", "ء", "ئ", "ؤ", "ذ", "ظ", "لا", "؟" }, { "ش", "س", "ي", "ب", "ل", "ا", "ت", "ن", "م", "ك" },
      { "ج", "د", "ر", "ز", "و", "ة", "ى", "ط" } } };
static const char *const VK_FN[] = { "123", "EN/AR", "Copy", "Paste", "Space", "Enter", "Hide" };
static const int VK_FN_X[] = { 0, 36, 84, 124, 172, 228, 280, 320 };
static const char *const VK_NAV[] = { "<", "^", "v", ">", "Home", "End", "Bksp" };
static const uint8_t VK_NAV_HID[] = { 0x50, 0x52, 0x51, 0x4F, 0x4A, 0x4D, 0x2A };
static const int VK_NAV_X[] = { 0, 40, 80, 120, 160, 208, 256, 320 };

static void vk_cell(int x, int y, int w, const char *label, int lit) {
    char shown[24];
    text_visual(label, shown, sizeof(shown));
    int n = (int)strlen(shown);
    lcd_fill(x + 1, y + 1, w - 2, 12, lit ? RGB565(0xF2, 0xB8, 0x4B) : RGB565(0x3A, 0x42, 0x4F));
    lcd_text(x + (w - n * 6) / 2, y + 1, shown, n, lit ? 0 : RGB565(0xE2, 0xE6, 0xEC), 1, 0);
}

// The character(s) on letter key i of row r, or NULL
static const char *vk_key(int r, int i, char *tmp) {
    if (ar_mode && !vk_sym) return i < 10 ? VK_AR[vk_shift][r][i] : NULL;
    const char *keys = vk_sym ? VK_SYM[r] : VK_ABC[r];
    if (i >= (int)strlen(keys)) return NULL;
    tmp[0] = vk_shift && !vk_sym ? (char)toupper((unsigned char)keys[i]) : keys[i];
    tmp[1] = 0;
    return tmp;
}

static void vk_draw(void) {
    char tmp[2];
    lcd_fill(0, VK_Y, LCD_W, VK_H, RGB565(0x1E, 0x23, 0x2B));
    for (int i = 0; i < 10; i++) {
        char d[2] = { (char)('0' + (i + 1) % 10), 0 };
        vk_cell(i * 32, VK_Y, 32, d, 0);
    }
    for (int r = 0; r < 3; r++)
        for (int i = 0; i < 10; i++) {
            const char *k = vk_key(r, i, tmp);
            if (k) vk_cell((i + (r == 2)) * 32, VK_Y + 14 + r * 14, 32, k, 0);     // row 3 starts after Shift
        }
    vk_cell(0, VK_Y + 42, 32, "^", vk_shift);
    vk_cell(288, VK_Y + 42, 32, "<x", 0);
    for (int i = 0; i < 7; i++)
        vk_cell(VK_FN_X[i], VK_Y + 56, VK_FN_X[i + 1] - VK_FN_X[i], i == 0 && vk_sym ? "abc" : VK_FN[i], i == 1 && ar_mode);
    for (int i = 0; i < 7; i++) vk_cell(VK_NAV_X[i], VK_Y + 70, VK_NAV_X[i + 1] - VK_NAV_X[i], VK_NAV[i], 0);
}

static int insert_text(const char *s);

// A left click on the keyboard: 1 = *e is the key it stands for, 2 = used up, 0 = not on the keyboard
static int vk_click(ps2_event_t *e) {
    if (!vk_open || my < VK_Y || press_y < VK_Y) return 0;
    int r = (my - VK_Y) / 14, i = mx / 32, k = 0;
    char tmp[2];
    memset(e, 0, sizeof(*e));
    e->type = PS2_EV_KEY;
    if (r == 0) { e->ch = (char)('0' + (i + 1) % 10); return 1; }
    if (r <= 3) {
        if (r == 3 && i == 0) { vk_shift = !vk_shift; return 2; }
        if (r == 3 && i == 9) { e->hid = 0x2A; return 1; }
        if (r == 3) i--;
        const char *s = vk_key(r - 1, i, tmp);
        if (!s) return 2;

        vk_shift = 0;
        if ((unsigned char)s[0] >= 0x80) {              // Arabic goes in as UTF-8
            insert_text(s);
            return 2;
        }
        e->ch = s[0];
        return 1;
    }
    if (r == 4) {
        while (k < 6 && mx >= VK_FN_X[k + 1]) k++;
        if (k == 0) { vk_sym = !vk_sym; return 2; }
        if (k == 1) { ar_mode = !ar_mode; vk_sym = 0; return 2; }
        if (k == 2 || k == 3) { e->hid = k == 2 ? 0x06 : 0x19; e->mods = PS2_MOD_CTRL; }
        else if (k == 4) e->ch = ' ';
        else if (k == 5) e->hid = 0x28;
        else { vk_open = 0; return 2; }
        return 1;
    }
    while (k < 6 && mx >= VK_NAV_X[k + 1]) k++;
    e->hid = VK_NAV_HID[k];
    return 1;
}

// Arabic 101 layout by key position (USB usage, as ps2.h reports it): normal, shifted
static const struct { uint8_t hid; const char *n, *s; } AR_KEYS[] = {
    {0x14,"ض","َ"}, {0x1A,"ص","ً"}, {0x08,"ث","ُ"}, {0x15,"ق","ٌ"}, {0x17,"ف","لإ"}, {0x1C,"غ","إ"}, {0x18,"ع","‘"},
    {0x0C,"ه","÷"}, {0x12,"خ","×"}, {0x13,"ح","؛"}, {0x2F,"ج","<"}, {0x30,"د",">"}, {0x04,"ش","ِ"}, {0x16,"س","ٍ"},
    {0x07,"ي","]"}, {0x09,"ب","["}, {0x0A,"ل","لأ"}, {0x0B,"ا","أ"}, {0x0D,"ت","ـ"}, {0x0E,"ن","،"}, {0x0F,"م","/"},
    {0x33,"ك",":"}, {0x34,"ط","\""}, {0x1D,"ئ","~"}, {0x1B,"ء","ْ"}, {0x06,"ؤ","}"}, {0x19,"ر","{"}, {0x05,"لا","لآ"},
    {0x11,"ى","آ"}, {0x10,"ة","’"}, {0x36,"و",","}, {0x37,"ز","."}, {0x38,"ظ","؟"}, {0x35,"ذ","ّ"} };

// ---------- Wi-Fi Setup: temporary WPA2 AP + captive portal ----------
#define AP_NAME "ESP32-Browser-Setup"
#define AP_IP   "192.168.4.1"
#define AP_PASS "12345678"                              // fixed, so it works even if the panel is white
#define PORTAL_BODY_MAX 2048

// ESP-IDF 5.3 sets these at build time, not in httpd_config_t. Phones exceed the 512-byte default (HTTP 431).
_Static_assert(CONFIG_HTTPD_MAX_REQ_HDR_LEN >= 4096, "add CONFIG_HTTPD_MAX_REQ_HDR_LEN=4096 to sdkconfig.defaults");
_Static_assert(CONFIG_HTTPD_MAX_URI_LEN >= 1024, "add CONFIG_HTTPD_MAX_URI_LEN=1024 to sdkconfig.defaults");

static char (*portal_nets)[33];
static int portal_count;
// What the form asked for. Filled by the server task, applied and wiped by the UI task.
static struct { char ssid[WIFI_MAX][33], pass[WIFI_MAX][64], drop[WIFI_MAX][33]; } form;
static volatile int portal_done;

// Nothing usable to connect to: empty, or only '?' / control characters
static int unnamed_ssid(const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c > ' ' && c != 0x7F && c != '?') return 0;
    }
    return 1;
}

// Name as the LCD font can draw it: ASCII and Arabic. Only the UI task calls this.
static const char *ssid_label(const char *s) {
    static char shown[34];
    if (unnamed_ssid(s)) return "[Hidden Network]";
    text_visual(s, shown, sizeof(shown));
    for (const char *p = shown; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c > ' ' && c != 0x7F && c != '?') return shown;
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
        "margin:auto;padding:1em}input:not([type=checkbox]),button{box-sizing:border-box;width:100%;"
        "font:inherit;padding:.5em;margin:.3em 0}summary{padding:.6em 0}</style><h2>Wi-Fi Setup</h2>"
        "<form method=post action=/save accept-charset=utf-8><datalist id=nets>");
    for (int i = 0; i < portal_count; i++) {
        if (unnamed_ssid(portal_nets[i])) continue;
        httpd_resp_sendstr_chunk(req, "<option value=\"");
        send_escaped(req, portal_nets[i]);
        httpd_resp_sendstr_chunk(req, "\">");
    }
    httpd_resp_sendstr_chunk(req, "</datalist>");
    if (wifi_count()) httpd_resp_sendstr_chunk(req, "<h3>Saved networks</h3>");
    char h[400];
    for (int i = 0; i < wifi_count(); i++) {
        httpd_resp_sendstr_chunk(req, "<p><label>");
        send_escaped(req, wifi_get(i)->ssid);
        snprintf(h, sizeof(h), " <input type=checkbox name=r%d value=1> Remove</label></p>", i);
        httpd_resp_sendstr_chunk(req, h);
    }
    httpd_resp_sendstr_chunk(req, "<h3>Add or update</h3>");
    for (int i = 0; i < WIFI_MAX; i++) {
        snprintf(h, sizeof(h),
            "%sSSID<input name=s%d list=nets maxlength=32 autocapitalize=off autocorrect=off>Password"
            "<input name=p%d type=password maxlength=63 autocapitalize=off autocorrect=off>%s",
            i ? "<details><summary>+ Add another network</summary>" : "", i, i, i ? "</details>" : "");
        httpd_resp_sendstr_chunk(req, h);
    }
    httpd_resp_sendstr_chunk(req,
        "<p>Leave a saved network's password empty to keep it. Empty means open for a new one. "
        "Up to 6 networks.</p><button>Save and connect</button></form>");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static int hexval(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// Decodes one x-www-form-urlencoded value. 0 = missing, malformed or too long.
static int form_value(const char *body, const char *key, char *out, size_t cap) {
    const char *p = body;
    size_t kl = strlen(key), n = 0;
    while (p && !(!strncmp(p, key, kl) && p[kl] == '=')) { p = strchr(p, '&'); if (p) p++; }
    if (!p) return 0;
    for (p += kl + 1; *p && *p != '&'; p++) {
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
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    int ok = !portal_done;
    memset(&form, 0, sizeof(form));
    for (int i = 0; ok && i < WIFI_MAX; i++) {
        char k[3] = { 's', (char)('0' + i), 0 }, v[2];
        ok = form_value(body, k, form.ssid[i], sizeof(form.ssid[i]));
        k[0] = 'p';
        ok = ok && form_value(body, k, form.pass[i], sizeof(form.pass[i]));
        size_t n = strlen(form.pass[i]);
        if (!form.ssid[i][0]) memset(form.pass[i], 0, sizeof(form.pass[i]));    // browser autofill
        else if ((n && n < 8) || form.ssid[i][0] == '#' || form.pass[i][0] == '#') ok = 0;
        k[0] = 'r';
        if (i < wifi_count() && form_value(body, k, v, sizeof(v)))
            snprintf(form.drop[i], sizeof(form.drop[i]), "%s", wifi_get(i)->ssid);
    }
    memset(body, 0, sizeof(body));
    if (!ok) {
        memset(&form, 0, sizeof(form));
        return httpd_resp_sendstr(req, "SSID: 1-32 bytes. Password: empty or 8-63. Neither may start with #. "
                                       "<a href=/>Back</a>");
    }
    portal_done = 1;
    return httpd_resp_sendstr(req, "Saved. The ESP32 is connecting; you can leave this network.");
}

// Applies the form to the saved list and writes wifi.txt. Returns how many networks did not fit.
static int apply_form(void) {
    int full = 0;
    for (int i = 0; i < WIFI_MAX; i++)
        if (form.drop[i][0]) wifi_remove(form.drop[i]);
    for (int i = 0; i < WIFI_MAX; i++)
        if (form.ssid[i][0] && !wifi_upsert(form.ssid[i], form.pass[i])) full++;
    memset(&form, 0, sizeof(form));
    wifi_save();
    return full;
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

// Why Wi-Fi Setup ended; shown on the login screen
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
    button_box(8, 1, 56, "[Cancel]", 0);       // clear of the setup button on the login screen
    button_box(220, 1, 98, "[Exit to Menu]", 0);
    lcd_text(8, 22, "Wi-Fi Setup", 51, 0xFFFF, 2, ST_BOLD);
    lcd_text(8, 56, "AP: " AP_NAME, 51, 0xFFFF, 2, 0);
    lcd_text(8, 86, "Key: " AP_PASS, 51, RGB565(255, 180, 0), 2, ST_BOLD);
    lcd_text(8, 116, "http://" AP_IP, 51, 0xFFFF, 2, 0);
    lcd_text(8, 150, "Join the AP with the key, then open the URL.", 51, GREY, 1, 0);
    lcd_text(8, 168, "Wrong password? Forget the network, rejoin.", 51, GREY, 1, 0);
    lcd_text(8, 200, "Esc cancels. Closes after 5 min.", 51, GREY, 1, 0);
    lcd_text(8, 224, "F12 or BOOT button: menu", 51, GREY, 1, 0);
    draw_tick(292, 22);
}

// Returns 1 with creds filled, 0 on cancel, timeout or error. Leaves Wi-Fi in STA mode.
static int wifi_setup(char (*nets)[33], int count) {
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
        message("Wi-Fi Setup failed", setup_note);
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
        message("Wi-Fi Setup failed", setup_note);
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
                if (repaint_key(&e)) repaint();
                continue;
            }
            if (esp_timer_get_time() - entered < 600000) { armed_buttons = 0; continue; }    // too early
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
    snprintf(setup_note, sizeof(setup_note), "Wi-Fi Setup %s", cancel ? "cancelled" : "timed out");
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

// Tries saved networks: those in the scan first (strongest first), then the rest, so hidden ones work too
static int auto_connect(char (*nets)[33], int n) {
    int order[WIFI_MAX], count = 0, used = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < wifi_count(); j++)
            if (!(used & (1 << j)) && !strcmp(nets[i], wifi_get(j)->ssid)) { order[count++] = j; used |= 1 << j; }
    for (int j = 0; j < wifi_count(); j++)
        if (!(used & (1 << j))) order[count++] = j;
    for (int i = 0; i < count; i++) {
        ps2_event_t e;
        while (ps2_poll(&e)) {                          // Esc stops the attempts
            if (e.type == PS2_EV_MOUSE) mouse_event(&e);
            else if (e.hid == 0x45) exit_to_menu();
            else if (e.hid == 0x29) return 0;
        }
        boot_button_poll();
        message("Connecting... (Esc stops)", ssid_label(wifi_get(order[i])->ssid));
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(300));                 // let the old attempt's events pass
        int joined = net_connect(wifi_get(order[i])->ssid, wifi_get(order[i])->pass);
        esp_wifi_set_max_tx_power(WIFI_TX_POWER);
        lcd_recover();
        if (joined) return 1;
    }
    return 0;
}

// from_browser: no automatic connect, and Esc goes back
static void wifi_login(int from_browser) {
    static char nets[MAX_NETS][33], ssid[33], pass[64];     // kept across failed attempts
    static size_t ssid_c, pass_c;
    const char *note = "";
    int n = 0, sel = 0, top = 0, f = F_SSID, rescan = 1;
    int scanning = 0, redraw = 1, countdown = -1, portal_used = 0;
    int64_t scan_end = 0;

    wifi_load();
    int auto_pending = !from_browser && wifi_count() > 0;
    vk_open = 0;
    ssid_c = strlen(ssid);
    pass_c = strlen(pass);
    reset_buttons();

    for (;;) {
        int connect = 0, tablet = 0, pick = 0;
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
            if (auto_pending) {
                auto_pending = 0;
                if (auto_connect(nets, n)) break;
                note = "No saved network answered";
            }
        }

        boot_button_poll();
        heartbeat(292, 22);
        int left = portal_used ? -1 : idle_countdown();
        if (left != countdown) { countdown = left; redraw = 1; }
        if (hotplug()) redraw = 1;

        ps2_event_t e;
        int clicked = 0, moved = 0;
        int got = !connect && next_action(&e, &clicked, &moved);
        if (got && e.type == PS2_EV_MOUSE && (clicked & 1)) {
            ps2_event_t key;
            int used = vk_click(&key);
            if (used == 1) e = key;                     // handled below like a real key
            else if (used == 2) { redraw = 1; got = 0; }
        }
        if (got) {
            if (e.type == PS2_EV_MOUSE) {
                if (clicked & 1) {
                    redraw = 1;
                    if (hit(92, 1, 124, 16)) tablet = 1;
                    else if (hit(220, 1, 98, 16)) exit_to_menu();
                    else if (hit(0, 20, LCD_W, ROWS * 14)) {
                        int row = (my - 20) / 14;
                        if (row == (press_y - 20) / 14 && top + row < n) { sel = top + row; pick = 1; }
                    }
                    else if (hit(0, 136, LCD_W, 15)) { f = F_SSID; vk_open = 1; }
                    else if (hit(0, 154, LCD_W, 15)) { f = F_PASS; vk_open = 1; }
                    else if (hit(8, 176, 150, 16)) connect = 1;
                    else if (hit(166, 176, 100, 16)) { rescan = 1; note = ""; }
                }
            } else {
                redraw = 1;
                if (e.hid == 0x45) exit_to_menu();                        // F12
                else if (repaint_key(&e)) repaint();
                else if (e.hid == 0x29 && vk_open) vk_open = 0;
                else if (e.hid == 0x29 && from_browser) { auto_connect(nets, n); break; }   // Esc: rejoin and go back
                else if ((e.mods & PS2_MOD_CTRL) && e.hid == 0x19 && f == F_PASS) insert_utf8(pass, sizeof(pass), &pass_c, clip);
                else if ((e.mods & PS2_MOD_CTRL) && e.hid == 0x19 && f == F_SSID) insert_utf8(ssid, sizeof(ssid), &ssid_c, clip);
                else if ((e.mods & PS2_MOD_CTRL) && e.hid == 0x06) { if (f == F_SSID) snprintf(clip, CLIP_MAX, "%s", ssid); }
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
            vk_open = 0;
            if (wifi_setup(nets, n)) {
                note = apply_form() ? "List full (6): some were not saved" : "";
                lcd_recover();
                if (auto_connect(nets, n)) break;
                if (!note[0]) note = "No saved network answered";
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
        button_box(92, 1, 124, "[Wi-Fi Setup (F2)]", f == F_TABLET);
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
        draw_field(46, 137, 270, ssid, ssid_c, f == F_SSID, 0, 0);
        draw_field(46, 155, 270, pass, pass_c, f == F_PASS, !reveal, 0);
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
        if (vk_open) vk_draw();
        show();
    }
    vk_open = 0;
    if (scanning) esp_wifi_scan_stop();
    memset(pass, 0, sizeof(pass));
    reveal = 0;
}

// ---------- browser: tabs, chrome and pages ----------
#define TAB_MAX 4
#define STACK_MAX 24
#define TAB_H 14
#define TOOL_H 18
#define SB_X 314                        // scrollbar
#define D_TABS 1
#define D_BAR  2
#define D_VIEW 4
#define D_ALL  7
#define SEARCH_ACTION "https://search.invalid/"
#define CLEAR_ACTION  "https://clear-history.invalid/"

enum { NAV_PUSH, NAV_GOTO, NAV_RELOAD };

typedef struct {
    int used, n, pos;                       // back/forward list: stack[0..n), current = pos
    page_t page;
    char url[URL_MAX];
    char (*stack)[URL_MAX];
    int scroll, focus;
} tab_t;

static tab_t tabs[TAB_MAX];
static int active, dirty, editing_bar, proxy_on, popover, pop_sel, hover = -1;
static char bar[URL_MAX], status[64];
static size_t bar_c, field_c;               // caret positions
static const ctrl_t *field_k;               // control that field_c belongs to
static struct { int on, nav, index; char url[URL_MAX], frag[40]; } pend[TAB_MAX];
static int sb_grab = -1;                    // pointer offset inside the scrollbar thumb while dragging
static int menu_open, menu_x, menu_y;       // right-click menu
static int editing_searx;                   // the address bar is editing the SearXNG URL
static int allow_save;                      // set only while a preview page's Save Image is followed
static char menu_link[URL_MAX];

static void wifi_menu(void);
static void note(const char *s) { snprintf(status, sizeof(status), "%s", s); dirty |= D_BAR; }


static const char *const ENGINE_NAME[ENGINE_COUNT] = { "DuckDuckGo Lite", "Google Basic", "Wikipedia", "FrogFind",
                                                      "Commons Images", "SearXNG Images",
                                                      "Openverse Images", "Mojeek Images", "YouTube Audio" };
static const char *const ENGINE_URL[ENGINE_COUNT] = {
    "https://lite.duckduckgo.com/lite/?q=%s",
    "https://www.google.com/search?q=%s&gbv=1&hl=en&ie=UTF-8&oe=UTF-8",
    "https://en.wikipedia.org/w/index.php?search=%s",
    "http://frogfind.com/?q=%s",
    "https://commons.wikimedia.org/w/api.php?action=query&generator=search&gsrnamespace=6&gsrsearch=%s"
        "&gsrlimit=12&prop=imageinfo&iiprop=url%%7Cmime%%7Csize&iiurlwidth=330&format=json",
    NULL,                                       // SearXNG: built from settings.searx
    "https://api.openverse.org/v1/images/?q=%s&mature=true&page_size=12",
    "https://www.mojeek.com/search?q=%s&fmt=images&safe=0",
    YT_URL "s?q=%s",
};

#define TAB (tabs[active])

// ---------- theme ----------
typedef struct { uint16_t bg, text, card, edge, link, focus; } theme_t;
static const theme_t DARK = { RGB565(0x12, 0x14, 0x18), RGB565(0xE2, 0xE6, 0xEC), RGB565(0x1E, 0x23, 0x2B),
                              RGB565(0x3A, 0x42, 0x4F), RGB565(0x6C, 0xB6, 0xFF), RGB565(0xF2, 0xB8, 0x4B) };
static const theme_t LIGHT = { 0xFFFF, 0, RGB565(225, 228, 234), RGB565(120, 120, 130),
                               RGB565(0, 60, 200), RGB565(200, 100, 0) };
static const theme_t *theme(void) { return settings.dark ? &DARK : &LIGHT; }

static int luma(uint16_t c) { return (((c >> 11) << 3) * 3 + (((c >> 5) & 63) << 2) * 6 + ((c & 31) << 3)) / 10; }

// html.c lays pages out in light colours; dark mode maps them while drawing, so toggling is instant
static uint16_t page_bg(uint16_t c) { return settings.dark ? DARK.bg : c; }
static uint16_t box_bg(uint16_t c) { return settings.dark && luma(c) > 100 ? DARK.card : c; }
static uint16_t text_fg(uint16_t c) {
    if (!settings.dark || luma(c) >= 150) return c;
    int r = c >> 11, g = (c >> 5) & 63, b = c & 31;
    if (abs(r - g / 2) < 4 && abs(b - g / 2) < 4) return DARK.text;             // black and greys
    return (uint16_t)((((r + 31) / 2) << 11) | (((g + 63) / 2) << 5) | ((b + 31) / 2));
}

// ---------- page view ----------
static int view_max(void) { int m = TAB.page.height - VIEW_H; return m > 0 ? m : 0; }

static void clamp_scroll(void) {
    if (TAB.scroll > view_max()) TAB.scroll = view_max();
    if (TAB.scroll < 0) TAB.scroll = 0;
}

static void sync_caret(const ctrl_t *k) {
    size_t n = strlen(k->value);
    if (field_k != k) { field_k = k; field_c = n; }
    else if (field_c > n) field_c = n;
}

static void draw_ctrl(const item_t *it, int y, int focused) {
    ctrl_t *k = &TAB.page.ctrls[it->ctrl];
    const theme_t *t = theme();
    uint16_t fg = t->text;
    lcd_fill(it->x, y, it->w, it->h, k->type == C_SUBMIT || settings.dark ? t->card : 0xFFFF);
    lcd_frame(it->x, y, it->w, it->h, focused ? t->focus : t->edge);
    int room = (it->w - 6) / 6;
    if (k->type == C_CHECKBOX || k->type == C_RADIO) {
        if (k->checked) lcd_fill(it->x + 3, y + 3, it->w - 6, it->h - 6, fg);
    } else if (k->type == C_SUBMIT) {
        lcd_text(it->x + 5, y + 1, k->label, room, fg, 1, 0);
    } else if (k->type == C_SELECT) {
        if (k->nopt) lcd_text(it->x + 3, y + 1, k->opt_text[k->sel], room - 1, fg, 1, 0);
        lcd_text(it->x + it->w - 8, y + 1, "v", 1, fg, 1, 0);
    } else {
        if (focused) sync_caret(k);
        draw_field(it->x, y, it->w, k->value, field_c, focused, k->type == C_PASSWORD && !reveal, fg);
    }
}

static int same_link(int i, int j) {
    const item_t *it = TAB.page.items;
    return j >= 0 && j < TAB.page.nitems && (i == j || (it[i].link >= 0 && it[i].link == it[j].link));
}

// Scrollbar thumb position; 0 if the page fits
static int thumb(int *y, int *h) {
    if (!view_max()) return 0;
    *h = VIEW_H * VIEW_H / TAB.page.height;
    if (*h < 14) *h = 14;
    *y = BAR_H + (int)((int64_t)TAB.scroll * (VIEW_H - *h) / view_max());
    return 1;
}

// Page text selection: (item, character) of both ends
static struct { int on, a, ac, b, bc; const item_t *items; } sel;
static int sel_live(void) { return sel.on && sel.items == TAB.page.items && sel.a < TAB.page.nitems && sel.b < TAB.page.nitems; }
static void sel_range(int *a, int *ac, int *b, int *bc) {
    int flip = sel.a > sel.b || (sel.a == sel.b && sel.ac > sel.bc);
    *a = flip ? sel.b : sel.a; *ac = flip ? sel.bc : sel.ac;
    *b = flip ? sel.a : sel.b; *bc = flip ? sel.ac : sel.bc;
}
static int has_arabic(const item_t *it) {
    for (int i = 0; i < it->len; i++) if ((unsigned char)it->text[i] >= 0x80) return 1;
    return 0;
}
// Which text item and character is at the pointer (the last one above it otherwise)
static int sel_at(int x, int y, int *ch) {
    int best = -1;
    for (int i = 0; i < TAB.page.nitems; i++) {
        const item_t *it = &TAB.page.items[i];
        if (it->kind != IT_TEXT || !it->len) continue;
        int top = it->y - TAB.scroll + BAR_H;
        if (y >= top && y < top + it->h && x < it->x + it->w) {
            *ch = x <= it->x ? 0 : (x - it->x) * it->len / (it->w ? it->w : 1);
            return i;
        }
        if (top <= y) best = i;
    }
    if (best >= 0) *ch = TAB.page.items[best].len;
    return best;
}
static void utf8_put(char *o, size_t *n, unsigned cp) {
    if (*n + 4 >= CLIP_MAX) return;
    if (cp < 0x80) o[(*n)++] = (char)cp;
    else { o[(*n)++] = (char)(0xC0 | cp >> 6); o[(*n)++] = (char)(0x80 | (cp & 0x3F)); }
}
// Glyph codes in screen order back to letters in reading order
static void glyphs_to_utf8(const char *g, int len, char *o, size_t *n) {
    static const uint16_t ALEF[] = { 0x622, 0x623, 0x625, 0x627 }, PUNCT[] = { 0x60C, 0x61B, 0x61F };
    for (int i = len - 1; i >= 0; i--) {
        unsigned c = (unsigned char)g[i];
        if (c >= AR_PUNCT) utf8_put(o, n, PUNCT[(c - AR_PUNCT) % 3]);
        else if (c >= AR_LAMALEF) { utf8_put(o, n, 0x644); utf8_put(o, n, ALEF[(c - AR_LAMALEF) / 2 % 4]); }
        else if (c >= 0x80) {
            for (unsigned cp = 0x621; cp <= 0x64A; cp++)
                if (AR_LETTER[cp - 0x621][1] && c >= AR_LETTER[cp - 0x621][0] &&
                    c < (unsigned)AR_LETTER[cp - 0x621][0] + AR_LETTER[cp - 0x621][1]) { utf8_put(o, n, cp); break; }
        } else utf8_put(o, n, c);
    }
}
static void copy_selection(void) {
    int a, ac, b, bc, last_y = -1;
    sel_range(&a, &ac, &b, &bc);
    size_t n = 0;
    for (int i = a; i <= b; i++) {
        const item_t *it = &TAB.page.items[i];
        if (it->kind != IT_TEXT) continue;
        if (last_y >= 0) utf8_put(clip, &n, it->y != last_y ? '\n' : ' ');
        last_y = it->y;
        if (has_arabic(it)) { glyphs_to_utf8(it->text, it->len, clip, &n); continue; }    // whole word
        int from = i == a ? ac : 0, to = i == b ? bc : it->len;
        for (int k = from; k < to && k < it->len; k++) utf8_put(clip, &n, (unsigned char)it->text[k]);
    }
    clip[n] = 0;
}
static void draw_view(void) {
    const page_t *p = &TAB.page;
    const theme_t *t = theme();
    clamp_scroll();
    lcd_clip(BAR_H, BAR_H + VIEW_H);
    lcd_fill(0, BAR_H, LCD_W, VIEW_H, page_bg(p->bg));
    for (int i = 0; i < p->nitems; i++) {
        const item_t *it = &p->items[i];
        int y = it->y - TAB.scroll + BAR_H;
        if (y + it->h <= BAR_H || y >= BAR_H + VIEW_H) continue;
        int lit = same_link(i, TAB.focus) || same_link(i, hover);
        if (it->kind == IT_RECT) lcd_fill(it->x, y, it->w, it->h, settings.dark ? t->edge : it->fg);
        else if (it->kind == IT_IMG) {
            lcd_blit(it->x, y, it->w, it->h, it->pix);
            if (lit && (it->link >= 0)) lcd_frame(it->x, y, it->w, it->h, t->focus);
        } else if (it->kind == IT_CTRL) draw_ctrl(it, y, i == TAB.focus);
        else {
            if (it->bg >= 0) lcd_fill(it->x, y, it->w, it->h, box_bg((uint16_t)it->bg));
            uint16_t fg = text_fg(it->fg);
            if (it->link >= 0) fg = lit ? t->focus : t->link;
            if (lit && it->link >= 0) lcd_fill(it->x, y, it->w, it->h, t->card);
            int sa, sac, sb, sbc;
            if (sel_live() && (sel_range(&sa, &sac, &sb, &sbc), i >= sa && i <= sb)) {
                int whole = has_arabic(it), from = i == sa && !whole ? sac : 0, to = i == sb && !whole ? sbc : it->len;
                if (to > it->len) to = it->len;
                if (it->len && to > from)
                    lcd_fill(it->x + it->w * from / it->len, y, it->w * (to - from) / it->len, it->h, RGB565(90, 140, 230));
            }
            int up = it->style & ST_ZOOM ? (it->scale > 1 ? it->scale : 0) : 2 * it->scale;         // tight lines
            lcd_text(it->x, y - up, it->text, it->len, fg, it->scale, it->style);
        }
    }
    if (hover >= 0 && hover < p->nitems && p->items[hover].link >= 0) {       // link preview strip
        const char *u = p->links[p->items[hover].link];
        if (!strncmp(u, IMGVIEW_URL, strlen(IMGVIEW_URL))) u = "Open image preview";
        lcd_fill(0, BAR_H + VIEW_H - 12, SB_X, 12, t->card);
        lcd_text(3, BAR_H + VIEW_H - 12, u, 51, t->text, 1, 0);
    }
    int ty, th;
    lcd_fill(SB_X, BAR_H, LCD_W - SB_X, VIEW_H, t->card);
    if (thumb(&ty, &th)) lcd_fill(SB_X + 1, ty, LCD_W - SB_X - 2, th, sb_grab >= 0 ? t->focus : t->edge);
}

// ---------- chrome ----------
static void draw_tabs(void) {
    const theme_t *t = theme();
    lcd_clip(0, TAB_H);
    lcd_fill(0, 0, LCD_W, TAB_H, t->card);
    for (int i = 0; i < TAB_MAX; i++) {
        int x = i * 66;
        if (!tabs[i].used) continue;
        lcd_fill(x + 1, 1, 64, TAB_H - 1, i == active ? page_bg(0xFFFF) : t->edge);
        char num[2] = { (char)('1' + i), 0 };
        lcd_text(x + 4, 1, num, 1, i == active || pend[i].on ? t->focus : t->text, 1, ST_BOLD);
        const char *title = pend[i].on ? "Loading" : tabs[i].page.title[0] ? tabs[i].page.title : "New tab";
        char shown[64];
        text_visual(title, shown, sizeof(shown));
        lcd_text(x + 13, 1, shown, 7, t->text, 1, 0);
        lcd_text(x + 56, 1, "x", 1, t->text, 1, 0);
    }
    lcd_fill(264, 1, 32, TAB_H - 1, t->focus);
    lcd_text(265, 1, "Radio", 5, 0, 1, ST_BOLD);
    lcd_text(304, 1, "+", 1, t->text, 1, ST_BOLD);
}

// 9x9 one-bit icons, bit 8 = left pixel
enum { IC_BACK, IC_FWD, IC_RELOAD, IC_STOP, IC_STAR, IC_CLOCK, IC_GEAR, IC_KBD };
static const uint16_t ICONS[][9] = {
    { 0x010, 0x030, 0x070, 0x0FF, 0x1FF, 0x0FF, 0x070, 0x030, 0x010 },
    { 0x010, 0x018, 0x01C, 0x1FE, 0x1FF, 0x1FE, 0x01C, 0x018, 0x010 },
    { 0x07D, 0x083, 0x107, 0x100, 0x100, 0x100, 0x101, 0x082, 0x07C },
    { 0x183, 0x0C6, 0x06C, 0x038, 0x010, 0x038, 0x06C, 0x0C6, 0x183 },
    { 0x010, 0x038, 0x038, 0x1FF, 0x0FE, 0x07C, 0x0EE, 0x0C6, 0x082 },
    { 0x07C, 0x082, 0x111, 0x111, 0x11D, 0x101, 0x101, 0x082, 0x07C },
    { 0x010, 0x0BA, 0x07C, 0x0EE, 0x1C7, 0x0EE, 0x07C, 0x0BA, 0x010 },
    { 0x000, 0x1FF, 0x101, 0x155, 0x101, 0x155, 0x101, 0x17D, 0x1FF },
};

static void tool_box(int x, int icon, uint16_t fg) {
    lcd_fill(x, TAB_H + 1, 20, TOOL_H - 2, theme()->edge);
    for (int y = 0; y < 9; y++)
        for (int b = 0; b < 9; b++)
            if (ICONS[icon][y] & (0x100 >> b)) lcd_fill(x + 5 + b, TAB_H + 4 + y, 1, 1, fg);
}

static int bar_from;                        // first shown glyph while editing
static void draw_bar(void) {
    const theme_t *t = theme();
    int loading = pend[active].on;
    lcd_clip(TAB_H, BAR_H);
    lcd_fill(0, TAB_H, LCD_W, TOOL_H, t->card);
    tool_box(1, IC_BACK, TAB.pos > 0 ? t->text : t->card);
    tool_box(22, IC_FWD, TAB.pos + 1 < TAB.n ? t->text : t->card);
    tool_box(43, loading ? IC_STOP : IC_RELOAD, loading ? t->focus : t->text);
    lcd_fill(65, TAB_H + 1, 167, TOOL_H - 2, page_bg(0xFFFF));
    lcd_frame(65, TAB_H + 1, 167, TOOL_H - 2, editing_bar ? t->focus : t->edge);
    char load[64];
    static char shown[URL_MAX], head[URL_MAX];
    int images = settings.engine >= 4 && settings.engine < ENGINE_YOUTUBE;
    const char *url = TAB.url[0] && strncmp(TAB.url, "about:", 6) ? TAB.url : images ? "Search images or URL" : "Search or URL";
    const char *s = editing_bar ? bar : status[0] ? status : url;
    if (!editing_bar && loading) {
        const char *h = strstr(pend[active].url, "://");
        snprintf(load, sizeof(load), "Loading %.50s", h ? h + 3 : pend[active].url);
        s = load;
    }
    text_visual(s, shown, sizeof(shown));                // Arabic: shaped and in screen order
    int room = editing_bar ? 22 : 23, len = (int)strlen(shown), caret = 0;
    bar_from = 0;
    if (editing_bar) {
        char keep = bar[bar_c];
        bar[bar_c] = 0;
        text_visual(bar, head, sizeof(head));
        bar[bar_c] = keep;
        caret = (int)strlen(head);
        if ((unsigned char)bar[0] >= 0xD8 && (unsigned char)bar[0] <= 0xDB) caret = len > caret ? len - caret : 0;
        if (caret > room - 1) bar_from = caret - room + 1;
        if (bar_all) lcd_fill(68, TAB_H + 3, (len < room ? len : room) * 6, 12, t->focus);
    }
    lcd_text(68, TAB_H + 3, shown + (bar_from < len ? bar_from : len), room, editing_bar || !loading ? t->text : t->focus, 1, 0);
    if (editing_bar) {
        lcd_fill(68 + (caret - bar_from) * 6, TAB_H + 4, 1, 10, t->focus);
        lcd_text(204, TAB_H + 3, "x", 1, t->focus, 1, ST_BOLD);             // clear
    }
    lcd_fill(214, TAB_H + 3, 16, TOOL_H - 6, images ? t->focus : t->edge);      // web / image switcher
    lcd_text(219, TAB_H + 3, images ? "I" : "W", 1, images ? 0 : t->text, 1, ST_BOLD);
    tool_box(234, IC_KBD, vk_open ? t->focus : t->text);
    tool_box(256, IC_STAR, bookmark_has(TAB.url) ? t->focus : t->text);
    tool_box(278, IC_CLOCK, t->text);
    tool_box(299, IC_GEAR, popover ? t->focus : t->text);
    if (proxy_on) lcd_fill(230, TAB_H + 2, 2, 2, t->focus);
}

// Settings popover
enum { P_BRIGHT, P_THEME, P_SEARCH, P_ZOOM, P_VOL, P_PLAY, P_DIAG, P_WIFI, P_NEXT, P_SAVE, P_SEARX, P_RESOLVER, P_MARKS, P_OFF, P_SETUP, P_EXIT, POP_ROWS };
static const char *const ZOOM_NAME[ZOOM_STEPS] = { "0.5x", "1.0x", "1.5x", "2.0x", "2.5x" };
#define POP_X 116
#define POP_W 202
#define ROW_H 12
#define POP_H (POP_ROWS * ROW_H + 16)

static void draw_popover(void) {
    const theme_t *t = theme();
    lcd_clip(BAR_H, LCD_H);
    lcd_fill(POP_X, BAR_H, POP_W, POP_H, t->card);
    lcd_frame(POP_X, BAR_H, POP_W, POP_H, t->edge);
    char rows[POP_ROWS][34];
    snprintf(rows[P_BRIGHT], 34, "Brightness  [-] %3d%% [+]", settings.brightness);
    snprintf(rows[P_THEME], 34, "Theme: %s", settings.dark ? "Dark" : "Light");
    snprintf(rows[P_SEARCH], 34, "Search: %s", ENGINE_NAME[settings.engine]);
    snprintf(rows[P_ZOOM], 34, "Text zoom: %s  (Ctrl -/=)", ZOOM_NAME[settings.zoom]);
    snprintf(rows[P_VOL], 34, "Volume      [-] %3d%% [+]", settings.volume);
    snprintf(rows[P_PLAY], 34, "[Play/Pause]      [Stop/Beep]");
    au_status_t now;
    audio_status(&now);
    if (now.state == AU_PLAYING && now.song[0]) snprintf(rows[P_DIAG], 34, "%.33s", now.song);   // StreamTitle
    else ps2_diag(rows[P_DIAG], 34);
    snprintf(rows[P_RESOLVER], 34, "YT resolver: %.18s", settings.resolver[0] ? settings.resolver : "off");
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) snprintf(rows[P_WIFI], 34, "Wi-Fi: %.14s (%d dBm)", ssid_label((char *)ap.ssid), ap.rssi);
    else snprintf(rows[P_WIFI], 34, "Wi-Fi: not connected");
    snprintf(rows[P_NEXT], 34, "Next Wi-Fi");
    snprintf(rows[P_SAVE], 34, "Save page offline");
    const char *host = strstr(settings.searx, "://");
    snprintf(rows[P_SEARX], 34, "SearXNG: %.22s", host ? host + 3 : settings.searx);
    snprintf(rows[P_MARKS], 34, "Reset default bookmarks");
    snprintf(rows[P_OFF], 34, "Screen off (F9)");
    snprintf(rows[P_SETUP], 34, "Wi-Fi Setup (F2)");
    snprintf(rows[P_EXIT], 34, "Exit to Boot Menu (F12)");
    for (int i = 0; i < POP_ROWS; i++) {
        int y = BAR_H + 2 + i * ROW_H;
        if (i == pop_sel) lcd_fill(POP_X + 2, y, POP_W - 4, ROW_H - 1, t->edge);
        lcd_text(POP_X + 8, y + 1, rows[i], 32, t->text, 1, 0);
    }
    lcd_text(POP_X + 8, BAR_H + POP_H - 13, storage_ready() ? "SD: saving" : "SD: none (RAM only)", 24,
             t->focus, 1, 0);
    draw_tick(POP_X + POP_W - 30, BAR_H + POP_H - 13);
}

enum { M_NEWTAB, M_OPEN, M_IMAGE, M_COPY, M_RELOAD, M_BACK, M_SAVEPAGE, M_COPYSEL, M_PASTE };
static const char *const MENU_NAME[] = { "Open in new tab", "Open", "Download image", "Copy link", "Reload", "Back", "Save page", "Copy", "Paste" };
static int menu_rows[9], menu_n;
static char menu_img[URL_MAX];
#define MENU_W 100
#define MENU_H (menu_n * 14 + 2)
static void draw_menu(void) {
    const theme_t *t = theme();
    lcd_clip(BAR_H, LCD_H);
    lcd_fill(menu_x, menu_y, MENU_W, MENU_H, t->card);
    lcd_frame(menu_x, menu_y, MENU_W, MENU_H, t->edge);
    for (int i = 0; i < menu_n; i++) lcd_text(menu_x + 4, menu_y + 2 + i * 14, MENU_NAME[menu_rows[i]], 16, t->text, 1, 0);
}

static void redraw(void) {
    int d = dirty;
    dirty = 0;
    if (d & D_TABS) { draw_tabs(); lcd_flush_rect(0, 0, LCD_W, TAB_H); }
    if (d & D_BAR) { draw_bar(); lcd_flush_rect(0, TAB_H, LCD_W, TOOL_H); }
    if (d & D_VIEW) {
        draw_view();
        if (spec_on) spectrum_draw(BAR_H + VIEW_H);
        lcd_clip(BAR_H, LCD_H);
        if (popover) draw_popover();
        if (menu_open) draw_menu();
        if (vk_open) { lcd_clip(VK_Y, LCD_H); vk_draw(); }
        lcd_flush_rect(0, BAR_H, LCD_W, LCD_H - BAR_H);
    }
    lcd_clip(0, LCD_H);                 // the flushes include the pointer: no separate pointer update
}

// Redraws only the items whose highlight changes as the pointer moves over links
static void update_hover(void) {
    int h = -1;
    if (my >= BAR_H && my < BAR_H + VIEW_H && !popover && !menu_open) {
        for (int i = TAB.page.nitems - 1; i >= 0; i--) {
            const item_t *it = &TAB.page.items[i];
            int y = it->y - TAB.scroll + BAR_H;
            if (it->link >= 0 && mx >= it->x && mx < it->x + it->w && my >= y && my < y + it->h) { h = i; break; }
        }
    }
    if (h == hover) return;
    int old = hover;
    hover = h;
    if (dirty & D_VIEW) return;
    if (popover || menu_open) { dirty |= D_VIEW; return; }
    draw_view();
    for (int i = 0; i < TAB.page.nitems; i++) {
        if (!same_link(i, old) && !same_link(i, h)) continue;
        const item_t *it = &TAB.page.items[i];
        int y = it->y - TAB.scroll + BAR_H, top = y < BAR_H ? BAR_H : y;
        if (y + it->h > top) lcd_flush_rect(it->x, top, it->w, y + it->h - top);
    }
    lcd_flush_rect(0, BAR_H + VIEW_H - 12, SB_X, 12);        // the link strip appears or goes
    lcd_clip(0, LCD_H);
}

// ---------- internal pages ----------
typedef struct { char *p; size_t n, cap; } text_t;

static void add(text_t *t, const char *s) {
    size_t n = strlen(s);
    if (t->n + n + 1 > t->cap) return;
    memcpy(t->p + t->n, s, n + 1);
    t->n += n;
}

static void add_escaped(text_t *t, const char *s) {
    for (; *s; s++) {
        char one[2] = { *s, 0 };
        add(t, *s == '&' ? "&amp;" : *s == '<' ? "&lt;" : *s == '>' ? "&gt;" :
               *s == '"' ? "&quot;" : *s == '\'' ? "&#39;" : one);
    }
}

static void add_links(text_t *t, const entry_t *e) {
    add(t, "<li><a href=\"");
    add_escaped(t, e->url);
    add(t, "\">");
    add_escaped(t, e->title);
    add(t, "</a></li>");
}

static void add_saved(const char *name, void *ctx) {
    text_t *t = ctx;
    add(t, "<li><a href='" SAVED_URL);
    add(t, name);                               // storage only lists names that are safe here
    add(t, "'>");
    add_escaped(t, name);
    add(t, "</a> <a href='" DELETE_URL);
    add(t, name);
    add(t, "'>[delete]</a></li>");
}

static void add_download(const char *name, void *ctx) {
    char enc[400];
    url_encode(name, enc, sizeof(enc));
    add(ctx, "<li><a href='" AU_URL "file?n=");
    add(ctx, enc);
    add(ctx, "'>");
    add_escaped(ctx, name);
    add(ctx, "</a>");
}

static int build_internal(page_t *p, const char *url) {
    text_t t = { heap_caps_malloc(96 * 1024, MALLOC_CAP_SPIRAM), 0, 96 * 1024 };
    if (!t.p) return 0;
    t.p[0] = 0;
    if (!strcmp(url, "about:history")) {
        add(&t, "<title>History</title><h2>Downloads</h2><p><a href='" AU_URL "cancel'>[Cancel download]</a></p><ul>");
        storage_list_downloads(add_download, &t);
        add(&t, "</ul><h2>Offline pages</h2><ul>");
        if (storage_ready()) storage_list_saved(add_saved, &t);
        else add(&t, "<li>No SD card</li>");
        add(&t, "</ul><h2>History</h2><p><a href='" CLEAR_ACTION "'>[Clear history]</a></p><ul>");
        for (int i = 0; i < history_count(); i++) add_links(&t, history_get(i));
        add(&t, "</ul>");
    } else {
        add(&t, "<title>Start</title><h2>ESP32 Browser</h2><form action='" SEARCH_ACTION "'><input name='q'> "
                "<input type='submit' value='Search'><br><select name='engine'>");
        for (int i = 0; i < ENGINE_COUNT; i++) {
            char opt[64];
            snprintf(opt, sizeof(opt), "<option value='%d'%s>%s</option>", i, i == settings.engine ? " selected" : "", ENGINE_NAME[i]);
            add(&t, opt);
        }
        add(&t, "</select> SafeSearch off for images</form><p><b>Bookmarks</b></p><ul>");
        for (int i = 0; i < bookmark_count(); i++) add_links(&t, bookmark_get(i));
        add(&t, "</ul><hr><p>Ctrl+T/W/Tab tabs, Ctrl+L address, F5 reload, Esc stop, Alt+Left/Right<br>"
                "Ctrl+D bookmark, Ctrl+H history, Ctrl+C/V copy and paste, F2 Wi-Fi, Ctrl+Up/Down brightness, "
                "F9 screen off, F12 menu, Ctrl+-/= text size, Ctrl+Alt+R redraws the screen</p>");
    }
    int ok = page_make(p, t.p, t.n, "https://about.invalid/", 0, NULL);
    free(t.p);
    return ok;
}

// ---------- navigation ----------
static void jump_anchor(const char *frag) {
    int y = frag[0] ? page_anchor_y(&TAB.page, frag) : -1;
    if (y >= 0) { TAB.scroll = y; dirty |= D_VIEW; }
}

static void stop(int i) {
    if (!pend[i].on) return;
    loader_cancel(i);
    pend[i].on = 0;
    dirty |= D_TABS | D_BAR;
}

// Installs a finished page in the current tab; the tab takes ownership of it
static void commit(int ti, page_t *page, const char *url, int nav, int index) {
    tab_t *t = &tabs[ti];
    page_free(&t->page);
    t->page = *page;
    snprintf(t->url, sizeof(t->url), "%s", url);
    if (nav == NAV_PUSH) {
        if (t->n && t->pos == STACK_MAX - 1) {
            memmove(t->stack[0], t->stack[1], (STACK_MAX - 1) * URL_MAX);
            t->pos--;
        }
        t->pos = t->n ? t->pos + 1 : 0;
        t->n = t->pos + 1;
    } else if (nav == NAV_GOTO) t->pos = index;
    snprintf(t->stack[t->pos], URL_MAX, "%s", url);
    t->scroll = 0;
    t->focus = -1;
    if (nav != NAV_RELOAD && strncmp(url, "about:", 6) && strncmp(url, SAVE_URL, strlen(SAVE_URL))) history_add(url, t->page.title);
    if (ti != active) { dirty |= D_TABS; return; }      // a background tab finished
    hover = -1;
    field_k = NULL;
    reveal = 0;
    menu_open = 0;
    sb_grab = -1;
    dirty = D_ALL;
}

static void navigate(const char *url, const char *post, int nav, int index) {
    static char u[URL_MAX];                             // url may point into the page being replaced
    snprintf(u, sizeof(u), "%s", url);
    if (!strncmp(u, SAVE_URL, strlen(SAVE_URL)) && !allow_save) return;     // web pages cannot write to the card
    stop(active);
    status[0] = 0;
    editing_bar = 0;
    editing_searx = 0;
    vk_open = 0;
    dirty |= D_BAR | D_VIEW;
    char frag[40] = "";
    char *hash = strchr(u, '#');
    if (hash) { snprintf(frag, sizeof(frag), "%s", hash + 1); *hash = 0; }
    if (!u[0] || !strncmp(u, "about:", 6)) {
        page_t page;
        if (!u[0]) strcpy(u, "about:home");
        if (build_internal(&page, u)) commit(active, &page, u, nav, index);
        return;
    }
    url_unwrap(u, sizeof(u));
    static char norm[URL_MAX];                          // "https://host" -> "https://host/"
    if (url_resolve(u, u, norm, sizeof(norm))) snprintf(u, sizeof(u), "%s", norm);
    pend[active].on = 1;
    pend[active].nav = nav;
    pend[active].index = index;
    snprintf(pend[active].url, sizeof(pend[active].url), "%s", u);
    snprintf(pend[active].frag, sizeof(pend[active].frag), "%s", frag);
    loader_request(active, u, post, proxy_on && !post && !strstr(u, ".invalid/"));
    if (!loader_busy(active)) { pend[active].on = 0; snprintf(status, sizeof(status), "Error: loader unavailable"); }
    dirty |= D_TABS;
}

static void finish_load(load_result_t *r) {
    int i = r->tab;
    if (!pend[i].on) { if (r->ok) page_free(&r->page); return; }
    pend[i].on = 0;
    dirty |= D_TABS | D_BAR;
    lcd_wake();                                         // re-send panel registers after the Wi-Fi burst
    dirty |= D_VIEW;
    if (!r->ok) {
        if (i == active) snprintf(status, sizeof(status), "Error: %.50s", r->error);
        return;
    }
    commit(i, &r->page, r->url, pend[i].nav, pend[i].index);
    if (i != active) return;
    if (r->status >= 400) snprintf(status, sizeof(status), "HTTP %d", r->status);
    jump_anchor(pend[i].frag);
}

static void go_back(int dir) {
    int to = TAB.pos + dir;
    if (to >= 0 && to < TAB.n) navigate(TAB.stack[to], NULL, NAV_GOTO, to);
}

static void reload(void) { navigate(TAB.url, NULL, NAV_RELOAD, 0); }

static void search(const char *q) {
    static char enc[600], url[URL_MAX];
    url_encode(q, enc, sizeof(enc));
    if (ENGINE_URL[settings.engine]) snprintf(url, sizeof(url), ENGINE_URL[settings.engine], enc);
    else snprintf(url, sizeof(url), "%s/search?q=%s&categories=images&engines=google%%20images,bing%%20images,"
                  "duckduckgo%%20images,qwant%%20images&safesearch=0&format=json", settings.searx, enc);
    navigate(url, NULL, NAV_PUSH, 0);
}

static void go_typed(void) {
    static char url[URL_MAX];
    editing_bar = 0;
    dirty |= D_BAR;
    if (editing_searx) {
        editing_searx = 0;
        vk_open = 0;
        dirty |= D_VIEW;
        size_t n = strlen(bar);
        while (n && bar[n - 1] == '/') bar[--n] = 0;
        if (!n) snprintf(bar, sizeof(bar), "%s", SEARX_DEFAULT);
        int has = strstr(bar, "://") != NULL;
        if (strlen(bar) + (has ? 0 : 8) >= sizeof(settings.searx)) { snprintf(status, sizeof(status), "SearXNG URL too long"); return; }
        snprintf(settings.searx, sizeof(settings.searx), "%s%.119s", has ? "" : "https://", bar);
        storage_save_settings();
        snprintf(status, sizeof(status), "SearXNG URL saved");
        return;
    }
    if (!bar[0]) return;
    if (!strcasecmp(bar, "audio") || !strcasecmp(bar, "radio")) {
        navigate(HUB_URL, NULL, NAV_PUSH, 0);
        return;
    }
    if (!strncmp(bar, "resolver:", 9)) {
        snprintf(settings.resolver, sizeof(settings.resolver), "%.127s", bar + 9);
        storage_save_settings();
        note("Resolver saved");
        return;
    }
    int piped = !strncmp(bar, "piped:", 6);
    if (piped || !strncmp(bar, "invidious:", 10)) {     // empty after the colon = built-in list only
        snprintf(piped ? settings.piped : settings.invid, sizeof(settings.piped), "%.127s", bar + (piped ? 6 : 10));
        storage_save_settings();
        note("Host saved");
        return;
    }
    size_t len = strcspn(bar, "?");
    const char *tail = len >= 4 ? bar + len - 4 : "";
    if (strstr(bar, "://") && (!strncasecmp(tail, ".mp3", 4) || !strncasecmp(tail, ".m4a", 4) ||
                               !strncasecmp(tail, ".wav", 4) || !strncasecmp(tail, ".aac", 4))) {
        static char enc[URL_MAX];
        url_encode(bar, enc, sizeof(enc) - 32);
        snprintf(url, sizeof(url), YT_URL "d?u=%.720s", enc);
        navigate(url, NULL, NAV_PUSH, 0);
        return;
    }
    if (strstr(bar, "://") || !strncmp(bar, "about:", 6)) navigate(bar, NULL, NAV_PUSH, 0);
    else if (strchr(bar, '.') && !strchr(bar, ' ')) {
        snprintf(url, sizeof(url), "https://%.700s", bar);
        navigate(url, NULL, NAV_PUSH, 0);
    } else search(bar);
}

// ---------- tabs ----------
static void switch_tab(int i) {
    audio_stop();
    if (i < 0 || i >= TAB_MAX || !tabs[i].used || i == active) return;
    active = i;          // loads carry on in their own tabs
    menu_open = 0;
    vk_open = 0;
    status[0] = 0;
    editing_bar = 0;
    hover = -1;
    field_k = NULL;
    reveal = 0;
    dirty = D_ALL;
}

static void new_tab(void) {
    int i = 0;
    while (i < TAB_MAX && tabs[i].used) i++;
    if (i == TAB_MAX) { snprintf(status, sizeof(status), "All 4 tabs are open"); dirty |= D_BAR; return; }
    if (!tabs[i].stack) tabs[i].stack = heap_caps_malloc(STACK_MAX * URL_MAX, MALLOC_CAP_SPIRAM);
    if (!tabs[i].stack) return;
    vk_open = 0;
    tabs[i].used = 1;
    tabs[i].n = tabs[i].pos = 0;
    tabs[i].url[0] = 0;
    tabs[i].scroll = 0;
    active = i;
    navigate("about:home", NULL, NAV_PUSH, 0);
    dirty = D_ALL;
}

static void close_tab(int i) {
    audio_stop();
    if (i < 0 || i >= TAB_MAX || !tabs[i].used) return;
    stop(i);
    page_free(&tabs[i].page);
    tabs[i].used = 0;
    int next = -1;
    for (int j = 0; j < TAB_MAX; j++)
        if (tabs[j].used && (next < 0 || j <= i)) next = j;
    if (next < 0) { new_tab(); return; }                // the last tab becomes a fresh start page
    if (i == active) { active = next; status[0] = 0; editing_bar = 0; hover = -1; field_k = NULL; }
    dirty = D_ALL;
}

static void cycle_tab(int dir) {
    for (int k = 1; k < TAB_MAX; k++) {
        int i = (active + dir * k + TAB_MAX * 2) % TAB_MAX;
        if (tabs[i].used) { switch_tab(i); return; }
    }
}

// ---------- forms and links ----------
static void append_pair(char *body, const char *name, const char *value) {
    static char n[256], v[VALUE_MAX * 3 + 1];
    url_encode(name, n, sizeof(n));
    url_encode(value, v, sizeof(v));
    size_t len = strlen(body);
    if (len + strlen(n) + strlen(v) + 3 < BODY_MAX) sprintf(body + len, "%s%s=%s", len ? "&" : "", n, v);
}

static void submit(int form, int button) {
    if (form < 0) return;
    const page_t *p = &TAB.page;
    const form_t *f = &p->forms[form];
    int ours = !strncmp(f->action, SEARCH_ACTION, strlen(SEARCH_ACTION));
    char *body = heap_caps_calloc(1, BODY_MAX, MALLOC_CAP_SPIRAM);
    char *url = heap_caps_malloc(URL_MAX + BODY_MAX, MALLOC_CAP_SPIRAM);
    if (body && url) {
        for (int i = 0; ours && i < p->nctrls; i++) {
            const ctrl_t *k = &p->ctrls[i];
            if (k->form == form && k->type == C_SELECT && k->nopt && !strcmp(k->name, "engine")) {
                int e = atoi(k->opt_val[k->sel]);
                if (e >= 0 && e < ENGINE_COUNT && e != settings.engine) { settings.engine = e; storage_save_settings(); }
            }
        }
        for (int i = 0; i < p->nctrls; i++) {
            ctrl_t *k = &p->ctrls[i];
            if (k->form != form || !k->name[0]) continue;
            if (ours) {
                if (!strcmp(k->name, "q") && k->value[0]) { search(k->value); break; }
                continue;
            }
            if ((k->type == C_CHECKBOX || k->type == C_RADIO) && !k->checked) continue;
            if (k->type == C_SUBMIT && i != button) continue;
            const char *v = k->type == C_SELECT ? (k->nopt ? k->opt_val[k->sel] : "") : k->value;
            append_pair(body, k->name, v);
        }
        if (!ours && f->post) {
            navigate(f->action, body, NAV_PUSH, 0);
        } else if (!ours) {
            snprintf(url, URL_MAX + BODY_MAX, "%.*s?%s", (int)strcspn(f->action, "?"), f->action, body);
            if (strlen(url) < URL_MAX) navigate(url, NULL, NAV_PUSH, 0);
        }
    }
    free(body);
    free(url);
}

// The image URL carried by the preview page that is showing
static int preview_image(char *out, size_t n) {
    const char *p = strncmp(TAB.url, IMGVIEW_URL, strlen(IMGVIEW_URL)) ? NULL : strstr(TAB.url, "?i=");
    if (!p) return 0;
    size_t len = 0;
    for (p += 3; *p && *p != '&' && len + 1 < n; p++) {
        unsigned v;
        if (*p == '%' && sscanf(p + 1, "%2x", &v) == 1) { out[len++] = (char)v; p += 2; }
        else out[len++] = *p == '+' ? ' ' : *p;
    }
    out[len] = 0;
    return 1;
}

static void save_offline(void) {
    const page_t *p = &TAB.page;
    int ok = p->raw && storage_save_page(p->title, TAB.url, p->raw_plain, p->raw, p->raw_len);
    snprintf(status, sizeof(status), "%s", ok ? "Saved offline (see History)" : !storage_ready() ? "No SD card" : "Cannot save this page");
    dirty |= D_BAR;
}

static void unescape(const char *s, char *out, size_t n) {
    size_t len = 0;
    for (; *s && *s != '&' && len + 1 < n; s++) {
        if (*s == '%' && s[1] && s[2]) {
            char h[3] = { s[1], s[2], 0 };
            out[len++] = (char)strtol(h, NULL, 16);
            s += 2;
        } else out[len++] = *s == '+' ? ' ' : *s;
    }
    out[len] = 0;
}

// [Stream] / [Save to SD] / a file in Downloads
static void audio_action(const char *a) {
    static char src[DL_URL_MAX], title[96], name[256];
    const char *ext = "mp3";
    const char *ref = NULL;
    int save = !strncmp(a, "save?", 5);
    if (!strcmp(a, "cancel")) { download_cancel(); return; }
    if (!strncmp(a, "fav?n=", 6) || !strncmp(a, "unfav?n=", 8)) {
        int keep = a[0] == 'f';
        int ok = hub_favorite((unsigned)strtoul(strchr(a, '=') + 1, NULL, 10), keep);
        note(!ok ? "No SD card or old page" : keep ? "Added to favourites" : "Removed");
        if (ok && !keep) reload();
        return;
    }
    if (!strncmp(a, "file?n=", 7)) {
        unescape(a + 7, name, sizeof(name));
        if (strchr(name, '/')) return;
        snprintf(src, sizeof(src), "/sdcard/browser/downloads/%s", name);
        audio_play(src, name, NULL);
        return;
    }
    const char *u = strstr(a, "?u="), *id = strstr(a, "?id="), *n = strstr(a, "&n=");
    if (!strncmp(a, "play?n=", 7) || !strncmp(a, "save?n=", 7)) {       // an Audio Hub item
        if (!hub_item((unsigned)strtoul(a + 7, NULL, 10), src, sizeof(src), title, sizeof(title), &ext)) {
            note("Reload the page");
            return;
        }
    } else if (u) {                                     // a pasted or linked audio URL
        unescape(u + 3, src, sizeof(src));
        const char *slash = strrchr(src, '/'), *dot = strrchr(src, '.');
        snprintf(title, sizeof(title), "%.*s", (int)strcspn(slash ? slash + 1 : src, ".?"), slash ? slash + 1 : src);
        if (dot && !strncasecmp(dot, ".m4a", 4)) ext = "m4a";
        else if (dot && !strncasecmp(dot, ".wav", 4)) ext = "wav";
        else if (dot && !strncasecmp(dot, ".aac", 4)) ext = "aac";
    } else if (id && n) {
        char vid[12];
        snprintf(vid, sizeof(vid), "%.11s", id + 4);
        int got = save ? youtube_download(vid, src, title, sizeof(title), &ext)
                       : youtube_format(vid, atoi(n + 3), src, title, sizeof(title), &ext);
        if (!got) { note("Reload the video page"); return; }
    } else return;
    if (save) note(download_start(src, title, ext, ref) ? "Download started" : "Download busy or no SD");
    else audio_play(src, title, ref);
}

// Status bar: download progress and playback errors
static void audio_tick(void) {
    static int64_t next;
    static dl_state_t was;
    static au_state_t au_was;
    if (esp_timer_get_time() < next) return;
    next = esp_timer_get_time() + 1000000;
    static char yt_url[DL_URL_MAX], yt_title[96];
    if (youtube_autoplay(yt_url, yt_title, sizeof(yt_title)))
        audio_play(yt_url, yt_title, NULL);
    if (youtube_stage()[0]) note(youtube_stage());
    static dl_status_t d;
    static au_status_t a;
    char s[64];
    download_status(&d);
    audio_status(&a);
    if (d.state == DL_RUNNING) { snprintf(s, sizeof(s), "SD %u / %u KB", (unsigned)d.kb, (unsigned)d.total_kb); note(s); }
    else if (was == DL_RUNNING) {
        const char *base = strrchr(d.path, '/');
        snprintf(s, sizeof(s), "%s %.52s", d.state == DL_DONE ? "Saved" : "Download:", d.state == DL_DONE && base ? base + 1 : d.error);
        note(s);
    }
    was = d.state;
    if (a.state != au_was && (a.state == AU_ERROR || a.state == AU_PLAYING || a.state == AU_BUFFERING)) {
        snprintf(s, sizeof(s), "%.60s", a.state == AU_ERROR ? a.info : a.state == AU_PLAYING ? "Playing" : "Buffering");
        note(s);
    }
    au_was = a.state;
    static char song_was[96];
    if (a.state == AU_PLAYING && strcmp(a.song, song_was)) {
        snprintf(song_was, sizeof(song_was), "%s", a.song);
        if (a.song[0]) { snprintf(s, sizeof(s), "%.60s", a.song); note(s); }
    }
}

static void follow(const char *link) {
    static char img[URL_MAX];
    if (link[0] == '#') { jump_anchor(link + 1); return; }
    // Actions work only on the built-in pages that offer them, never on web pages
    if (!strncmp(link, DELETE_URL, strlen(DELETE_URL))) {
        if (!strcmp(TAB.url, "about:history")) { storage_delete_page(link + strlen(DELETE_URL)); reload(); }
        return;
    }
    if (!strncmp(link, AU_URL, strlen(AU_URL))) {         // only our own pages can use these
        if (!strcmp(TAB.url, "about:history") || !strncmp(TAB.url, YT_URL, strlen(YT_URL)) ||
            !strncmp(TAB.url, HUB_URL, strlen(HUB_URL)))
            audio_action(link + strlen(AU_URL));
        return;
    }
    if (!strncmp(link, COPY_URL, strlen(COPY_URL))) {
        if (preview_image(img, sizeof(img))) {
            snprintf(clip, CLIP_MAX, "%s", img);
            snprintf(status, sizeof(status), "Image URL copied");
            dirty |= D_BAR;
        }
        return;
    }
    if (!strncmp(link, SAVE_URL, strlen(SAVE_URL))) {
        const char *q = strstr(TAB.url, "?i=");
        if (q && !strncmp(TAB.url, IMGVIEW_URL, strlen(IMGVIEW_URL))) {
            snprintf(img, sizeof(img), "%s%.*s", SAVE_URL, (int)strcspn(q, "&"), q);
            allow_save = 1;
            navigate(img, NULL, NAV_PUSH, 0);
            allow_save = 0;
        }
        return;
    }
    if (!strncmp(link, CLEAR_ACTION, strlen(CLEAR_ACTION))) {
        if (!strcmp(TAB.url, "about:history")) { history_clear(); reload(); }
        return;
    }
    const char *hash = strchr(link, '#');                   // same page, other section: no reload
    size_t n = hash ? (size_t)(hash - link) : 0;
    if (hash && strlen(TAB.url) == n && !strncmp(link, TAB.url, n)) { jump_anchor(hash + 1); return; }
    navigate(link, NULL, NAV_PUSH, 0);
}

static void activate(int i) {
    page_t *p = &TAB.page;
    if (i < 0 || i >= p->nitems) return;
    item_t *it = &p->items[i];
    TAB.focus = i;
    dirty |= D_VIEW;
    if (it->link >= 0) { follow(p->links[it->link]); return; }
    if (it->ctrl < 0) return;
    ctrl_t *k = &p->ctrls[it->ctrl];
    if (k->type == C_CHECKBOX) k->checked = !k->checked;
    else if (k->type == C_RADIO) {
        for (int j = 0; j < p->nctrls; j++)
            if (p->ctrls[j].type == C_RADIO && p->ctrls[j].form == k->form && !strcmp(p->ctrls[j].name, k->name))
                p->ctrls[j].checked = 0;
        k->checked = 1;
    } else if (k->type == C_SELECT && k->nopt) {
        k->sel = (k->sel + 1) % k->nopt;
        if (!strcmp(TAB.url, "about:home") && !strcmp(k->name, "engine")) {   // applies at once
            settings.engine = k->sel;
            storage_save_settings();
            dirty |= D_BAR;
        }
    }
    else if (k->type == C_SUBMIT) submit(k->form, it->ctrl);
}

static int focusable(int i) {
    const item_t *it = &TAB.page.items[i];
    if (it->ctrl >= 0) return 1;
    return it->link >= 0 && (i == 0 || TAB.page.items[i - 1].link != it->link);
}

static void next_focus(int dir) {
    int i = TAB.focus, count = TAB.page.nitems;
    for (int n = 0; n < count; n++) {
        i += dir;
        if (i >= count) i = 0;
        if (i < 0) i = count - 1;
        if (!focusable(i)) continue;
        TAB.focus = i;
        const item_t *it = &TAB.page.items[i];
        if (it->y < TAB.scroll || it->y + it->h > TAB.scroll + VIEW_H) TAB.scroll = it->y - VIEW_H / 3;
        dirty |= D_VIEW;
        return;
    }
}

static void scroll_by(int d) {
    int old = TAB.scroll;
    TAB.scroll += d;
    clamp_scroll();
    if (TAB.scroll != old) { hover = -1; dirty |= D_VIEW; }
}

// ---------- settings ----------
static void set_brightness(int delta) {
    settings.brightness = lcd_brightness_step(delta);
    storage_save_settings();
    if (popover) dirty |= D_VIEW;
}

static void show_popover(int on) {
    menu_open = 0;
    popover = on;
    pop_sel = 0;
    hover = -1;
    if (on) vk_open = 0;                        // the popover reaches into the keyboard's rows
    dirty |= D_BAR | D_VIEW;
}

static void set_keyboard(int on);

// Joins the next saved network after the current one that answers
static void next_wifi(void) {
    for (int i = 0; i < TAB_MAX; i++) stop(i);
    wifi_load();
    int n = wifi_count(), cur = -1;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
        for (int i = 0; i < n; i++)
            if (!strcmp((char *)ap.ssid, wifi_get(i)->ssid)) cur = i;
    int joined = 0;
    if (!n) snprintf(status, sizeof(status), "No saved networks (F2 adds)");
    else if (n == 1 && cur == 0) snprintf(status, sizeof(status), "Only one saved network");
    else {
        for (int k = 1; k <= n && !joined; k++) {          // k == n retries the current one last
            const wifi_entry_t *w = wifi_get((cur + k) % n);
            message("Connecting...", ssid_label(w->ssid));
            joined = net_connect(w->ssid, w->pass);
            esp_wifi_set_max_tx_power(WIFI_TX_POWER);
            if (joined) snprintf(status, sizeof(status), "Wi-Fi: %.32s", ssid_label(w->ssid));
        }
        if (!joined) snprintf(status, sizeof(status), "No saved network answered");
        lcd_wake();                             // no reset, so no black flash
    }
    reset_buttons();
    dirty = D_ALL;
}

static void cycle_engine(int dir) {
    settings.engine = (settings.engine + (dir < 0 ? ENGINE_COUNT - 1 : 1)) % ENGINE_COUNT;
    storage_save_settings();
    for (int t = 0; t < TAB_MAX; t++) {          // keep open Start pages' selector in step
        if (!tabs[t].used || strcmp(tabs[t].url, "about:home")) continue;
        for (int i = 0; i < tabs[t].page.nctrls; i++) {
            ctrl_t *k = &tabs[t].page.ctrls[i];
            if (k->type == C_SELECT && settings.engine < k->nopt) k->sel = settings.engine;
        }
    }
    dirty |= D_BAR | D_VIEW;
}

// Lays the page out again at the new size; a form result or a save is not repeated
static void set_zoom(int step) {
    step = step < 0 ? 0 : step >= ZOOM_STEPS ? ZOOM_STEPS - 1 : step;
    if (step != settings.zoom) {
        settings.zoom = step;
        page_zoom = step + 1;
        storage_save_settings();
        if ((!pend[active].on || pend[active].nav == NAV_RELOAD) && strncmp(TAB.url, SAVE_URL, strlen(SAVE_URL))) reload();
    }
    if (popover) dirty |= D_VIEW;
    else { snprintf(status, sizeof(status), "Text zoom %s", ZOOM_NAME[step]); dirty |= D_BAR; }
}

static void reset_bookmarks(void) {
    show_popover(0);
    int saved = bookmark_reset();
    if (!strcmp(TAB.url, "about:home")) reload();
    snprintf(status, sizeof(status), "%s", saved ? "Bookmarks reset (old: .bak)" : "Reset in RAM (no SD)");
    dirty |= D_BAR;
}

static void pop_action(int row, int dir) {
    switch (row) {
        case P_BRIGHT: set_brightness(dir * 10); return;
        case P_THEME: settings.dark = !settings.dark; dirty = D_ALL; break;
        case P_SEARCH: cycle_engine(dir); return;
        case P_ZOOM: set_zoom((settings.zoom + (dir < 0 ? ZOOM_STEPS - 1 : 1)) % ZOOM_STEPS); return;   // cycles
        case P_VOL:
            settings.volume += dir * 10;
            settings.volume = settings.volume < 0 ? 0 : settings.volume > 100 ? 100 : settings.volume;
            audio_set_volume(settings.volume);
            break;
        case P_PLAY: {
            au_status_t a;
            audio_status(&a);
            if (dir < 0) audio_pause_toggle();
            else if (a.state == AU_STOPPED || a.state == AU_ERROR) audio_test_tone();
            else audio_stop();
            return;
        }
        case P_NEXT: show_popover(0); next_wifi(); return;
        case P_SAVE: show_popover(0); save_offline(); return;
        case P_SEARX:
            show_popover(0);
            editing_bar = 1;
            editing_searx = 1;
            snprintf(bar, sizeof(bar), "%s", settings.searx);
            bar_c = strlen(bar);
            set_keyboard(1);
            return;
        case P_RESOLVER:
            show_popover(0);
            editing_bar = 1;
            editing_searx = 0;
            snprintf(bar, sizeof(bar), "resolver:%s", settings.resolver);
            bar_c = strlen(bar);
            set_keyboard(1);
            return;
        case P_MARKS: reset_bookmarks(); return;
        case P_OFF: show_popover(0); lcd_blank(1); return;
        case P_SETUP: show_popover(0); wifi_menu(); return;
        case P_EXIT: exit_to_menu(); return;
        default: return;
    }
    storage_save_settings();
}

static void toggle_bookmark(void) {
    if (!strncmp(TAB.url, "about:", 6)) return;
    bookmark_toggle(TAB.url, TAB.page.title);
    dirty |= D_BAR;
}

// ---------- input ----------
static void focus_bar(void) {
    show_popover(0);
    if (!editing_bar) {                                  // keep the address so it can be edited
        snprintf(bar, sizeof(bar), "%s", strncmp(TAB.url, "about:", 6) ? TAB.url : "");
        bar_c = strlen(bar);
        bar_all = 0;
    }
    editing_bar = 1;
    editing_searx = 0;
    dirty |= D_BAR;
}

// The focused text control, or NULL
static ctrl_t *text_field(void) {
    page_t *p = &TAB.page;
    int f = TAB.focus;
    if (f < 0 || f >= p->nitems || p->items[f].ctrl < 0) return NULL;
    ctrl_t *k = &p->ctrls[p->items[f].ctrl];
    return k->type == C_TEXT || k->type == C_PASSWORD || k->type == C_TEXTAREA ? k : NULL;
}

static void copy(void) {
    if (sel_live() && !editing_bar) { copy_selection(); return; }
    const ctrl_t *k = text_field();
    const char *s = TAB.url;
    if (editing_bar && bar[0]) s = bar;
    else if (k) s = k->type == C_PASSWORD ? NULL : k->value;
    else if (TAB.focus >= 0 && TAB.focus < TAB.page.nitems && TAB.page.items[TAB.focus].link >= 0)
        s = TAB.page.links[TAB.page.items[TAB.focus].link];
    if (s) snprintf(clip, CLIP_MAX, "%s", s);
}

static void paste(void) {
    if (insert_text(clip)) return;
}

static void on_key(const ps2_event_t *e);
// UTF-8 into the URL bar or the focused text field
static int insert_text(const char *s) {
    ctrl_t *k = text_field();
    if (editing_bar) {
        if (bar_all) { bar[0] = 0; bar_c = 0; bar_all = 0; }
        insert_utf8(bar, sizeof(bar), &bar_c, s);
    } else if (k) { sync_caret(k); insert_utf8(k->value, VALUE_MAX, &field_c, s); }
    else return 0;
    dirty |= D_BAR | D_VIEW;
    return 1;
}
static void on_key(const ps2_event_t *e) {
    int ctrl = e->mods & PS2_MOD_CTRL, back_tab = (e->mods & PS2_MOD_SHIFT) != 0;
    if (status[0]) { status[0] = 0; dirty |= D_BAR; }
    if (e->hid == 0x45) exit_to_menu();                                   // F12
    if (repaint_key(e)) { repaint(); return; }                            // Ctrl+Alt+R
    if (e->hid == 0x42) { lcd_blank(1); return; }                         // F9
    if (ctrl && (e->hid == 0x52 || e->hid == 0x51)) { set_brightness(e->hid == 0x52 ? 10 : -10); return; }
    if (ctrl && (e->hid == 0x2D || e->hid == 0x56)) { set_zoom(settings.zoom - 1); return; }      // Ctrl+-
    if (ctrl && (e->hid == 0x2E || e->hid == 0x57)) { set_zoom(settings.zoom + 1); return; }      // Ctrl+=
    if (ctrl && e->hid == 0x17) { show_popover(0); new_tab(); return; }   // Ctrl+T
    if (ctrl && e->hid == 0x1A) { show_popover(0); close_tab(active); return; }   // Ctrl+W
    if (ctrl && e->hid == 0x2B) { show_popover(0); cycle_tab(back_tab ? -1 : 1); return; }
    if (menu_open) { menu_open = 0; dirty |= D_VIEW; if (e->hid == 0x29) return; }
    if (e->hid == 0x3B) { show_popover(0); wifi_menu(); return; }          // F2
    if (popover) {
        if (e->hid == 0x29) show_popover(0);
        else if (e->hid == 0x52 && pop_sel > 0) pop_sel--;
        else if (e->hid == 0x51 && pop_sel < POP_ROWS - 1) pop_sel++;
        else if (e->hid == 0x50 && pop_sel <= P_PLAY) pop_action(pop_sel, -1);
        else if (e->hid == 0x4F && pop_sel <= P_PLAY) pop_action(pop_sel, 1);
        else if (e->hid == 0x28 || e->hid == 0x58) pop_action(pop_sel, pop_sel == P_PLAY ? -1 : 1);
        dirty |= D_VIEW;
        return;
    }
    if (e->hid == 0x3E) { reload(); return; }                             // F5
    if (e->hid == 0x3F || (ctrl && e->hid == 0x0F)) { focus_bar(); return; }
    if (ctrl && e->hid == 0x07) { toggle_bookmark(); return; }            // Ctrl+D
    if (ctrl && e->hid == 0x0B) { navigate("about:history", NULL, NAV_PUSH, 0); return; }
    if ((e->mods & PS2_MOD_ALT) && (e->hid == 0x50 || e->hid == 0x4F)) { go_back(e->hid == 0x50 ? -1 : 1); return; }
    if (ctrl && e->hid == 0x06) { copy(); return; }                        // Ctrl+C
    if (ctrl && e->hid == 0x19) { paste(); return; }                       // Ctrl+V
    if (e->hid == 0x29 && vk_open) { vk_open = 0; dirty |= D_BAR | D_VIEW; return; }
    if (e->hid == 0x29 && pend[active].on) { stop(active); return; }
    if (ctrl && e->hid == 0x1B) {                                          // Ctrl+X
        ctrl_t *k = text_field();
        if (editing_bar) { copy(); bar[0] = 0; bar_c = 0; bar_all = 0; }
        else if (k && k->type != C_PASSWORD) { copy(); k->value[0] = 0; field_c = 0; }
        dirty |= D_BAR | D_VIEW;
        return;
    }
    if (ar_mode && e->ch && !(e->mods & (PS2_MOD_CTRL | PS2_MOD_ALT)) && (editing_bar || text_field()))
        for (size_t i = 0; i < sizeof(AR_KEYS) / sizeof(AR_KEYS[0]); i++)
            if (AR_KEYS[i].hid == e->hid && insert_text(e->mods & PS2_MOD_SHIFT ? AR_KEYS[i].s : AR_KEYS[i].n)) return;
    if (editing_bar) {
        dirty |= D_BAR;
        if (ctrl && e->hid == 0x04) { bar_all = 1; return; }               // Ctrl+A
        if (bar_all && (e->hid == 0x2A || e->hid == 0x4C || (e->ch && !ctrl))) {
            bar[0] = 0;
            bar_c = 0;
            bar_all = 0;
            if (!e->ch) return;
        }
        if (e->hid != 0x28) bar_all = 0;
        if (e->hid == 0x28 || e->hid == 0x58) go_typed();
        else if (e->hid == 0x29) editing_bar = 0;
        else if (e->hid == 0x2B) { editing_bar = 0; next_focus(back_tab ? -1 : 1); }
        else line_edit(bar, sizeof(bar), &bar_c, e);
        return;
    }
    if (e->hid == 0x2B) { next_focus(back_tab ? -1 : 1); return; }

    page_t *p = &TAB.page;
    int f = TAB.focus;
    ctrl_t *k = f >= 0 && f < p->nitems && p->items[f].ctrl >= 0 ? &p->ctrls[p->items[f].ctrl] : NULL;
    if (k && (k->type == C_TEXT || k->type == C_PASSWORD || k->type == C_TEXTAREA)) {
        dirty |= D_VIEW;
        if (e->hid == 0x28 || e->hid == 0x58) { submit(k->form, -1); return; }
        if (e->hid == 0x29) { TAB.focus = -1; return; }
        if (e->hid == 0x3A && k->type == C_PASSWORD) { reveal = !reveal; return; }
        sync_caret(k);
        if (line_edit(k->value, VALUE_MAX, &field_c, e)) return;
    }
    switch (e->hid) {
        case 0x3A: navigate("about:home", NULL, NAV_PUSH, 0); break;      // F1
        case 0x3D: if (CONFIG_BROWSER_PROXY_PREFIX[0]) { proxy_on = !proxy_on; dirty |= D_BAR; } break;   // F4
        case 0x28: case 0x58: activate(TAB.focus); break;
        case 0x2A: go_back(-1); break;
        case 0x29: audio_stop(); download_cancel(); TAB.focus = -1; dirty |= D_VIEW; break;
        case 0x52: scroll_by(-24); break;
        case 0x51: scroll_by(24); break;
        case 0x4B: scroll_by(-(VIEW_H - 24)); break;
        case 0x4E: case 0x2C: scroll_by(VIEW_H - 24); break;
        case 0x4A: scroll_by(-TAB.scroll); break;
        case 0x4D: scroll_by(TAB.page.height); break;
        default: break;
    }
}

static void set_keyboard(int on) {
    vk_open = on;
    vk_shift = 0;
    clamp_scroll();
    const ctrl_t *k = text_field();
    if (on && k && !editing_bar) {                      // keep the field above the keyboard
        const item_t *it = &TAB.page.items[TAB.focus];
        if (it->y - TAB.scroll + it->h > VIEW_H) TAB.scroll = it->y - VIEW_H / 2;
    }
    dirty |= D_BAR | D_VIEW;
}

// Right button held at least 30 ms
static void open_menu(void) {
    menu_link[0] = menu_img[0] = 0;
    if (!popover && hit(64, TAB_H, 148, TOOL_H)) {       // the address bar
        menu_n = 0;
        menu_rows[menu_n++] = M_COPYSEL;
        menu_rows[menu_n++] = M_PASTE;
        menu_x = mx;
        menu_y = BAR_H;
        menu_open = 1;
        dirty |= D_VIEW;
        return;
    }
    if (my < BAR_H || my >= BAR_H + VIEW_H || popover) return;
    for (int i = TAB.page.nitems - 1; i >= 0; i--) {
        const item_t *it = &TAB.page.items[i];
        int y = it->y - TAB.scroll + BAR_H;
        if (mx < it->x || mx >= it->x + it->w || my < y || my >= y + it->h) continue;
        if (it->kind == IT_IMG && it->text && !menu_img[0]) snprintf(menu_img, sizeof(menu_img), "%s", it->text);
        if (it->link >= 0) snprintf(menu_link, sizeof(menu_link), "%s", TAB.page.links[it->link]);
        if (menu_link[0] || menu_img[0]) break;
    }
    // an image that leads to a preview page: download the full picture, not the thumbnail
    const char *full = strncmp(menu_link, IMGVIEW_URL, strlen(IMGVIEW_URL)) ? NULL : strstr(menu_link, "?i=");
    if (menu_img[0] && full) unescape(full + 3, menu_img, sizeof(menu_img));
    // only ordinary pages can be opened elsewhere; buttons of built-in pages cannot
    int page = (!strncmp(menu_link, "http", 4) || !strncmp(menu_link, "about:", 6)) &&
               (!strstr(menu_link, ".invalid/") || !strncmp(menu_link, YT_URL, strlen(YT_URL)) ||
                !strncmp(menu_link, IMGVIEW_URL, strlen(IMGVIEW_URL)) || !strncmp(menu_link, "https://images.invalid/", 23));
    menu_n = 0;
    if (menu_img[0]) menu_rows[menu_n++] = M_IMAGE;
    if (page) menu_rows[menu_n++] = M_NEWTAB;
    if (menu_link[0] && !menu_img[0]) menu_rows[menu_n++] = M_OPEN;
    menu_rows[menu_n++] = M_BACK;
    if (!menu_link[0] && !menu_img[0]) {
        menu_rows[menu_n++] = M_COPY;
        menu_rows[menu_n++] = M_RELOAD;
        menu_rows[menu_n++] = M_SAVEPAGE;
    }
    if (sel_live()) menu_rows[menu_n++] = M_COPYSEL;
    if (editing_bar || text_field()) menu_rows[menu_n++] = M_PASTE;
    menu_x = mx > LCD_W - MENU_W ? LCD_W - MENU_W : mx;
    menu_y = my > BAR_H + VIEW_H - MENU_H ? BAR_H + VIEW_H - MENU_H : my;
    menu_open = 1;
    dirty |= D_VIEW;
}

static void menu_click(void) {
    int row = hit(menu_x, menu_y + 1, MENU_W, menu_n * 14) ? (my - menu_y - 1) / 14 : -1;
    menu_open = 0;
    dirty |= D_VIEW;
    if (row < 0 || row >= menu_n) return;
    switch (menu_rows[row]) {
        case M_NEWTAB: {
            int free_slot = 0;
            for (int i = 0; i < TAB_MAX; i++) free_slot |= !tabs[i].used;
            if (!free_slot) { note("All 4 tabs are open"); return; }
            new_tab();
            navigate(menu_link, NULL, NAV_PUSH, 0);
            dirty = D_ALL;
            return;
        }
        case M_OPEN: follow(menu_link); return;
        case M_IMAGE:
            if (!storage_ready()) note("No SD card");
            else note(download_image(menu_img, strstr(TAB.url, ".invalid/") ? NULL : TAB.url) ? "Saving image..." : "Download busy");
            return;
        case M_COPY: snprintf(clip, CLIP_MAX, "%s", TAB.url); return;
        case M_RELOAD: reload(); return;
        case M_BACK: go_back(-1); return;
        case M_SAVEPAGE: save_offline(); return;
        case M_COPYSEL: copy(); return;
        case M_PASTE: paste(); return;
    }
}

static void click(void) {
    if (status[0]) { status[0] = 0; dirty |= D_BAR; }
    if (menu_open) { menu_click(); return; }
    ps2_event_t key;
    int used = vk_click(&key);
    if (used) {
        if (used == 1) on_key(&key);
        dirty |= D_BAR | D_VIEW;
        return;
    }
    if (popover) {
        if (hit(POP_X, BAR_H + 2, POP_W, POP_ROWS * ROW_H)) {
            pop_sel = (my - BAR_H - 2) / ROW_H;
            dirty |= D_VIEW;
            pop_action(pop_sel, ((pop_sel == P_BRIGHT || pop_sel == P_VOL) && mx < POP_X + 8 + 17 * 6) ||
                                (pop_sel == P_PLAY && mx < POP_X + 8 + 15 * 6) ? -1 : 1);
            return;
        }
        if (mx >= POP_X && my >= BAR_H && my < BAR_H + POP_H) return;
        show_popover(0);
        if (!hit(0, TAB_H, LCD_W, TOOL_H)) return;          // a click outside only closes it
        if (hit(298, TAB_H, 22, TOOL_H)) return;
    }
    if (hit(0, 0, LCD_W, TAB_H)) {
        int i = mx / 66;
        if (mx >= 296) new_tab();
        else if (mx >= 264) navigate(HUB_URL "v2?l=0", NULL, NAV_PUSH, 0);
        else if (i < TAB_MAX && tabs[i].used) { if (mx % 66 >= 52) close_tab(i); else switch_tab(i); }
        return;
    }
    if (hit(0, TAB_H, LCD_W, TOOL_H)) {
        if (hit(0, TAB_H, 21, TOOL_H)) go_back(-1);
        else if (hit(21, TAB_H, 21, TOOL_H)) go_back(1);
        else if (hit(42, TAB_H, 22, TOOL_H)) { if (pend[active].on) stop(active); else reload(); }
        else if (hit(212, TAB_H, 21, TOOL_H)) cycle_engine(1);
        else if (editing_bar && hit(201, TAB_H, 12, TOOL_H)) { bar[0] = 0; bar_c = 0; bar_all = 0; dirty |= D_BAR; }
        else if (hit(64, TAB_H, 148, TOOL_H)) {
            if (editing_bar) {                           // a second click places the caret
                int want = bar_from + (mx - 65) / 6;
                size_t at = 0;
                while (bar[at] && want-- > 0) do at++; while (((unsigned char)bar[at] & 0xC0) == 0x80);
                bar_c = at;
                bar_all = 0;
                dirty |= D_BAR;
            } else focus_bar();
            set_keyboard(1);
        }
        else if (hit(233, TAB_H, 22, TOOL_H)) set_keyboard(!vk_open);
        else if (hit(255, TAB_H, 22, TOOL_H)) toggle_bookmark();
        else if (hit(277, TAB_H, 21, TOOL_H)) navigate("about:history", NULL, NAV_PUSH, 0);
        else if (hit(298, TAB_H, 22, TOOL_H)) show_popover(1);
        return;
    }
    if (press_x >= SB_X) return;                        // the scrollbar acted when the button went down
    if (editing_bar) { editing_bar = 0; dirty |= D_BAR; }
    for (int i = TAB.page.nitems - 1; i >= 0; i--) {
        const item_t *it = &TAB.page.items[i];
        if ((it->link >= 0 || it->ctrl >= 0) && hit(it->x, it->y - TAB.scroll + BAR_H, it->w, it->h)) {
            activate(i);
            if (text_field()) set_keyboard(1);
            return;
        }
    }
    TAB.focus = -1;
    dirty |= D_VIEW;
}

// Scrollbar: drag the thumb, or click the track to page
static void sb_press(void) {
    int y, h;
    if (popover || menu_open || mx < SB_X || my < BAR_H || my >= BAR_H + VIEW_H || !thumb(&y, &h)) return;
    if (my < y) scroll_by(-(VIEW_H - 20));
    else if (my >= y + h) scroll_by(VIEW_H - 20);
    else { sb_grab = my - y; dirty |= D_VIEW; }
}

static void sb_drag(void) {
    int y, h;
    if (!thumb(&y, &h) || VIEW_H <= h) return;
    int top = my - sb_grab - BAR_H;
    top = top < 0 ? 0 : top > VIEW_H - h ? VIEW_H - h : top;
    scroll_by((int)((int64_t)top * view_max() / (VIEW_H - h)) - TAB.scroll);
}

// F2 and Settings: the Wi-Fi screen, then back to the same tabs
static void wifi_menu(void) {
    for (int i = 0; i < TAB_MAX; i++) stop(i);
    reset_buttons();
    wifi_login(1);
    reset_buttons();
    dirty = D_ALL;
}

// Middle click only closes a tab; anywhere else it does nothing
static void middle_click(void) {
    int i = mx / 66;
    if (my < TAB_H && i < TAB_MAX && tabs[i].used) close_tab(i);
}

static void browser_loop(void) {
    static load_result_t result;
    active = 0;
    popover = 0;
    clip = heap_caps_calloc(1, CLIP_MAX, MALLOC_CAP_SPIRAM);
    if (!clip) { ok_or_show("Clipboard memory", ESP_ERR_NO_MEM); exit_to_menu(); }
    new_tab();
    if (!tabs[0].used) { ok_or_show("Tab memory", ESP_ERR_NO_MEM); exit_to_menu(); }
    for (;;) {
        ps2_event_t e;
        int moved = 0;
        while (ps2_poll(&e)) {
            if (lcd_blanked()) {                        // any key or button wakes, and does nothing else
                if (e.type == PS2_EV_KEY) lcd_blank(0);
                else if (e.buttons) { lcd_blank(0); buttons = e.buttons; armed_buttons = 0; }
                continue;
            }
            if (e.type == PS2_EV_KEY) { on_key(&e); continue; }
            int was = buttons;
            int clicked = mouse_event(&e);
            if (e.wheel && !popover) { menu_open = 0; scroll_by(e.wheel * 30); }
            if (!(was & 1) && (buttons & 1)) sb_press();
            if (sb_grab >= 0 && (e.dx || e.dy)) sb_drag();
            if (sb_grab >= 0 && !(buttons & 1)) { sb_grab = -1; dirty |= D_VIEW; }
            // drag over page text selects it; a plain click clears the selection
            static int dragging;
            if (!(was & 1) && (buttons & 1)) dragging = 0;
            if ((buttons & 1) && sb_grab < 0 && !popover && !menu_open && press_x < SB_X &&
                press_y >= BAR_H && press_y < BAR_H + VIEW_H) {
                if (!dragging && (abs(mx - press_x) > 7 || abs(my - press_y) > 8)) {
                    sel.a = sel_at(press_x, press_y, &sel.ac);
                    if (sel.a >= 0) { dragging = 1; sel.items = TAB.page.items; sel.b = sel.a; sel.bc = sel.ac; sel.on = 1; }
                }
                if (dragging) {
                    int ch = 0, at = sel_at(mx, my, &ch);
                    if (at >= 0 && (at != sel.b || ch != sel.bc)) { sel.b = at; sel.bc = ch; }
                    dirty |= D_VIEW;
                }
            }
            if (clicked & 1) {
                if (dragging) dragging = 0;
                else {
                    if (sel.on && !menu_open && my >= BAR_H && !(vk_open && my >= VK_Y)) { sel.on = 0; dirty |= D_VIEW; }
                    click();
                }
            }
            if ((clicked & 2) && esp_timer_get_time() - right_down >= 30000) {   // never an automatic Back
                if (popover) show_popover(0);
                else open_menu();
            }
            if (clicked & 4) middle_click();
            if (e.dx || e.dy) moved = 1;
        }
        boot_button_poll();
        if (hotplug()) { moved = 1; sb_grab = -1; dirty |= D_VIEW; }   // no drag survives an unplug
        if (loader_poll(&result)) finish_load(&result);
        if (moved) move_pointer();          // once, after the queue is drained; later flushes include it
        if (moved) update_hover();
        audio_tick();
        // Arabic keyboard: Alt+Shift together, or Scroll Lock
        static int chord_was, scroll_was;
        int chord = 0, lock = 0;
        for (int i = 0; i < 2; i++) {
            chord |= (ps2_ports[i].mods & (PS2_MOD_ALT | PS2_MOD_SHIFT)) == (PS2_MOD_ALT | PS2_MOD_SHIFT);
            lock |= ps2_ports[i].locks & PS2_LED_SCROLL;
        }
        if ((chord && !chord_was) || lock != scroll_was) {
            ar_mode = !ar_mode;
            note(ar_mode ? "Keyboard: Arabic" : "Keyboard: English");
            if (vk_open) dirty |= D_VIEW;
        }
        chord_was = chord;
        scroll_was = lock;
        // spectrum strip: 20 frames a second, only its own rows are sent to the panel
        static int64_t spec_at;
        if (esp_timer_get_time() >= spec_at) {
            spec_at = esp_timer_get_time() + 50000;
            au_status_t au;
            audio_status(&au);
            int want = (au.state == AU_PLAYING || au.state == AU_PAUSED) && !popover;
            if (want != spec_on) { spec_on = want; clamp_scroll(); dirty |= D_VIEW; }
            if (spec_on && !menu_open && !lcd_blanked()) {
                spectrum_draw(BAR_H + VIEW_H);
                lcd_flush_rect(0, BAR_H + VIEW_H, LCD_W, SPEC_H);
                lcd_clip(0, LCD_H);
            }
        }
        static int64_t diag_at;
        if (popover && esp_timer_get_time() >= diag_at) { diag_at = esp_timer_get_time() + 300000; dirty |= D_VIEW; }
        if (have_mouse != ps2_has(PS2_MOUSE)) { have_mouse = !have_mouse; move_pointer(); }
        if (dirty) redraw();
        if (popover) heartbeat(POP_X + POP_W - 30, BAR_H + POP_H - 13);
        vTaskDelay(LOOP_TICKS);
    }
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
    storage_init();                                  // a missing card just returns
    audio_init();
    audio_set_volume(settings.volume);
    page_zoom = settings.zoom + 1;
    lcd_brightness_step(settings.brightness - lcd_brightness_step(0));
    vTaskDelay(pdMS_TO_TICKS(400));                  // devices need time after power-on
    step(2);
    int a = ps2_init_port(0, PIN_PS2A_DATA, PIN_PS2A_CLK);
    int b = ps2_init_port(1, PIN_PS2B_DATA, PIN_PS2B_CLK);
    have_mouse = a == PS2_MOUSE || b == PS2_MOUSE;   // nothing found is fine: hot-plug continues
    step(3);
    net_init();
    ok_or_show("AP start handler", esp_event_handler_instance_register(
        WIFI_EVENT, WIFI_EVENT_AP_START, on_wifi_start, NULL, NULL));
    ok_or_show("STA start handler", esp_event_handler_instance_register(
        WIFI_EVENT, WIFI_EVENT_STA_START, on_wifi_start, NULL, NULL));
    lcd_recover();
    step(4);
    loader_start();
    wifi_login(0);
    browser_loop();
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
