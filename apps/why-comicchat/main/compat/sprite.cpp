// TFT_eSprite look-alike: see TFT_eSPI.h. Shapes are drawn from distance functions in
// device pixels, so their edges are anti-aliased at any scale.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include "Arduino.h"
#include "TFT_eSPI.h"
#include "esp_heap_caps.h"

SerialLog Serial;
EspInfo   ESP;

static inline float clamp01(float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }

TFT_eSprite::~TFT_eSprite() { deleteSprite(); }

void *TFT_eSprite::createSprite(int w, int h, float scale) {
    deleteSprite();
    w_ = w;
    h_ = h;
    s_ = scale;
    pw_ = (int)lroundf(w * scale);
    ph_ = (int)lroundf(h * scale);
    buf_ = (uint16_t *)heap_caps_malloc((size_t)pw_ * ph_ * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return buf_;
}

void TFT_eSprite::deleteSprite() {
    free(buf_);
    buf_ = nullptr;
}

void TFT_eSprite::blendPx(int px, int py, uint16_t c, int a) {
    if (px < 0 || py < 0 || px >= pw_ || py >= ph_ || a <= 0) return;
    uint16_t *d = &buf_[py * pw_ + px];
    if (a >= 255) {
        *d = c;
        return;
    }
    uint16_t b = *d;
    int r = ((b >> 11) * (255 - a) + (c >> 11) * a) / 255;
    int g = (((b >> 5) & 63) * (255 - a) + ((c >> 5) & 63) * a) / 255;
    int bl = ((b & 31) * (255 - a) + (c & 31) * a) / 255;
    *d = (uint16_t)((r << 11) | (g << 5) | bl);
}

// coverage(x, y) for the device pixel centre (x + 0.5, y + 0.5) -> 0..1, over the box.
template <class F>
void TFT_eSprite::shade(float x0, float y0, float x1, float y1, uint16_t c, F coverage) {
    int ix0 = std::max(0, (int)floorf(x0)), iy0 = std::max(0, (int)floorf(y0));
    int ix1 = std::min(pw_ - 1, (int)ceilf(x1)), iy1 = std::min(ph_ - 1, (int)ceilf(y1));
    for (int y = iy0; y <= iy1; y++)
        for (int x = ix0; x <= ix1; x++) {
            float a = coverage(x + 0.5f, y + 0.5f);
            if (a > 0) blendPx(x, y, c, (int)(a * 255 + 0.5f));
        }
}

void TFT_eSprite::fillSprite(uint32_t c) {
    for (int i = 0; i < pw_ * ph_; i++) buf_[i] = (uint16_t)c;
}

// Pixel-aligned rectangles cover whole device pixels, so neighbouring panel pixels tile seamlessly.
void TFT_eSprite::fillRect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t c) {
    if (w <= 0 || h <= 0) return;
    int px0 = std::max(0, (int)lroundf(x * s_)), py0 = std::max(0, (int)lroundf(y * s_));
    int px1 = std::min(pw_, (int)lroundf((x + w) * s_)), py1 = std::min(ph_, (int)lroundf((y + h) * s_));
    for (int py = py0; py < py1; py++)
        for (int px = px0; px < px1; px++) buf_[py * pw_ + px] = (uint16_t)c;
}

void TFT_eSprite::drawPixel(int32_t x, int32_t y, uint32_t c) { fillRect(x, y, 1, 1, c); }

uint16_t TFT_eSprite::readPixel(int32_t x, int32_t y) {
    int px = (int)pc((float)x), py = (int)pc((float)y);
    if (px < 0 || py < 0 || px >= pw_ || py >= ph_) return 0;
    return buf_[py * pw_ + px];
}

void TFT_eSprite::drawRect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t c) {
    drawFastHLine(x, y, w, c);
    drawFastHLine(x, y + h - 1, w, c);
    drawFastVLine(x, y, h, c);
    drawFastVLine(x + w - 1, y, h, c);
}

// Capsule from a to b with radius r (device px)
static float segDist(float px, float py, float ax, float ay, float bx, float by) {
    float dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
    float t = l2 > 0 ? clamp01(((px - ax) * dx + (py - ay) * dy) / l2) : 0;
    float qx = ax + t * dx - px, qy = ay + t * dy - py;
    return sqrtf(qx * qx + qy * qy);
}

void TFT_eSprite::drawWideLine(float ax, float ay, float bx, float by, float wd, uint32_t c, uint32_t) {
    float x0 = pc(ax), y0 = pc(ay), x1 = pc(bx), y1 = pc(by), r = std::max(0.6f, wd * s_ / 2);
    shade(std::min(x0, x1) - r - 1, std::min(y0, y1) - r - 1, std::max(x0, x1) + r + 1, std::max(y0, y1) + r + 1,
          (uint16_t)c, [&](float px, float py) { return clamp01(r + 0.5f - segDist(px, py, x0, y0, x1, y1)); });
}

void TFT_eSprite::drawLine(int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t c) {
    drawWideLine((float)x0, (float)y0, (float)x1, (float)y1, 1.0f, c);
}

