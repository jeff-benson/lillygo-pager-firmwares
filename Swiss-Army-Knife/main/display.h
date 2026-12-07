// Minimal immediate-mode graphics for the pager's 480x222 ST7796 IPS panel.
// No framebuffer (keeps all RAM free for Wi-Fi / Bluetooth / USB); every call
// draws straight to the panel.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define DISP_W 480
#define DISP_H 222

#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

#define COL_BLACK   RGB565(0, 0, 0)
#define COL_WHITE   RGB565(255, 255, 255)
#define COL_GREY    RGB565(120, 120, 120)
#define COL_DKGREY  RGB565(40, 40, 48)
#define COL_ACCENT  RGB565(255, 140, 0)     // swiss-army orange-red
#define COL_RED     RGB565(220, 40, 40)
#define COL_GREEN   RGB565(40, 200, 80)
#define COL_YELLOW  RGB565(240, 210, 40)
#define COL_BLUE    RGB565(60, 140, 255)

esp_err_t display_init(void);
void display_backlight(bool on);

void display_fill(int x, int y, int w, int h, uint16_t color);
void display_clear(uint16_t color);

// Draws text using the built-in 8x8 font scaled by `scale` (glyph = 8*scale px).
// Clips at the right edge. Returns the pixel width drawn.
int display_text(int x, int y, const char *str, uint16_t fg, uint16_t bg, int scale);
int display_text_width(const char *str, int scale);
void display_text_centered(int y, const char *str, uint16_t fg, uint16_t bg, int scale);
