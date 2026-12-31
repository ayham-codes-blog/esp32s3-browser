// browser/main/lcd.h
// ILI9341 with a PSRAM framebuffer
#pragma once
#include <stdint.h>
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
#define ST_BOLD      1
#define ST_ITALIC    2
#define ST_UNDERLINE 4
void lcd_init(void);
void lcd_wake(void);        // no flicker: restores a panel that reset itself (white screen)
void lcd_recover(void);     // full panel reset + repaint; dark for about 0.5 s
int lcd_brightness_step(int percent);      // +/-, clamped to 10..100 %; returns the new level
void lcd_blank(int on);                    // backlight off / on; the picture is kept
int lcd_blanked(void);
void lcd_clip(int y0, int y1);
void lcd_fill(int x, int y, int w, int h, uint16_t c);
void lcd_frame(int x, int y, int w, int h, uint16_t c);
void lcd_text(int x, int y, const char *s, int n, uint16_t fg, int scale, int style);
void lcd_blit(int x, int y, int w, int h, const uint16_t *px);
void lcd_present(int cursor_x, int cursor_y);   // whole frame; cursor_x < 0 hides the pointer
void lcd_flush_rect(int x, int y, int w, int h); // part of the frame, pointer included
void lcd_cursor(int cursor_x, int cursor_y);    // moves the pointer, sending only the old and new boxes
