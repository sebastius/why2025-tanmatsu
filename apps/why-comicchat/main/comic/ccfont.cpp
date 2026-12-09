#include "ccfont.h"
#include <TFT_eSPI.h>
#include <math.h>

static const FontGlyph *glyphOf(const FontDef &f, char c) {
  uint8_t u = (uint8_t)c;
  if (u < f.first || u > f.last) u = '?';
  return &f.glyphs[u - f.first];
}

int fontLineH(uint8_t font) { return FONTS[font].lineH; }

// The glyphs are rasterised CC_SCALE times larger (tools/make_font.py);
// widths are returned in panel units so the comic layout matches the CYD.
int fontWidth(uint8_t font, const char *s, int n) {
  const FontDef &f = FONTS[font];
  uint32_t w = 0;
  for (int i = 0; s[i] && (n < 0 || i < n); i++) w += glyphOf(f, s[i])->adv;
  return (int)ceilf(w / (16.0f * CC_SCALE));
}

// (x, y) in panel units; drawn in device pixels.
void fontDraw(TFT_eSprite &s, uint8_t font, const char *text, int x, int y, uint16_t color, int n) {
  const FontDef &f = FONTS[font];
  const float k = s.scale();
  uint32_t pen = (uint32_t)lroundf(x * k * 16);
  const int y0 = (int)lroundf(y * k);
  for (int i = 0; text[i] && (n < 0 || i < n); i++) {
    const FontGlyph *g = glyphOf(f, text[i]);
    int gx = (int)(pen / 16) + g->dx, gy = y0 + g->dy;
    const uint8_t *bits = f.bits + g->off;
    for (int yy = 0; yy < g->h; yy++)
      for (int xx = 0; xx < g->w; xx++) {
        int k4 = yy * g->w + xx;
        int a = (k4 & 1) ? (bits[k4 >> 1] & 15) : (bits[k4 >> 1] >> 4);
        if (a) s.blendPx(gx + xx, gy + yy, color, a * 17);
      }
    pen += g->adv;
  }
}
