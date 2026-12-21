// Minimal RGB565 drawing into one 720x720 frame. The drawing functions are portable (desktop preview
// builds them too); gfx_init/gfx_present are the badge-only part (gfx_badge.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define GFX_W 720
#define GFX_H 720

extern uint16_t* gfx_fb;  // GFX_W * GFX_H RGB565, little-endian

bool gfx_init(void);      // badge: BSP display + framebuffer in PSRAM
void gfx_present(void);   // badge: show the frame

static inline uint16_t gfx_565(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
static inline uint16_t gfx_hex(uint32_t rgb) { return gfx_565((uint8_t)(rgb >> 16), (uint8_t)(rgb >> 8), (uint8_t)rgb); }

void gfx_clear(uint16_t c);
void gfx_fill(int x, int y, int w, int h, uint16_t c);
void gfx_rect(int x, int y, int w, int h, int t, uint16_t c);  // outline, thickness t
// Text in the 8x16 font, scaled by s (1, 2, 3). Returns the x after the text. bg < 0: transparent.
int  gfx_text(int x, int y, const char* s, uint16_t fg, int32_t bg, int scale);
int  gfx_text_width(const char* s, int scale);
