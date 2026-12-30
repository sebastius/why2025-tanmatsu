#include "art.h"
#include <math.h>

// Scaling with bilinear filtering on the palette colours, with the
// transparency filtered the same way so the outline blends into the
// backdrop. (Comic Chat used StretchBlt, which at these sizes went blocky.)

static ArtLayer curLayer;
static int rleDecodeRow(const ArtImage &img, uint32_t &pos, uint8_t *row) {
  int x = 0;
  while (x < img.w && pos + 1 < img.len) {
    int n = img.rle[pos];
    uint8_t v = img.rle[pos + 1];
    if (curLayer == LAYER_AURA) v = v ? 1 : 0;           // everything of the figure, in white
    else if (curLayer == LAYER_PART && v == 1) v = 0;    // the halo was drawn already
    memset(row + x, v, min(n, img.w - x));
    x += n;
    pos += 2;
  }
  if (x < img.w) memset(row + x, 0, img.w - x);
  return x;
}

// WHY2025 badge: the sprite holds native RGB565, not byte-swapped pixels.
static inline uint16_t swap16(uint16_t c) { return c; }

// (x0, y0, dw, dh) in device pixels
static void artDrawScaledPx(TFT_eSprite &s, const ArtImage &img, int x0, int y0, int dw, int dh, bool mirror, ArtLayer layer) {
  if (dw <= 0 || dh <= 0 || img.w > 512) return;
  curLayer = layer;
  const int W = img.w, H = img.h, SW = s.pwidth(), SH = s.pheight();
  const int dxFrom = max(0, -x0), dxTo = min(dw, SW - x0);
  const int dyFrom = max(0, -y0), dyTo = min(dh, SH - y0);
  if (dxFrom >= dxTo || dyFrom >= dyTo) return;

  // palette split into channels (5/6/5 bits)
  uint8_t pr[256] = {0}, pg[256] = {0}, pb[256] = {0};
  for (int i = 1; i < 256; i++) {
    uint16_t c = img.pal[i];
    pr[i] = c >> 11; pg[i] = (c >> 5) & 63; pb[i] = c & 31;
    if (i >= 64) break;          // importer keeps palettes <= 64 colours
  }

  // per destination column: left source column and weight of the right one (0..256)
  static int16_t cx[2048];
  static uint16_t cw[2048];
  for (int dx = dxFrom; dx < dxTo && dx < 2048; dx++) {
    int ddx = mirror ? dw - 1 - dx : dx;
    int32_t fx = (int32_t)(((int64_t)(2 * ddx + 1) * W * 256) / (2 * dw)) - 128;   // centre-aligned, 8.8
    if (fx < 0) fx = 0;
    int ix = fx >> 8;
    if (ix >= W - 1) { cx[dx] = W - 1; cw[dx] = 0; }
    else { cx[dx] = ix; cw[dx] = fx & 255; }
  }

  static uint8_t rowA[512], rowB[512];
  uint8_t *ra = rowA, *rb = rowB;
  uint32_t pos = 0;
  int have = -1;                 // source row currently in ra (rb holds have + 1)
  const bool direct = s.getColorDepth() == 16;
  uint16_t *buf = direct ? (uint16_t *)s.getPointer() : nullptr;

  for (int dy = dyFrom; dy < dyTo; dy++) {
    int32_t fy = (int32_t)(((int64_t)(2 * dy + 1) * H * 256) / (2 * dh)) - 128;
    if (fy < 0) fy = 0;
    int iy = fy >> 8, wy = fy & 255;
    if (iy >= H - 1) { iy = H - 1; wy = 0; }
    // advance the two-row window to rows iy, iy+1
    if (have < 0) { rleDecodeRow(img, pos, ra); have = 0; if (H > 1) rleDecodeRow(img, pos, rb); }
    while (have < iy) {
      uint8_t *t = ra; ra = rb; rb = t;
      have++;
      if (have + 1 < H) rleDecodeRow(img, pos, rb); else memcpy(rb, ra, W);
    }
    const int py = y0 + dy;
    uint16_t *line = direct ? buf + py * SW : nullptr;
    for (int dx = dxFrom; dx < dxTo; dx++) {
      int ix = cx[dx], wx = cw[dx];
      int ix1 = wx ? ix + 1 : ix;
      uint8_t a = ra[ix], b = ra[ix1], c = rb[ix], d = rb[ix1];
      if (!(a | b | c | d)) continue;
      uint16_t out;
      const int px = x0 + dx;
      if (!wx && !wy) {                              // exactly on a source pixel
        if (!a) continue;
        out = img.pal[a];
      } else if (a == b && a == c && a == d) {       // interior: no filtering needed
        out = img.pal[a];
      } else {
        int w00 = (256 - wx) * (256 - wy), w10 = wx * (256 - wy), w01 = (256 - wx) * wy, w11 = wx * wy;   // sum 65536
        uint32_t al = 0, r = 0, g = 0, bl = 0;
        if (a) { al += w00; r += w00 * pr[a]; g += w00 * pg[a]; bl += w00 * pb[a]; }
        if (b) { al += w10; r += w10 * pr[b]; g += w10 * pg[b]; bl += w10 * pb[b]; }
        if (c) { al += w01; r += w01 * pr[c]; g += w01 * pg[c]; bl += w01 * pb[c]; }
        if (d) { al += w11; r += w11 * pr[d]; g += w11 * pg[d]; bl += w11 * pb[d]; }
        if (al < 4096) continue;                     // < 1/16 covered
        if (al > 65536 - 4096) {
          out = (uint16_t)((r / al) << 11 | (g / al) << 5 | (bl / al));
        } else {
          uint16_t bg = direct ? swap16(line[px]) : s.readPixel(px, py);
          uint32_t k = al >> 8, ik = 256 - k;        // coverage 0..256
          uint32_t rr = ((r / al) * k + (bg >> 11) * ik) >> 8;
          uint32_t gg = ((g / al) * k + ((bg >> 5) & 63) * ik) >> 8;
          uint32_t bb = ((bl / al) * k + (bg & 31) * ik) >> 8;
          out = (uint16_t)(rr << 11 | gg << 5 | bb);
        }
      }
      if (direct) line[px] = swap16(out); else s.drawPixel(px, py, out);
    }
  }
}