void TFT_eSprite::fillCircle(int32_t x, int32_t y, int32_t r, uint32_t c) {
    float cx = pc((float)x), cy = pc((float)y), R = (r + 0.5f) * s_;
    shade(cx - R - 1, cy - R - 1, cx + R + 1, cy + R + 1, (uint16_t)c,
          [&](float px, float py) { return clamp01(R + 0.5f - hypotf(px - cx, py - cy)); });
}

void TFT_eSprite::drawCircle(int32_t x, int32_t y, int32_t r, uint32_t c) {
    float cx = pc((float)x), cy = pc((float)y), R = r * s_, h = s_ / 2;
    shade(cx - R - h - 1, cy - R - h - 1, cx + R + h + 1, cy + R + h + 1, (uint16_t)c,
          [&](float px, float py) { return clamp01(h + 0.5f - fabsf(hypotf(px - cx, py - cy) - R)); });
}

// Approximate distance to an ellipse outline (positive outside)
static float ellipseDist(float px, float py, float cx, float cy, float a, float b) {
    float dx = (px - cx) / a, dy = (py - cy) / b;
    float k = sqrtf(dx * dx + dy * dy);
    if (k < 1e-4f) return -std::min(a, b);
    // gradient length of k, to turn the implicit value into pixels
    float gx = dx / (a * k), gy = dy / (b * k);
    return (k - 1) / sqrtf(gx * gx + gy * gy);
}

void TFT_eSprite::fillEllipse(int16_t x, int16_t y, int32_t rx, int32_t ry, uint16_t c) {
    float cx = pc(x), cy = pc(y), a = (rx + 0.5f) * s_, b = (ry + 0.5f) * s_;
    shade(cx - a - 1, cy - b - 1, cx + a + 1, cy + b + 1, c,
          [&](float px, float py) { return clamp01(0.5f - ellipseDist(px, py, cx, cy, a, b)); });
}

void TFT_eSprite::drawEllipse(int16_t x, int16_t y, int32_t rx, int32_t ry, uint16_t c) {
    float cx = pc(x), cy = pc(y), a = std::max(0.5f, rx * s_), b = std::max(0.5f, ry * s_), h = s_ / 2;
    shade(cx - a - h - 1, cy - b - h - 1, cx + a + h + 1, cy + b + h + 1, c,
          [&](float px, float py) { return clamp01(h + 0.5f - fabsf(ellipseDist(px, py, cx, cy, a, b))); });
}

// Signed distance to a rounded box (device px), negative inside
static float roundBoxDist(float px, float py, float cx, float cy, float hw, float hh, float r) {
    float qx = fabsf(px - cx) - (hw - r), qy = fabsf(py - cy) - (hh - r);
    float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
    return sqrtf(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
}

void TFT_eSprite::fillRoundRect(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t c) {
    if (w <= 0 || h <= 0) return;
    float x0 = x * s_, y0 = y * s_, x1 = (x + w) * s_, y1 = (y + h) * s_;
    float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, hw = (x1 - x0) / 2, hh = (y1 - y0) / 2;
    float R = std::min(std::min(hw, hh), (r + 0.5f) * s_);
    shade(x0 - 1, y0 - 1, x1 + 1, y1 + 1, (uint16_t)c,
          [&](float px, float py) { return clamp01(0.5f - roundBoxDist(px, py, cx, cy, hw, hh, R)); });
}

void TFT_eSprite::drawRoundRect(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t c) {
    if (w <= 0 || h <= 0) return;
    // The outline is the outer s_ pixels of the filled shape, like a 1 px TFT outline.
    float x0 = x * s_, y0 = y * s_, x1 = (x + w) * s_, y1 = (y + h) * s_;
    float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, hw = (x1 - x0) / 2, hh = (y1 - y0) / 2;
    float R = std::min(std::min(hw, hh), (r + 0.5f) * s_), t = s_;
    shade(x0 - 1, y0 - 1, x1 + 1, y1 + 1, (uint16_t)c, [&](float px, float py) {
        float d = roundBoxDist(px, py, cx, cy, hw, hh, R);
        return std::min(clamp01(0.5f - d), clamp01(d + t + 0.5f));
    });
}

void TFT_eSprite::fillTriangle(int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t c) {
    float ax = pc(x0), ay = pc(y0), bx = pc(x1), by = pc(y1), cx = pc(x2), cy = pc(y2);
    float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    if (fabsf(area) < 1e-3f) return;
    float sgn = area > 0 ? 1.0f : -1.0f;
    // Grow by half a panel pixel, like TFT_eSPI fills the pixels on the edges too
    float grow = s_ / 2;
    auto edge = [&](float px, float py, float ux, float uy, float vx, float vy) {
        float ex = vx - ux, ey = vy - uy, len = sqrtf(ex * ex + ey * ey);
        return sgn * ((px - ux) * ey - (py - uy) * ex) / -len;  // >0 inside
    };
    shade(std::min({ax, bx, cx}) - grow - 1, std::min({ay, by, cy}) - grow - 1, std::max({ax, bx, cx}) + grow + 1,
          std::max({ay, by, cy}) + grow + 1, (uint16_t)c, [&](float px, float py) {
              float d = std::min({edge(px, py, ax, ay, bx, by), edge(px, py, bx, by, cx, cy), edge(px, py, cx, cy, ax, ay)});
              return clamp01(d + grow + 0.5f);
          });
}
