// browser/main/lcd.h - ILI9341 with a PSRAM framebuffer
#pragma once
#include <stdint.h>
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
#define ST_BOLD      1
#define ST_ITALIC    2
#define ST_UNDERLINE 4
void lcd_init(void);
void lcd_wake(void);        // no flicker: restores a panel that reset itself (white screen)
void lcd_recover(void);     // full panel reset + repaint; dark for about 0.5 s
void lcd_clip(int y0, int y1);
void lcd_fill(int x, int y, int w, int h, uint16_t c);
void lcd_frame(int x, int y, int w, int h, uint16_t c);
void lcd_text(int x, int y, const char *s, int n, uint16_t fg, int scale, int style);
void lcd_blit(int x, int y, int w, int h, const uint16_t *px);
void lcd_present(int cursor_x, int cursor_y);   // cursor_x < 0 hides the pointer
