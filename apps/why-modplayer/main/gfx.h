#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "font.h"

#include "device.h"  // GFX_W, GFX_H

// RGB888 (0xRRGGBB) to RGB565
#define RGB(c) ((uint16_t)((((c) >> 8) & 0xF800) | (((c) >> 5) & 0x07E0) | (((c) >> 3) & 0x001F)))

extern uint16_t* gfx_canvas;  // GFX_W * GFX_H, logical (upright) orientation

bool gfx_init(void);
void gfx_present(void);
// Automatic rotation (follows how the badge is held), this app's own switch, kept in NVS; on by default
bool gfx_autorotate(void);
void gfx_set_autorotate(bool on);
// The badge was turned (input event BSP_INPUT_ACTION_TYPE_ROTATION): show the last picture again, turned
void gfx_rotation_event(void);  // rotate the canvas onto the panel

void gfx_fill(int x, int y, int w, int h, uint16_t color);
// Hardware (PPA) fills, much faster than the CPU on the PSRAM canvas: gfx_hw_begin(), the fills, gfx_hw_done(),
// then draw with the CPU.
void gfx_hw_begin(void);
// CRT scanlines over the whole picture, done by the PPA in gfx_present
void gfx_scanlines(bool on);
void gfx_hw_fill(int x, int y, int w, int h, uint32_t rgb888);
void gfx_hw_done(void);
void gfx_rect(int x, int y, int w, int h, int thickness, uint16_t color);
void gfx_line(int x0, int y0, int x1, int y1, int thickness, uint16_t color);
void gfx_circle(int cx, int cy, int r, int thickness, uint16_t color);

// Glyph in a cell: bg < 0 means transparent. Attributes for the terminal.
#define GFX_BOLD      1
#define GFX_UNDERLINE 2
#define GFX_STRIKE    4
void gfx_glyph(int x, int y, const font_t* font, uint32_t codepoint, uint16_t fg, int32_t bg, int attrs);

// UTF-8 text; returns the x after the text. Stops at max_w pixels when max_w > 0.
int  gfx_text(int x, int y, const font_t* font, const char* utf8, uint16_t fg, int32_t bg, int max_w);
int  gfx_text_width(const font_t* font, const char* utf8);
// Decode one UTF-8 codepoint, advancing *s.
uint32_t utf8_next(const char** s);

// The six symbol keys, drawn like the launcher icons. index 0..5 = F1..F6
void gfx_symbol(int index, int cx, int cy, int size);