// ------------------------------------------------------------ poses

void artResolve(int c, int emo, int gest, bool gestFirst, ArtPose &o) {
  const ArtChar &ch = ART_CHARS[c];
  o.ch = &ch;
  emo %= 8; gest %= 6;
  const ArtImage *face = nullptr, *torso = nullptr;
  if (ch.flags & ART_SIMPLE) {                 // one body: the stronger rule that has one wins
    int a = gest ? ch.torsoG[gest] : -1, b = emo ? ch.face[emo] : -1;
    int i = gestFirst ? (a >= 0 ? a : b) : (b >= 0 ? b : a);
    torso = &ART_IMAGES[i >= 0 ? i : ch.torsoG[0]];
    o.part[0] = torso; o.n = 1;
    o.faceX = torso->faceX; o.headY = torso->headY;
    return;
  }
  // face from the emotion; torso from the strongest rule that has one
  face = &ART_IMAGES[ch.face[emo] >= 0 ? ch.face[emo] : ch.face[0]];
  int tg = gest ? ch.torsoG[gest] : -1, te = ch.torsoE[emo];
  int ti = gestFirst ? (tg >= 0 ? tg : te) : (te >= 0 ? te : tg);
  torso = &ART_IMAGES[ti >= 0 ? ti : ch.torsoG[0]];
  if (ch.flags & ART_TORSOFIRST) { o.part[0] = torso; o.part[1] = face; }
  else { o.part[0] = face; o.part[1] = torso; }
  o.n = 2;
  o.faceX = face->faceX; o.headY = face->headY;
}

// (x, y, dw, dh) in panel units
void artDrawScaled(TFT_eSprite &s, const ArtImage &img, int x0, int y0, int dw, int dh, bool mirror, ArtLayer layer) {
  const float k = s.scale();
  artDrawScaledPx(s, img, (int)lroundf(x0 * k), (int)lroundf(y0 * k), (int)lroundf(dw * k), (int)lroundf(dh * k), mirror,
                  layer);
}

