// A TFT_eSprite look-alike for the Comic Chat engine on the WHY2025 badge.
//
// The comic engine (from the CYD port) draws a 156x224 panel in panel units. This
// sprite keeps that coordinate system but renders CC_SCALE times larger into an
// RGB565 buffer, with anti-aliased edges, so lines, balloons and outlines stay sharp
// on the display. width()/height() are in panel units; the art and font code
// that writes pixels directly uses pwidth()/pheight()/scale() and getPointer().
// Pixels are native RGB565 (not byte-swapped like TFT_eSPI sprites).
#pragma once
#include <stdint.h>
#include "Arduino.h"

#include "device.h"  // CC_SCALE: keep in step with SCALES in tools/make_font.py

class TFT_eSPI {};

class TFT_eSprite {
 public:
  explicit TFT_eSprite(TFT_eSPI *tft = nullptr) {}
  ~TFT_eSprite();
  // w x h panel units -> (w * scale) x (h * scale) pixels
  void *createSprite(int w, int h, float scale = CC_SCALE);
  void deleteSprite();

  int width() const { return w_; }
  int height() const { return h_; }
  int pwidth() const { return pw_; }
  int pheight() const { return ph_; }
  float scale() const { return s_; }
  int getColorDepth() const { return 16; }
  void *getPointer() { return buf_; }
  uint16_t *pixels() { return buf_; }

  void fillSprite(uint32_t c);
  void drawPixel(int32_t x, int32_t y, uint32_t c);
  uint16_t readPixel(int32_t x, int32_t y);
  void fillRect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t c);
  void drawRect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t c);
  void drawFastHLine(int32_t x, int32_t y, int32_t w, uint32_t c) { fillRect(x, y, w, 1, c); }
  void drawFastVLine(int32_t x, int32_t y, int32_t h, uint32_t c) { fillRect(x, y, 1, h, c); }
  void drawLine(int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t c);
  void drawWideLine(float ax, float ay, float bx, float by, float wd, uint32_t c, uint32_t bg = 0x00FFFFFF);
  void fillCircle(int32_t x, int32_t y, int32_t r, uint32_t c);
  void drawCircle(int32_t x, int32_t y, int32_t r, uint32_t c);
  void fillEllipse(int16_t x, int16_t y, int32_t rx, int32_t ry, uint16_t c);
  void drawEllipse(int16_t x, int16_t y, int32_t rx, int32_t ry, uint16_t c);
  void fillRoundRect(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t c);
  void drawRoundRect(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t c);
  void fillTriangle(int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t c);

  // Device-pixel helpers
  void blendPx(int px, int py, uint16_t c, int alpha);  // alpha 0..255

 private:
  // Pixel centre of panel coordinate v in device pixels
  float pc(float v) const { return (v + 0.5f) * s_; }
  template <class F>
  void shade(float x0, float y0, float x1, float y1, uint16_t c, F coverage);
  uint16_t *buf_ = nullptr;
  int w_ = 0, h_ = 0, pw_ = 0, ph_ = 0;
  float s_ = 1;
};
