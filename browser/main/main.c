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
static int mx = LCD_W / 2, my = LCD_H / 2, have_mouse;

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

static void reset_view(void) { scroll = 0; focus = -1; editing_bar = 0; dirty = 1; }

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
        int n = (int)strlen(k->value), from = n > room - 1 ? n - room + 1 : 0;
        if (k->type == C_PASSWORD) for (int i = from; i < n; i++) lcd_text(it->x + 3 + (i - from) * 6, y + 1, "*", 1, 0, 1, 0);
        else lcd_text(it->x + 3, y + 1, k->value + from, room, 0, 1, 0);
        if (focused) lcd_fill(it->x + 3 + (n - from) * 6, y + 2, 1, 10, 0);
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
    int n = (int)strlen(s), room = 48;
    int from = editing_bar && n > room - 1 ? n - room + 1 : 0;
    lcd_text(16, 2, s + from, room, fg, 1, 0);
    if (editing_bar) lcd_fill(16 + (n - from) * 6, 3, 1, 10, 0);
    if (proxy_on) lcd_text(310, 2, "P", 1, RGB565(255, 180, 0), 1, ST_BOLD);
    lcd_clip(0, LCD_H);
}

// ---------- input ----------
static void edit_string(char *s, size_t cap, const ps2_event_t *e) {
    size_t n = strlen(s);
    if (e->hid == 0x2A) { if (n) s[n - 1] = 0; }
    else if (e->ch && n + 1 < cap) { s[n] = e->ch; s[n + 1] = 0; }
}

static void on_key(const ps2_event_t *e) {
    dirty = 1;
    status[0] = 0;
    if (e->hid == 0x45) esp_restart();                                    // F12
    if (e->hid == 0x3F || ((e->mods & PS2_MOD_CTRL) && e->hid == 0x0F)) { editing_bar = 1; bar[0] = 0; return; }
    if (editing_bar) {
        if (e->hid == 0x28 || e->hid == 0x58) go_typed();
        else if (e->hid == 0x29) editing_bar = 0;
        else edit_string(bar, sizeof(bar), e);
        return;
    }
    if (e->hid == 0x3A) { nhist = 0; show_home(); return; }               // F1
    if (e->hid == 0x3B && CONFIG_BROWSER_PROXY_PREFIX[0]) { proxy_on = !proxy_on; return; }
    if (e->hid == 0x3E && cur[0]) { static char u[URL_MAX]; strcpy(u, cur); load(u, NULL, 0); return; }
    if ((e->mods & PS2_MOD_ALT) && e->hid == 0x50) { back(); return; }
    if (e->hid == 0x2B) { next_focus((e->mods & PS2_MOD_SHIFT) ? -1 : 1); return; }

    ctrl_t *k = focus >= 0 && page.items[focus].ctrl >= 0 ? &page.ctrls[page.items[focus].ctrl] : NULL;
    if (k && (k->type == C_TEXT || k->type == C_PASSWORD || k->type == C_TEXTAREA)) {
        if (e->hid == 0x28 || e->hid == 0x58) { submit(k->form, -1); return; }
        if (e->hid == 0x29) { focus = -1; return; }
        if (e->ch || e->hid == 0x2A) { edit_string(k->value, VALUE_MAX, e); return; }
    }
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
        else { editing_bar = 1; bar[0] = 0; }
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

// ---------- Wi-Fi login (RAM only) ----------
static void read_line(const char *prompt, char *out, size_t cap, int hide) {
    ps2_event_t e;
    out[0] = 0;
    for (;;) {
        char masked[65];
        size_t n = strlen(out);
        snprintf(masked, sizeof(masked), "%s_", out);
        if (hide) memset(masked, '*', n);
        message(prompt, masked + (n > 50 ? n - 50 : 0));
        for (;;) {
            if (!ps2_poll(&e)) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
            if (e.type == PS2_EV_KEY) break;
        }
        if (e.hid == 0x45) esp_restart();
        if (e.hid == 0x28 || e.hid == 0x58) return;
        edit_string(out, cap, &e);
    }
}

static void wifi_login(void) {
    static char ssids[12][33];
    char ssid[33], pass[64];
    for (;;) {
        message("Scanning Wi-Fi...", "");
        int n = net_scan(ssids, 12), sel = 0, chosen = 0;
        while (!chosen) {
            lcd_fill(0, 0, LCD_W, LCD_H, RGB565(20, 30, 50));
            lcd_text(8, 6, "Wi-Fi: Up/Down, Enter. F5 rescan, N type name", 51, 0xFFFF, 1, ST_BOLD);
            for (int i = 0; i < n; i++) {
                if (i == sel) lcd_fill(4, 26 + i * 16, LCD_W - 8, 15, RGB565(40, 90, 160));
                lcd_text(8, 27 + i * 16, ssids[i], 32, 0xFFFF, 1, 0);
            }
            show();
            ps2_event_t e;
            while (!ps2_poll(&e)) vTaskDelay(pdMS_TO_TICKS(10));
            if (e.type != PS2_EV_KEY) continue;
            if (e.hid == 0x45) esp_restart();
            if (e.hid == 0x52 && sel > 0) sel--;
            if (e.hid == 0x51 && sel < n - 1) sel++;
            if (e.hid == 0x3E) break;
            if (e.hid == 0x11) { read_line("Network name:", ssid, sizeof(ssid), 0); chosen = 1; }
            if ((e.hid == 0x28 || e.hid == 0x58) && n) { snprintf(ssid, sizeof(ssid), "%s", ssids[sel]); chosen = 1; }
        }
        if (!chosen) continue;
        read_line("Password (Enter to connect):", pass, sizeof(pass), 1);
        message("Connecting...", ssid);
        int ok = net_connect(ssid, pass);
        memset(pass, 0, sizeof(pass));
        if (ok) return;
        message("Connection failed", "Try again");
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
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
    if (a != PS2_KEYBOARD && b != PS2_KEYBOARD) {
        message("No PS/2 keyboard found", "Plug one in, then press reset");
        for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
    }

    page.arena.base = heap_caps_malloc(ARENA_SIZE, MALLOC_CAP_SPIRAM);
    page.arena.size = ARENA_SIZE;
    history = heap_caps_malloc(HIST_MAX * URL_MAX, MALLOC_CAP_SPIRAM);
    if (!page.arena.base || !history) { message("PSRAM allocation failed", ""); for (;;) vTaskDelay(1000); }

    net_init();
    wifi_login();
    show_home();

    int buttons = 0;
    for (;;) {
        ps2_event_t e;
        int moved = 0;
        while (ps2_poll(&e)) {
            if (e.type == PS2_EV_KEY) { on_key(&e); continue; }
            have_mouse = 1;
            mx += e.dx;
            my += e.dy;
            mx = mx < 0 ? 0 : mx >= LCD_W ? LCD_W - 1 : mx;
            my = my < 0 ? 0 : my >= LCD_H ? LCD_H - 1 : my;
            if (e.wheel) scroll_by(e.wheel * 36);
            if ((e.buttons & 1) && !(buttons & 1)) click();
            if ((e.buttons & 2) && !(buttons & 2)) back();
            buttons = e.buttons;
            moved = 1;
        }
        if (dirty) { dirty = 0; draw(); show(); }
        else if (moved) show();
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}
