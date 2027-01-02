// Portable drawing (no ESP-IDF calls): used on the badge and by tools/preview.
#include "gfx.h"
#include <string.h>
#include "font8x16.h"

uint16_t* gfx_fb;

void gfx_clear(uint16_t c) { gfx_fill(0, 0, GFX_W, GFX_H, c); }

void gfx_fill(int x, int y, int w, int h, uint16_t c) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > GFX_W) w = GFX_W - x;
    if (y + h > GFX_H) h = GFX_H - y;
    if (w <= 0 || h <= 0 || !gfx_fb) return;
    for (int j = 0; j < h; j++) {
        uint16_t* row = gfx_fb + (y + j) * GFX_W + x;
        for (int i = 0; i < w; i++) row[i] = c;
    }
}

void gfx_rect(int x, int y, int w, int h, int t, uint16_t c) {
    gfx_fill(x, y, w, t, c);
    gfx_fill(x, y + h - t, w, t, c);
    gfx_fill(x, y, t, h, c);
    gfx_fill(x + w - t, y, t, h, c);
}

int gfx_text_width(const char* s, int scale) { return (int)strlen(s) * FONT_W * scale; }

int gfx_text(int x, int y, const char* s, uint16_t fg, int32_t bg, int scale) {
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '\n') continue;
        if (ch < 32 || ch > 126) ch = '?';
        const uint8_t* g = font8x16[ch - 32];
        if (bg >= 0) gfx_fill(x, y, FONT_W * scale, FONT_H * scale, (uint16_t)bg);
        for (int r = 0; r < FONT_H; r++)
            for (int b = 0; b < FONT_W; b++)
                if (g[r] & (0x80 >> b)) gfx_fill(x + b * scale, y + r * scale, scale, scale, fg);
        x += FONT_W * scale;
    }
    return x;
}