void artDrawPose(TFT_eSprite &s, const ArtPose &p, int x_, int y_, int w_, int h_, bool mirror) {
  // WHY2025 badge: place the parts in device pixels, so face and torso meet exactly.
  const float k = s.scale();
  const int x = (int)lroundf(x_ * k), y = (int)lroundf(y_ * k), w = (int)lroundf(w_ * k), h = (int)lroundf(h_ * k);
  const int16_t *box = p.ch->box;
  const float sx = (float)w / box[2], sy = (float)h / box[3];
  int px[2], py[2], pw[2], ph[2];
  for (int i = 0; i < p.n; i++) {
    const ArtImage &im = *p.part[i];
    float l = (im.x - box[0]) * sx, r = (im.x + im.w - box[0]) * sx;
    if (mirror) { float t = w - r; r = w - l; l = t; }
    px[i] = x + (int)floorf(l + 0.5f); pw[i] = (int)floorf(r + 0.5f) - (int)floorf(l + 0.5f);
    py[i] = y + (int)floorf((im.y - box[1]) * sy + 0.5f);
    ph[i] = (int)floorf((im.y + im.h - box[1]) * sy + 0.5f) - (int)floorf((im.y - box[1]) * sy + 0.5f);
  }
  for (int i = 0; i < p.n; i++) artDrawScaledPx(s, *p.part[i], px[i], py[i], pw[i], ph[i], mirror, LAYER_AURA);
  for (int i = 0; i < p.n; i++) artDrawScaledPx(s, *p.part[i], px[i], py[i], pw[i], ph[i], mirror, LAYER_PART);
}

// ------------------------------------------------------------ background
// WHY2025 badge: the room's background JPEG is decoded once into PSRAM (instead of the
// CYD's flash cache partition) and drawn from there with the panel's zoom.

#include "esp_heap_caps.h"
#include "jpeg_decoder.h"

static uint16_t *bgPx;
static uint16_t bgW, bgH;
static const ArtBackground *bgFor;

bool artPrepareBackground(const ArtBackground &bg) {
  if (bgFor == &bg && bgPx) return true;
  free(bgPx);
  bgPx = nullptr;
  bgFor = nullptr;
  size_t size = (size_t)bg.w * bg.h * 2;
  bgPx = (uint16_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!bgPx) return false;
  uint32_t t0 = millis();
  esp_jpeg_image_cfg_t cfg = {};
  cfg.indata = (uint8_t *)bg.jpg;
  cfg.indata_size = bg.len;
  cfg.outbuf = (uint8_t *)bgPx;
  cfg.outbuf_size = size;
  cfg.out_format = JPEG_IMAGE_FORMAT_RGB565;
  cfg.out_scale = JPEG_IMAGE_SCALE_0;
  cfg.flags.swap_color_bytes = 0;
  esp_jpeg_image_output_t out = {};
  if (esp_jpeg_decode(&cfg, &out) != ESP_OK) {
    free(bgPx);
    bgPx = nullptr;
    return false;
  }
  bgW = out.width;
  bgH = out.height;
  bgFor = &bg;
  Serial.printf("background %s decoded in %u ms\n", bg.name, (unsigned)(millis() - t0));
  return true;
}

bool artDrawBackground(TFT_eSprite &s, const ArtBackground &bg, float zoom, int fixedY) {
  if (!artPrepareBackground(bg)) return false;
  const int SW = s.pwidth(), SH = s.pheight();
  const float k = s.scale();
  if (zoom < 1) zoom = 1;
  const float st = (float)bgW / SW;               // stored px per device px
  // keep panel row fixedY where it is (CUnitPanel::AdjustArtToCoord); zoom from the left
  const float oy = (fixedY - fixedY / zoom) * k;  // device px
  const float step = st / zoom;
  // a panel wider than the backdrop's 156x224 shape shows its lower part, where people stand
  const float crop = max(0.0f, bgH - SH * st);
  uint16_t *buf = s.pixels();
  static int16_t xmap[2048];
  for (int dx = 0; dx < SW && dx < 2048; dx++) xmap[dx] = min((int)(dx * step), bgW - 1);
  for (int dy = 0; dy < SH; dy++) {
    int sy = min((int)((oy + dy / zoom) * st + crop), bgH - 1);
    const uint16_t *src = bgPx + (uint32_t)sy * bgW;
    uint16_t *dst = buf + dy * SW;
    for (int dx = 0; dx < SW; dx++) dst[dx] = src[xmap[dx]];
  }
  return true;
}
