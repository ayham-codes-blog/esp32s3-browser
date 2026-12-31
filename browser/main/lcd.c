// browser/main/lcd.c
#include <string.h>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "board.h"
#include "font.h"
#include "lcd.h"
#include "page.h"

#define LINES 16
#define CUR_W 8
#define CUR_H 11
static spi_device_handle_t spi;
static uint16_t *fb, *line;
static int clip0 = 0, clip1 = LCD_H;
static int cur_x = -1, cur_y = -1;           // pointer position on the panel
static int level = 100, blank, lit;          // backlight percent, user blank, panel ready

static void backlight(void) {
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, lit && !blank ? level * 1023 / 100 : 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void backlight_init(void) {
    const ledc_timer_config_t timer = { .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
                                        .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK };
    ledc_timer_config(&timer);
    const ledc_channel_config_t ch = { .gpio_num = PIN_LCD_BL, .speed_mode = LEDC_LOW_SPEED_MODE,
                                       .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 0 };
    ledc_channel_config(&ch);
}

int lcd_brightness_step(int percent) {
    level += percent;
    level = level < 10 ? 10 : level > 100 ? 100 : level;
    backlight();
    return level;
}

void lcd_blank(int on) { blank = on; backlight(); }
int lcd_blanked(void) { return blank; }

static void tx(int dc, const void *d, int n) {
    spi_transaction_t t = { .length = (size_t)n * 8, .tx_buffer = d };
    gpio_set_level(PIN_LCD_DC, dc);
    spi_device_polling_transmit(spi, &t);
}

static void cmd(uint8_t c, const uint8_t *d, int n) {
    static DMA_ATTR uint8_t buf[16];
    buf[0] = c;
    tx(0, buf, 1);
    if (n) { memcpy(buf, d, n); tx(1, buf, n); }
}

void lcd_init(void) {
    gpio_config_t io = { .pin_bit_mask = (1ULL << PIN_LCD_DC) | (1ULL << PIN_LCD_RST),
                         .mode = GPIO_MODE_OUTPUT };
    gpio_config(&io);
    backlight_init();
    spi_bus_config_t bus = { .mosi_io_num = PIN_LCD_MOSI, .miso_io_num = -1, .sclk_io_num = PIN_LCD_SCK,
                             .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = LCD_W * LINES * 2 };
    spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    spi_device_interface_config_t dev = { .clock_speed_hz = 40 * 1000 * 1000, .mode = 0,
                                          .spics_io_num = -1, .queue_size = 1 };
    spi_bus_add_device(SPI2_HOST, &dev, &spi);
    fb = heap_caps_calloc(LCD_W * LCD_H, 2, MALLOC_CAP_SPIRAM);
    line = heap_caps_malloc(LCD_W * LINES * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);

    lcd_recover();
}

// Safe on a running panel: these only restate the current settings
void lcd_wake(void) {
    cmd(0x11, NULL, 0);                                         // sleep out
    vTaskDelay(pdMS_TO_TICKS(10) + 1);
    cmd(0x3A, (const uint8_t[]){ 0x55 }, 1);                    // RGB565
#if CONFIG_BROWSER_LCD_FLIP
    cmd(0x36, (const uint8_t[]){ 0xE8 }, 1);
#else
    cmd(0x36, (const uint8_t[]){ 0x28 }, 1);                    // landscape, BGR
#endif
    cmd(0x29, NULL, 0);                                         // display on
}

void lcd_recover(void) {
    lit = 0;
    backlight();
    gpio_set_level(PIN_LCD_RST, 0); vTaskDelay(pdMS_TO_TICKS(20) + 1);
    gpio_set_level(PIN_LCD_RST, 1); vTaskDelay(pdMS_TO_TICKS(120) + 1);
    cmd(0x11, NULL, 0); vTaskDelay(pdMS_TO_TICKS(120) + 1);    // sleep out
    lcd_wake();                                                 // format, orientation, display on
    lcd_present(cur_x, cur_y);                                  // framebuffer survives the reset
    lit = 1;
    backlight();
}

void lcd_clip(int y0, int y1) { clip0 = y0 < 0 ? 0 : y0; clip1 = y1 > LCD_H ? LCD_H : y1; }

static inline void px(int x, int y, uint16_t c) {
    if (x >= 0 && x < LCD_W && y >= clip0 && y < clip1) fb[y * LCD_W + x] = c;
}

void lcd_fill(int x, int y, int w, int h, uint16_t c) {
    int x1 = x + w > LCD_W ? LCD_W : x + w, y1 = y + h > clip1 ? clip1 : y + h;
    if (x < 0) x = 0;
    if (y < clip0) y = clip0;
    for (int j = y; j < y1; j++)
        for (int i = x; i < x1; i++) fb[j * LCD_W + i] = c;
}

void lcd_frame(int x, int y, int w, int h, uint16_t c) {
    lcd_fill(x, y, w, 1, c); lcd_fill(x, y + h - 1, w, 1, c);
    lcd_fill(x, y, 1, h, c); lcd_fill(x + w - 1, y, 1, h, c);
}

// One character in a cw x ch cell. hs = size in halves (ch = 6 * hs); hs == 1 is the tiny 0.5x text.
static void glyph(int x, int y, uint8_t c, uint16_t fg, int hs, int style) {
    int cw = text_cw(hs), ch = 6 * hs;
    if (c < 32 || c == 127) c = '?';
    if (hs == 1 && c < 128) {                               // dedicated 3x5 font: still readable
        unsigned bits = FONT3X5[c - 32];
        for (int row = 0; row < 5; row++)
            for (int col = 0; col < 3; col++)
                if (bits & (1u << (14 - row * 3 - col))) {
                    px(x + col, y + row, fg);
                    if (style & ST_BOLD) px(x + col + 1, y + row, fg);
                }
        return;
    }
    const uint8_t *src = c >= 128 ? ARABIC6X12[c - 128] : FONT6X12[c - 32];
    for (int dy = 0; dy < ch; dy++) {
        int row = dy * FONT_H / ch;
        uint8_t bits = src[row];
        if (hs == 1) bits |= src[row + 1];                  // tiny Arabic: merge row pairs
        int slant = (style & ST_ITALIC) && row < 6 && c < 128 ? 1 : 0;
        for (int dx = 0; dx < cw; dx++) {
            int col = dx * FONT_W / cw, end = (dx + 1) * FONT_W / cw;
            unsigned mask = 1u << (FONT_W - 1 - col);
            for (int k = col + 1; k < end; k++) mask |= 1u << (FONT_W - 1 - k);    // shrinking loses no stroke
            if (!(bits & mask)) continue;
            px(x + dx + slant, y + dy, fg);
            if (style & ST_BOLD && c < 128) px(x + dx + slant + 1, y + dy, fg);
        }
    }
}

// Bytes 0x80..0xFF are the Arabic glyph codes from font.h, already shaped and in screen order.
// scale is a whole multiple of 6x12, or with ST_ZOOM a size in halves (page text).
void lcd_text(int x, int y, const char *s, int n, uint16_t fg, int scale, int style) {
    int hs = style & ST_ZOOM ? scale : 2 * scale, cw = text_cw(hs), start = x;
    for (int i = 0; i < n && s[i]; i++, x += cw) glyph(x, y, (uint8_t)s[i], fg, hs, style);
    if (style & ST_UNDERLINE) lcd_fill(start, y + (hs == 1 ? 6 : 11 * hs / 2), x - start, 1, fg);
}

void lcd_blit(int x, int y, int w, int h, const uint16_t *src) {
    for (int j = 0; j < h; j++) {
        if (y + j < clip0 || y + j >= clip1) continue;
        for (int i = 0; i < w; i++) px(x + i, y + j, src[j * w + i]);
    }
}

static uint16_t shown(int x, int y) {                  // framebuffer with the arrow pointer on top
    int dx = x - cur_x, dy = y - cur_y;
    if (cur_x >= 0 && dy >= 0 && dy < CUR_H && dx >= 0 && dx <= (dy < 8 ? dy : 10 - dy))
        return (dx == 0 || dx == dy || dy == 10 || (dy >= 8 && dx == 10 - dy)) ? 0x0000 : 0xFFFF;
    return fb[y * LCD_W + x];
}

void lcd_flush_rect(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (w > LCD_W - x) w = LCD_W - x;
    if (h > LCD_H - y) h = LCD_H - y;
    if (w <= 0 || h <= 0) return;
    int x1 = x + w - 1, y1 = y + h - 1;
    const uint8_t cols[4] = { x >> 8, x & 255, x1 >> 8, x1 & 255 };
    const uint8_t rows[4] = { y >> 8, y & 255, y1 >> 8, y1 & 255 };
    cmd(0x2A, cols, 4);
    cmd(0x2B, rows, 4);
    cmd(0x2C, NULL, 0);
    int n = 0;
    for (int j = y; j <= y1; j++) {
        for (int i = x; i <= x1; i++) line[n++] = __builtin_bswap16(shown(i, j));
        if (n + w > LCD_W * LINES || j == y1) { tx(1, line, n * 2); n = 0; }
    }
}

void lcd_present(int cx, int cy) {
    cur_x = cx;
    cur_y = cy;
    lcd_flush_rect(0, 0, LCD_W, LCD_H);
}

// Re-sends the pointer box, whatever was painted last
static void cursor_refresh(void) { if (cur_x >= 0) lcd_flush_rect(cur_x, cur_y, CUR_W, CUR_H); }

void lcd_cursor(int cx, int cy) {
    if (cx == cur_x && (cx < 0 || cy == cur_y)) { cursor_refresh(); return; }
    int ox = cur_x, oy = cur_y;
    cur_x = cx;                                                 // set first: the old box is restored clean
    cur_y = cy;
    if (ox >= 0) lcd_flush_rect(ox, oy, CUR_W, CUR_H);
    if (cx >= 0) lcd_flush_rect(cx, cy, CUR_W, CUR_H);
}
