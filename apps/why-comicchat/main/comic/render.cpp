// Panel renderer. All characters are original, drawn procedurally from simple
// shapes: a "look" (skin, hair, shirt, hair style, extras) plus an expression
// and an arm gesture.
#include "render.h"
#include "art.h"
#include "ccfont.h"
#include <algorithm>

#define RGB(r, g, b) (uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3))
static const uint16_t INK = RGB(20, 20, 20);
static const uint16_t PAPER = RGB(255, 255, 255);

enum Hair : uint8_t { H_SHORT, H_LONG, H_SPIKY, H_BALD, H_MOHAWK, H_BUN, H_CURLY, H_CAP };
enum Extra : uint8_t { X_GLASSES = 1, X_BEARD = 2 };

struct Look { uint16_t skin, hair, shirt; uint8_t style, extra; };

static const Look LOOKS[NLOOKS + 1] = {
  {RGB(255, 220, 185), RGB(110, 70, 40), RGB(220, 50, 50), H_SHORT, 0},
  {RGB(240, 200, 160), RGB(35, 30, 30), RGB(50, 100, 220), H_SPIKY, X_GLASSES},
  {RGB(200, 150, 110), RGB(60, 40, 30), RGB(60, 170, 80), H_CURLY, 0},
  {RGB(255, 225, 200), RGB(240, 200, 80), RGB(150, 70, 190), H_LONG, 0},
  {RGB(140, 95, 65), RGB(35, 30, 30), RGB(250, 200, 40), H_BALD, X_BEARD},
  {RGB(255, 215, 190), RGB(200, 80, 30), RGB(40, 170, 170), H_BUN, X_GLASSES},
  {RGB(230, 185, 150), RGB(160, 160, 160), RGB(150, 100, 60), H_BALD, X_GLASSES | X_BEARD},
  {RGB(170, 120, 85), RGB(35, 30, 30), RGB(240, 120, 170), H_MOHAWK, 0},
  {RGB(255, 220, 185), RGB(200, 40, 40), RGB(250, 140, 30), H_CAP, 0},
  {RGB(250, 215, 180), RGB(60, 90, 200), RGB(50, 50, 55), H_LONG, X_GLASSES},
  {RGB(120, 80, 55), RGB(40, 30, 25), RGB(235, 235, 235), H_SHORT, X_BEARD},
  {RGB(255, 225, 200), RGB(60, 180, 90), RGB(30, 40, 110), H_SPIKY, 0},
  // ourselves
  {RGB(245, 205, 170), RGB(90, 60, 40), RGB(30, 130, 90), H_SHORT, X_GLASSES},
};

// ------------------------------------------------------------ helpers

static void arc(TFT_eSprite &s, float cx, float cy, float r, int a0, int a1, uint16_t c, float w = 2) {
  float px = cx + r * cosf(a0 * DEG_TO_RAD), py = cy + r * sinf(a0 * DEG_TO_RAD);
  for (int a = a0 + 15; ; a += 15) {
    if (a > a1) a = a1;
    float x = cx + r * cosf(a * DEG_TO_RAD), y = cy + r * sinf(a * DEG_TO_RAD);
    s.drawWideLine(px, py, x, y, w, c);
    px = x; py = y;
    if (a == a1) break;
  }
}

// filled horizontal slice of a circle between y0..y1
static void circleSlice(TFT_eSprite &s, int cx, int cy, int r, int y0, int y1, uint16_t c) {
  for (int y = max(y0, cy - r); y <= min(y1, cy + r); y++) {
    int dy = y - cy;
    int hw = (int)sqrtf((float)(r * r - dy * dy));
    s.drawFastHLine(cx - hw, y, 2 * hw + 1, c);
  }
}

static void outlinedCircle(TFT_eSprite &s, int x, int y, int r, uint16_t fill) {
  s.fillCircle(x, y, r, fill);
  s.drawCircle(x, y, r, INK);
}

static void limb(TFT_eSprite &s, int x0, int y0, int x1, int y1, int x2, int y2, uint16_t col, uint16_t skin) {
  s.drawWideLine(x0, y0, x1, y1, 10, INK);
  s.drawWideLine(x1, y1, x2, y2, 10, INK);
  s.drawWideLine(x0, y0, x1, y1, 7, col);
  s.drawWideLine(x1, y1, x2, y2, 7, col);
  outlinedCircle(s, x2, y2, 5, skin);
}

// ------------------------------------------------------------ backdrop

static void backdrop(TFT_eSprite &s, uint32_t seq) {
  uint16_t wall = RGB(250, 236, 200), wall2 = RGB(232, 205, 160), floorC = RGB(150, 110, 80);
  s.fillSprite(wall);
  s.fillRect(0, PH - 70, PW, 70, wall2);
  s.drawFastHLine(0, PH - 70, PW, floorC);
  s.drawFastHLine(0, PH - 69, PW, floorC);
  uint32_t r = seq * 2654435761u;
  switch (r % 3) {
    case 0: {   // window
      int x = 10 + (r >> 8) % (PW - 60);
      s.fillRect(x, 92, 44, 32, RGB(150, 200, 245));
      s.drawRect(x, 92, 44, 32, floorC);
      s.drawFastVLine(x + 22, 92, 32, floorC);
      s.drawFastHLine(x, 108, 44, floorC);
      break;
    }
    case 1: {   // shelf with blinkenlights
      int x = 8 + (r >> 8) % (PW - 76);
      s.fillRect(x, 112, 60, 14, RGB(70, 70, 80));
      static const uint16_t led[] = {RGB(255, 60, 60), RGB(60, 255, 90), RGB(255, 200, 40), RGB(80, 160, 255)};
      for (int i = 0; i < 8; i++) s.fillCircle(x + 5 + i * 7, 119, 2, led[(r >> (i * 2)) & 3]);
      break;
    }
    case 2: {   // poster
      int x = 14 + (r >> 8) % (PW - 60);
      s.fillRect(x, 88, 30, 38, RGB(255, 140, 60));
      s.drawRect(x, 88, 30, 38, floorC);
      s.fillCircle(x + 15, 104, 8, RGB(255, 230, 120));
      break;
    }
  }
}

// ------------------------------------------------------------ character

static void drawHairBack(TFT_eSprite &s, const Look &L, int cx, int hy, int f) {
  switch (L.style) {
    case H_LONG:
      s.fillRoundRect(cx - 21, hy - 12, 42, 48, 12, L.hair);
      s.drawRoundRect(cx - 21, hy - 12, 42, 48, 12, INK);
      break;
    case H_CURLY:
      for (int a = 150; a <= 390; a += 30) {
        int x = cx + 17 * cosf(a * DEG_TO_RAD), y = hy - 3 + 17 * sinf(a * DEG_TO_RAD);
        s.fillCircle(x, y, 10, INK);
      }
      for (int a = 150; a <= 390; a += 30) {
        int x = cx + 17 * cosf(a * DEG_TO_RAD), y = hy - 3 + 17 * sinf(a * DEG_TO_RAD);
        s.fillCircle(x, y, 9, L.hair);
      }
      break;
    case H_BUN:
      outlinedCircle(s, cx - f * 11, hy - 19, 8, L.hair);
      break;
  }
}

static void drawHairFront(TFT_eSprite &s, const Look &L, int cx, int hy, int f) {
  const int R = 17;
  switch (L.style) {
    case H_SHORT: case H_LONG: case H_BUN: case H_CURLY: case H_SPIKY: case H_CAP: {
      int bottom = (L.style == H_SPIKY || L.style == H_CAP) ? hy - 8 : hy - 7;
      circleSlice(s, cx, hy, R, hy - R, bottom, L.hair);
      // sideburn / back of the head
      if (L.style != H_CAP && L.style != H_SPIKY)
        for (int y = bottom; y <= hy + 3; y++) {
          int dy = y - hy, hw = (int)sqrtf((float)(R * R - dy * dy));
          int x0 = f > 0 ? cx - hw : cx + hw - 7;
          s.drawFastHLine(x0, y, 8, L.hair);
        }
      if (L.style == H_SPIKY) {
        for (int i = -2; i <= 2; i++) {
          int bx = cx + i * 7, by = hy - R + 3 + abs(i) * 2;
          int ax = bx + i * 3 - f * 2, ay = by - 10 + abs(i);
          s.fillTriangle(bx - 5, by, bx + 5, by, ax, ay, L.hair);
          s.drawLine(bx - 5, by, ax, ay, INK);
          s.drawLine(bx + 5, by, ax, ay, INK);
        }
      }
      if (L.style == H_CAP) {
        int bx0 = cx + f * 6, bx1 = cx + f * 27;
        s.fillRoundRect(min(bx0, bx1), hy - 11, abs(bx1 - bx0), 5, 2, L.hair);
        s.drawRoundRect(min(bx0, bx1), hy - 11, abs(bx1 - bx0), 5, 2, INK);
        s.drawFastHLine(cx - 15, hy - 8, 30, INK);
      }
      break;
    }
    case H_BALD:
      s.fillEllipse(cx - f * 15, hy - 1, 4, 7, L.hair);
      break;
    case H_MOHAWK:
      s.fillRoundRect(cx - 4 - f * 2, hy - R - 9, 9, 20, 3, L.hair);
      s.drawRoundRect(cx - 4 - f * 2, hy - R - 9, 9, 20, 3, INK);
      break;
  }
}

static void drawEye(TFT_eSprite &s, int x, int y, uint8_t emo, bool left, int f) {
  switch (emo) {
    case E_LAUGH:
      arc(s, x, y + 2, 3, 200, 340, INK);
      break;
    case E_SURPRISED:
      s.fillCircle(x, y, 4, PAPER);
      s.drawCircle(x, y, 4, INK);
      s.fillCircle(x + f, y, 1, INK);
      break;
    case E_WINK:
      if (left == (f > 0)) arc(s, x, y + 2, 3, 200, 340, INK);
      else s.fillCircle(x, y, 2, INK);
      break;
    case E_BORED:
      s.fillCircle(x, y + 1, 2, INK);
      s.drawWideLine(x - 3, y - 1, x + 3, y - 1, 2, INK);
      break;
    default:
      s.fillCircle(x, y, 2, INK);
  }
  // eyebrows
  int in = left ? 1 : -1;   // +1 points toward the middle of the face
  switch (emo) {
    case E_ANGRY: s.drawWideLine(x - 4 * in, y - 8, x + 3 * in, y - 4, 2, INK); break;
    case E_SAD: s.drawWideLine(x - 4 * in, y - 5, x + 3 * in, y - 8, 2, INK); break;
    case E_SURPRISED: arc(s, x, y - 4, 5, 220, 320, INK); break;
  }
}

static void drawMouth(TFT_eSprite &s, int fx, int my, uint8_t emo, uint16_t skin) {
  switch (emo) {
    case E_HAPPY: case E_WINK: arc(s, fx, my - 5, 6, 30, 150, INK); break;
    case E_LAUGH:
      s.fillCircle(fx, my - 1, 6, INK);
      s.fillRect(fx - 7, my - 8, 15, 7, skin);
      s.fillCircle(fx, my + 2, 2, RGB(230, 70, 80));
      break;
    case E_SAD: arc(s, fx, my + 5, 6, 215, 325, INK); break;
    case E_ANGRY:
      s.fillRect(fx - 5, my - 2, 11, 5, PAPER);
      s.drawRect(fx - 5, my - 2, 11, 5, INK);
      s.drawFastHLine(fx - 5, my, 11, INK);
      break;
    case E_SURPRISED: s.fillEllipse(fx, my, 3, 4, INK); break;
    case E_BORED: s.drawWideLine(fx - 4, my + 1, fx + 4, my - 1, 2, INK); break;
    default: s.drawWideLine(fx - 4, my, fx + 4, my, 2, INK);
  }
}

static void drawFigure(TFT_eSprite &s, const Actor &a, int cx, int f) {
  const Look &L = LOOKS[a.look == LOOK_SELF ? NLOOKS : a.look % NLOOKS];
  const int hy = PH - 70;        // head centre
  const int sy = PH - 44;        // shoulder line

  // torso
  s.fillRoundRect(cx - 24, sy - 4, 48, 60, 14, L.shirt);
  s.drawRoundRect(cx - 24, sy - 4, 48, 60, 14, INK);
  s.fillRect(cx - 5, hy + 12, 11, 12, L.skin);
  s.drawFastVLine(cx - 5, hy + 12, 10, INK);
  s.drawFastVLine(cx + 5, hy + 12, 10, INK);
  s.fillTriangle(cx - 7, sy - 4, cx + 7, sy - 4, cx, sy + 5, L.skin);
  s.drawLine(cx - 7, sy - 4, cx, sy + 5, INK);
  s.drawLine(cx + 7, sy - 4, cx, sy + 5, INK);

  // arms
  int fs = cx + f * 18, bs = cx - f * 18;   // front / back shoulder x
  switch (a.gest) {
    case G_NONE: case G_SELF:
      s.drawFastVLine(cx - 15, sy + 10, PH - sy, INK);
      s.drawFastVLine(cx + 15, sy + 10, PH - sy, INK);
      if (a.gest == G_SELF) limb(s, fs, sy + 2, cx + f * 28, sy + 24, cx - f * 2, sy + 14, L.shirt, L.skin);
      break;
    case G_WAVE: {
      // wave with the outer (back) arm so two waving figures don't cross
      int g = -f;
      s.drawFastVLine(fs - (f > 0 ? 3 : -3), sy + 10, PH - sy, INK);
      limb(s, bs, sy + 2, cx + g * 34, sy - 14, cx + g * 30, sy - 38, L.shirt, L.skin);
      arc(s, cx + g * 30, sy - 38, 10, g > 0 ? -60 : 180, g > 0 ? 0 : 240, INK, 1);
      arc(s, cx + g * 30, sy - 38, 13, g > 0 ? -55 : 185, g > 0 ? -5 : 235, INK, 1);
      break;
    }
    case G_POINT:
      s.drawFastVLine(bs + (f > 0 ? 3 : -3), sy + 10, PH - sy, INK);
      limb(s, fs, sy + 2, cx + f * 32, sy + 4, cx + f * 46, sy - 6, L.shirt, L.skin);
      s.drawWideLine(cx + f * 49, sy - 7, cx + f * 56, sy - 10, 4, INK);
      s.drawWideLine(cx + f * 49, sy - 7, cx + f * 55, sy - 10, 2, L.skin);
      break;
    case G_SHRUG:
      limb(s, cx - 18, sy + 2, cx - 32, sy + 20, cx - 38, sy - 2, L.shirt, L.skin);
      limb(s, cx + 18, sy + 2, cx + 32, sy + 20, cx + 38, sy - 2, L.shirt, L.skin);
      break;
    case G_ARMSUP:
      limb(s, cx - 18, sy + 2, cx - 30, sy - 18, cx - 34, sy - 40, L.shirt, L.skin);
      limb(s, cx + 18, sy + 2, cx + 30, sy - 18, cx + 34, sy - 40, L.shirt, L.skin);
      break;
  }

  // head
  drawHairBack(s, L, cx, hy, f);
  outlinedCircle(s, cx - f * 13, hy + 2, 4, L.skin);   // ear
  s.fillCircle(cx, hy, 17, L.skin);
  if (L.extra & X_BEARD) circleSlice(s, cx, hy, 17, hy + 3, hy + 17, L.hair);
  s.drawCircle(cx, hy, 17, INK);
  drawHairFront(s, L, cx, hy, f);
  if (L.style != H_BALD && L.style != H_MOHAWK) arc(s, cx, hy, 17, 180, 360, INK, 1.5);

  // face
  int fx = cx + f * 5, ey = hy - 1;
  int ex1 = fx - 6, ex2 = fx + 6;
  drawEye(s, ex1, ey, a.emo, true, f);
  drawEye(s, ex2, ey, a.emo, false, f);
  if (L.extra & X_GLASSES) {
    s.drawCircle(ex1, ey, 5, INK);
    s.drawCircle(ex2, ey, 5, INK);
    s.drawFastHLine(ex1 + 5, ey - 1, 2, INK);
    int back = f > 0 ? ex1 - 5 : ex2 + 5;
    s.drawLine(back, ey - 1, cx - f * 12, ey, INK);
  }
  // nose
  s.drawLine(fx + f * 1, hy + 1, fx + f * 4, hy + 5, INK);
  s.drawLine(fx + f * 4, hy + 5, fx + f * 1, hy + 6, INK);
  if (L.extra & X_BEARD) s.fillEllipse(fx, hy + 10, 6, 3, L.skin);
  drawMouth(s, fx, hy + 10, a.emo, L.skin);

}

// ------------------------------------------------------------ layout
// Follows CUnitPanel::LayoutAvatars (panel.cpp): every body is scaled to
// panel height / 1.9, then the camera zooms in until the bodies fill the
// width, but no further than keeping the heads in view; bodies keep their top
// and are cropped by the panel bottom. The backdrop zooms along.

static int bgIndex = -1;

void renderSetBackground(int i) { bgIndex = (ART_NBGS > 0) ? ((i % ART_NBGS) + ART_NBGS) % ART_NBGS : 0; }
int renderBackground() { if (bgIndex < 0) renderSetBackground(ART_BG_DEFAULT); return bgIndex; }

struct Placed {
  ArtPose pose;
  bool art;              // false: built-in drawing
  int x, y, w, h;        // drawn rectangle
  int f;                 // +1 faces right, -1 faces left
  int tipX, tipY;        // where balloon tails point
};

struct Layout {
  Placed a[MAX_ACTORS];
  float zoom;
};

static const int MAX_BODY_H = (int)(PH / 1.9f);

// imported art: the actor's pose (face + torso), false when using built-in drawings
static bool artPose(const Actor &a, ArtPose &out) {
  if (ART_NCHARS <= 0) return false;
  int c = a.look == LOOK_SELF ? (ART_SELF >= 0 ? ART_SELF : 0) : a.look % ART_NCHARS;
  artResolve(c, a.emo, a.gest, a.gestFirst, out);
  return true;
}

static void layout(const Panel &p, Layout &L) {
  int n = p.nActors;
  L.zoom = 1;
  if (n == 0) return;
  ArtPose ap[MAX_ACTORS];
  if (!artPose(p.actors[0], ap[0])) {      // built-in figures: fixed size
    for (int i = 0; i < n; i++) {
      Placed &q = L.a[i];
      q.art = false;
      q.f = (n == 1 || i == 0) ? 1 : -1;
      int cx = (i + 1) * PW / (n + 1);
      q.x = cx - 40; q.w = 80; q.y = PH - 90; q.h = 90;
      q.tipX = cx + q.f * 3; q.tipY = PH - 96;
    }
    return;
  }
  float w[MAX_ACTORS], h[MAX_ACTORS], top[MAX_ACTORS];
  float sum = 0, maxHead = 0;
  for (int i = 0; i < n; i++) {
    artPose(p.actors[i], ap[i]);
    const int16_t *box = ap[i].ch->box;  // the neutral pose sets the scale, as in Comic Chat
    float sc = (float)MAX_BODY_H / box[3];
    h[i] = MAX_BODY_H;
    w[i] = box[2] * sc;
    maxHead = max(maxHead, (ap[i].headY - box[1]) * sc);
    sum += w[i];
  }
  const int avail = PW - 2 * BORDER;
  float zoom = 1;
  if (sum > avail) {
    float r = avail / sum;
    for (int i = 0; i < n; i++) { w[i] *= r; h[i] *= r; }
    sum = avail;
  } else if (!p.establishing) {
    zoom = avail / sum;
    if (maxHead > 0) zoom = min(zoom, (float)MAX_BODY_H / (maxHead * 1.2f));   // don't cut at the neck
    if (zoom < 1.1f) zoom = 1;
  }
  for (int i = 0; i < n; i++) top[i] = PH - h[i];       // the top stays, the body grows downward
  float used = 0;
  for (int i = 0; i < n; i++) { w[i] *= zoom; h[i] *= zoom; used += w[i]; }
  float margin = (avail - used) / (n + 1), x = BORDER + margin;
  for (int i = 0; i < n; i++) {
    Placed &q = L.a[i];
    q.pose = ap[i];
    q.art = true;
    // face each other (OrderAvatars); a middle one turns to whoever spoke before it
    q.f = (n == 1 || i == 0) ? 1 : (i == n - 1 ? -1 : 1);
    if (n == 3 && i == 1) {
      for (int k = 1; k < p.nb; k++)
        if (p.b[k].actor == 1) { q.f = p.b[k - 1].actor == 0 ? -1 : 1; break; }
    }
    q.x = (int)roundf(x); q.y = (int)roundf(top[i]);
    q.w = (int)roundf(w[i]); q.h = (int)roundf(h[i]);
    float fx = (q.pose.faceX - q.pose.ch->box[0]) * (float)q.w / q.pose.ch->box[2];
    q.tipX = q.f > 0 ? q.x + (int)fx : q.x + q.w - (int)fx;
    q.tipY = q.y - 4;                       // just above the head (balloon.cpp AddArrow)
    x += w[i] + margin;
  }
  L.zoom = zoom;
}

// ------------------------------------------------------------ geometry helpers

struct Pt { float x, y; };
static const int MAXCTRL = 160, MAXCURVE = 900;
static Pt ctrl[MAXCTRL], curve[MAXCURVE];
static int nCurve;

// even-odd scanline fill of a closed polygon
static void fillPoly(TFT_eSprite &s, const Pt *pts, int n, uint16_t c) {
  float ymin = 1e9, ymax = -1e9;
  for (int i = 0; i < n; i++) { ymin = min(ymin, pts[i].y); ymax = max(ymax, pts[i].y); }
  int y0 = max(0, (int)ceilf(ymin - 0.5f)), y1 = min(s.height() - 1, (int)floorf(ymax - 0.5f));
  static float xs[64];
  for (int y = y0; y <= y1; y++) {
    float sy = y + 0.5f;
    int k = 0;
    for (int i = 0, j = n - 1; i < n; j = i++) {
      const Pt &a = pts[i], &b = pts[j];
      if ((a.y <= sy) != (b.y <= sy) && k < 64)
        xs[k++] = a.x + (sy - a.y) * (b.x - a.x) / (b.y - a.y);
    }
    std::sort(xs, xs + k);
    for (int i = 0; i + 1 < k; i += 2) {
      int xa = (int)ceilf(xs[i] - 0.5f), xb = (int)floorf(xs[i + 1] - 0.5f);
      if (xb >= xa) s.drawFastHLine(xa, y, xb - xa + 1, c);
    }
  }
}

static void strokePoly(TFT_eSprite &s, const Pt *pts, int n, bool closed, uint16_t c, int dash = 0) {
  float run = 0;
  for (int i = 0; i + (closed ? 0 : 1) < n; i++) {
    const Pt &a = pts[i], &b = pts[(i + 1) % n];
    float len = hypotf(b.x - a.x, b.y - a.y);
    if (dash) {
      // dashes along the path: on for `dash` px, off for dash - 1
      int steps = max(1, (int)(len * 2));
      for (int k = 0; k < steps; k++) {
        float t = (float)k / steps;
        if (fmodf(run + len * t, dash * 2 - 1) < dash)
          s.drawPixel((int)floorf(a.x + (b.x - a.x) * t), (int)floorf(a.y + (b.y - a.y) * t), c);
      }
    } else {
      s.drawLine((int)floorf(a.x), (int)floorf(a.y), (int)floorf(b.x), (int)floorf(b.y), c);
    }
    run += len;
  }
}

// uniform cubic B-spline through the control polygon (CBeta in spline.cpp)
static void bspline(const Pt *p, int n, int steps) {
  nCurve = 0;
  for (int i = 0; i < n && nCurve + steps <= MAXCURVE; i++) {
    const Pt &p0 = p[(i + n - 1) % n], &p1 = p[i], &p2 = p[(i + 1) % n], &p3 = p[(i + 2) % n];
    for (int k = 0; k < steps; k++) {
      float t = (float)k / steps, t2 = t * t, t3 = t2 * t;
      float b0 = (1 - t) * (1 - t) * (1 - t) / 6, b1 = (3 * t3 - 6 * t2 + 4) / 6;
      float b2 = (-3 * t3 + 3 * t2 + 3 * t + 1) / 6, b3 = t3 / 6;
      curve[nCurve++] = {b0 * p0.x + b1 * p1.x + b2 * p2.x + b3 * p3.x,
                         b0 * p0.y + b1 * p1.y + b2 * p2.y + b3 * p3.y};
    }
  }
}

static uint32_t rngState;
static float rnd() { rngState = rngState * 1664525u + 1013904223u; return (rngState >> 8) / 16777216.0f; }

// ------------------------------------------------------------ balloon placement
// CUnitPanel::LayoutBalloons: balloons go in reading order, each as high as
// it can, near its speaker, without covering the tails of earlier balloons;
// when one doesn't fit, the panel is full and the engine starts a new one.

struct BPos {
  int16_t x, y, w, h;
  bool connector;        // tail goes to the next balloon of the same speaker
  int16_t tx, ty;        // tail target
  int16_t xb;            // where the tail leaves the balloon bottom
};

static int balloonW(const Balloon &b) {
  return (b.kind == K_CAPTION || b.kind == K_ACTION) ? b.w + 12 : b.w + 2 * BAL_PAD_X;
}
static int balloonH(const Balloon &b) {
  return balloonStackH(b.kind, b.lines) - BAL_GAP;
}
static bool hasTail(const Panel &p, const Balloon &b) {
  return b.kind != K_CAPTION && b.kind != K_ACTION && b.actor >= 0 && b.actor < p.nActors;
}

// x where a tail from a balloon at [x, x+w] towards tipX leaves it (max 45 degrees)
static int tailStart(int x, int w, int bottom, int tipX, int tipY) {
  float xb = constrain(tipX, x + 10, x + w - 10);
  float height = max(3, tipY - bottom);
  if (fabsf(tipX - xb) > height) xb = tipX - copysignf(height, tipX - xb);
  return (int)constrain(xb, (float)x + 8, (float)x + w - 8);
}

// does the segment (x0,y0)-(x1,y1), widened by r, touch the rectangle?
static bool segHitsRect(float x0, float y0, float x1, float y1, float r, int rx, int ry, int rw, int rh) {
  for (int k = 0; k <= 16; k++) {
    float t = k / 16.0f, x = x0 + (x1 - x0) * t, y = y0 + (y1 - y0) * t;
    if (x + r > rx && x - r < rx + rw && y + r > ry && y - r < ry + rh) return true;
  }
  return false;
}

static bool placeBalloons(const Panel &p, const Layout &L, BPos *out) {
  for (int j = 0; j < p.nb; j++) {
    const Balloon &b = p.b[j];
    BPos &o = out[j];
    o.w = balloonW(b); o.h = balloonH(b); o.connector = false;
    bool tail = hasTail(p, b);
    int tipX = tail ? L.a[b.actor].tipX : PW / 2, tipY = tail ? L.a[b.actor].tipY : PH;
    // previous balloon of the same speaker: join them with a short tail instead
    bool joinPrev = j > 0 && tail && hasTail(p, p.b[j - 1]) && p.b[j - 1].actor == b.actor &&
                    p.b[j - 1].kind != K_THINK && b.kind != K_THINK;
    int lo = BORDER + 3, hi = PW - BORDER - 3 - o.w;
    if (hi < lo) hi = lo;
    rngState = p.seq * 2654435761u + j * 40503u + 1;
    int pref = (b.kind == K_CAPTION || b.kind == K_ACTION) ? lo : tipX - (int)(o.w * (0.2f + 0.6f * rnd()));
    pref = constrain(pref, lo, hi);
    int prevTop = j ? out[j - 1].y : BAL_TOP;
    int prevBottom = j ? out[j - 1].y + out[j - 1].h : BAL_TOP;
    int prevRight = j ? out[j - 1].x + out[j - 1].w : 0;
    int bestY = 9999, bestX = -1;
    for (int k = 0; k <= (hi - lo) / 2 + 1; k++) {          // candidates outward from pref
      int x = pref + ((k & 1) ? 1 : -1) * ((k + 1) / 2) * 2;
      if (x < lo || x > hi) continue;
      if (joinPrev) {                                        // stay under the previous balloon
        const BPos &q = out[j - 1];
        if (min(x + o.w, q.x + q.w) - max(x, (int)q.x) < 16) continue;
      }
      int y = max((int)BAL_TOP, prevTop);
      bool ok = true;
      for (int it = 0; it < 12 && ok; it++) {
        bool moved = false;
        // reading order: beside the previous balloon only if to its right
        if (j && y < prevBottom + BAL_GAP && x < prevRight + 2) { y = prevBottom + BAL_GAP; moved = true; }
        for (int i = 0; i < j; i++) {
          const BPos &q = out[i];
          if (x < q.x + q.w + 2 && x + o.w + 2 > q.x && y < q.y + q.h + BAL_GAP && y + o.h + BAL_GAP > q.y) {
            y = q.y + q.h + BAL_GAP; moved = true;
          }
          // earlier tails that run down past this balloon
          if (hasTail(p, p.b[i]) && !q.connector &&
              segHitsRect(q.xb, q.y + q.h, q.tx, q.ty, 4, x, y, o.w, o.h)) { ok = false; break; }
        }
        if (!moved) break;
      }
      if (!ok || y + o.h > BAL_BOTTOM) continue;
      if (tail) {   // our own tail must not cross an earlier balloon either
        int xb = tailStart(x, o.w, y + o.h, tipX, tipY);
        for (int i = 0; i < j - (joinPrev ? 1 : 0) && ok; i++)
          if (segHitsRect(xb, y + o.h, tipX, tipY, 3, out[i].x, out[i].y, out[i].w, out[i].h)) ok = false;
        if (!ok) continue;
      }
      if (y < bestY) { bestY = y; bestX = x; }   // highest wins; ties: nearest to pref (tried first)
    }
    if (bestX < 0) {           // doesn't fit: report, but still give it a spot
      o.x = pref; o.y = prevBottom + BAL_GAP; o.tx = tipX; o.ty = tipY;
      o.xb = tailStart(o.x, o.w, o.y + o.h, tipX, tipY);
      for (int r = j + 1; r < p.nb; r++) { out[r] = o; }
      return false;
    }
    o.x = bestX; o.y = bestY; o.tx = tipX; o.ty = tipY;
    o.xb = tailStart(o.x, o.w, o.y + o.h, tipX, tipY);
    if (joinPrev) {            // previous tail now points at this balloon
      BPos &q = out[j - 1];
      q.connector = true;
      q.tx = constrain(q.xb, o.x + 10, o.x + o.w - 10);
      q.ty = o.y + 4;
      q.xb = constrain(q.tx, q.x + 8, q.x + q.w - 8);
    }
  }
  return true;
}

bool renderFits(const Panel &p) {
  if (p.kind == P_TITLE) return false;
  Layout L;
  layout(p, L);
  static BPos pos[MAX_BALLOONS];
  return placeBalloons(p, L, pos);
}

// ------------------------------------------------------------ balloons

static const uint16_t INK_B = RGB(0, 0, 0);

static int lineWidth(uint8_t font, const char *line) {
  const char *e = strchr(line, '\n');
  return fontWidth(font, line, e ? e - line : -1);
}

struct BalloonGeom { int x, y, w, h, cx; };

// Text block of a balloon: cx = centre, y = top of the first line
static void balloonBox(const Balloon &b, int bx, int by, BalloonGeom &g) {
  int lh = fontLineH(balloonFont(b.kind));
  g.w = b.w + 2 * BAL_PAD_X;
  g.h = b.lines * lh + 2 * BAL_PAD_Y;
  g.x = bx; g.y = by;
  g.cx = bx + g.w / 2;
}

// Balloon outline (CBWoodringNormal::CreateBalloonSpline): the corners of the
// text lines, pushed out by a random border, with small waves in between,
// smoothed by a B-spline.
static void balloonCurve(const Balloon &b, const BalloonGeom &g) {
  uint8_t font = balloonFont(b.kind);
  int lh = fontLineH(font);
  const int n = b.lines;
  float L[MAX_LINES], R[MAX_LINES];
  const char *line = b.text;
  for (int i = 0; i < n && line; i++) {
    float w = lineWidth(font, line);
    L[i] = g.cx - w / 2 - 7 - rnd() * 1.5f;
    R[i] = g.cx + w / 2 + 7 + rnd() * 1.5f;
    line = strchr(line, '\n');
    if (line) line++;
  }
  // a B-spline only reaches ~2/3 of a lone wide line: give each line at least its neighbours' width
  float L2[MAX_LINES], R2[MAX_LINES];
  for (int i = 0; i < n; i++) {
    L2[i] = L[i]; R2[i] = R[i];
    if (i > 0) { L2[i] = min(L2[i], L[i - 1]); R2[i] = max(R2[i], R[i - 1]); }
    if (i + 1 < n) { L2[i] = min(L2[i], L[i + 1]); R2[i] = max(R2[i], R[i + 1]); }
  }
  memcpy(L, L2, sizeof(float) * n); memcpy(R, R2, sizeof(float) * n);
  float ty = g.y + BAL_PAD_Y;
  float top = ty - 4.5f, bot = ty + n * lh + 3.5f;
  int k = 0;
  auto add = [&](float x, float y) { if (k < MAXCTRL) ctrl[k++] = {x, y}; };
  for (int i = 0; i < n; i++) {
    add(L[i], i == 0 ? top : ty + i * lh);
    add(L[i], i == n - 1 ? bot : ty + (i + 1) * lh);
  }
  for (int i = n - 1; i >= 0; i--) {
    add(R[i], i == n - 1 ? bot : ty + (i + 1) * lh);
    add(R[i], i == 0 ? top : ty + i * lh);
  }
  // waves: every ~10 px a point nudged out/in by 1 px (HWAVEHEIGHT/HWAVEINTERVAL)
  static Pt full[MAXCTRL];
  int m = 0;
  for (int i = 0; i < k && m < MAXCTRL - 1; i++) {
    Pt a = ctrl[i], c = ctrl[(i + 1) % k];
    full[m++] = a;
    float d = hypotf(c.x - a.x, c.y - a.y);
    int waves = (int)(d / 10);
    for (int j = 1; j <= waves && m < MAXCTRL - 1; j++) {
      float t = (float)j / (waves + 1), sgn = (j & 1) ? 1.2f : 0.0f;
      float nx = (c.y - a.y) / d, ny = -(c.x - a.x) / d;   // outward for this winding
      full[m++] = {a.x + (c.x - a.x) * t - nx * sgn, a.y + (c.y - a.y) * t - ny * sgn};
    }
  }
  bspline(full, m, 5);
}

// lowest point of the curve around x (where a tail leaves the balloon)
static float curveBottomAt(float x) {
  float best = -1e9;
  for (int i = 0; i < nCurve; i++)
    if (fabsf(curve[i].x - x) < 1.5f) best = max(best, curve[i].y);
  return best;
}

// quadratic curve a -> b bulging sideways by bend (px)
static int arcPts(Pt *out, Pt a, Pt b, float bend, int steps) {
  float mx = (a.x + b.x) / 2, my = (a.y + b.y) / 2;
  float dx = b.x - a.x, dy = b.y - a.y, d = max(1.0f, hypotf(dx, dy));
  Pt c = {mx - dy / d * bend * 2, my + dx / d * bend * 2};
  for (int k = 0; k <= steps; k++) {
    float t = (float)k / steps, u = 1 - t;
    out[k] = {u * u * a.x + 2 * u * t * c.x + t * t * b.x, u * u * a.y + 2 * u * t * c.y + t * t * b.y};
  }
  return steps + 1;
}

static void drawLines(TFT_eSprite &s, const Balloon &b, const BalloonGeom &g, bool centred) {
  uint8_t font = balloonFont(b.kind);
  int lh = fontLineH(font);
  const char *line = b.text;
  int y = g.y + BAL_PAD_Y;
  while (line) {
    const char *e = strchr(line, '\n');
    int n = e ? e - line : strlen(line);
    int w = fontWidth(font, line, n);
    int x = centred ? g.cx - w / 2 : g.x + 6;
    fontDraw(s, font, line, x, y, INK_B, n);
    y += lh;
    line = e ? e + 1 : nullptr;
  }
}

// Speech / whisper balloon with its tail (AddArrow), or a thought balloon with bubbles.
static void drawBalloon(TFT_eSprite &s, const Panel &p, const Balloon &b, int idx, const BPos &o) {
  rngState = p.seq * 2654435761u + idx * 40503u + 7;
  const int lh = fontLineH(balloonFont(b.kind));
  const int y = o.y;

  if (b.kind == K_CAPTION || b.kind == K_ACTION) {
    // CBWoodringBox: a plain box, text left-aligned
    BalloonGeom g;
    g.x = o.x; g.y = y; g.w = o.w; g.h = o.h; g.cx = 0;
    s.fillRect(g.x, g.y, g.w, g.h, PAPER);
    s.drawRect(g.x, g.y, g.w, g.h, INK_B);
    BalloonGeom t = g; t.y = g.y + 3 - BAL_PAD_Y;
    drawLines(s, b, t, false);
    return;
  }

  BalloonGeom g;
  bool hasSpeaker = hasTail(p, b);
  int tipX = o.tx, tipY = o.ty;
  balloonBox(b, o.x, y, g);
  balloonCurve(b, g);
  const bool whisper = b.kind == K_WHISPER;

  if (b.kind == K_THINK || !hasSpeaker) {
    fillPoly(s, curve, nCurve, PAPER);
    strokePoly(s, curve, nCurve, true, INK_B);
    drawLines(s, b, g, true);
    if (!hasSpeaker) return;
    // CBWoodringThink::Draw: bubbles from the head up to the balloon, widening
    float ex = g.cx, ey = g.y + g.h - 1;
    float dy = tipY - ey;
    const float BH = 4.8f, GAP = 3.2f, END_W = 12.8f;
    int nb = (int)((dy + GAP) / (BH + GAP));
    if (nb <= 0) return;
    float vx = ex - tipX, vy = ey - tipY, d = hypotf(vx, vy);
    vx /= d; vy /= d;
    float spacing = nb > 1 ? (d - BH * nb) / (nb - 1) : 0;
    float wd = nb > 1 ? (END_W - BH) / (2 * (nb - 1)) : 0, wa = 0;
    float cx = tipX + vx * BH / 2, cy = tipY + vy * BH / 2;
    for (int i = 0; i < nb; i++) {
      int rx = (int)(BH / 2 + wa), ry = (int)(BH / 2);
      s.fillEllipse((int)cx, (int)cy, rx, ry, PAPER);
      s.drawEllipse((int)cx, (int)cy, rx, ry, INK_B);
      cx += vx * (BH + spacing); cy += vy * (BH + spacing);
      wa += wd;
    }
    return;
  }

  // tail: leaves the balloon bottom near the speaker (AddArrow)
  float xb = o.xb;
  float yb = curveBottomAt(xb);
  if (yb < g.y) yb = g.y + g.h;
  float tY = max((float)tipY, yb + 3);                    // MINTAILHEIGHT
  const float hw = o.connector ? 3.5f : 4.5f;
  float len = hypotf(tipX - xb, tY - yb);
  float bend = 0.05f * len * (tipX > xb ? 1 : -1);
  static Pt left[16], right[16], tail[40];
  int nl = arcPts(left, {xb - hw, yb - 3}, {(float)tipX, tY}, bend, 12);
  int nr = arcPts(right, {(float)tipX, tY}, {xb + hw, yb - 3}, -bend, 12);
  int nt = 0;
  for (int i = 0; i < nl; i++) tail[nt++] = left[i];
  for (int i = 1; i < nr; i++) tail[nt++] = right[i];

  fillPoly(s, curve, nCurve, PAPER);
  fillPoly(s, tail, nt, PAPER);
  strokePoly(s, curve, nCurve, true, INK_B, whisper ? 3 : 0);
  strokePoly(s, left, nl, false, INK_B, whisper ? 3 : 0);
  strokePoly(s, right, nr, false, INK_B, whisper ? 3 : 0);
  // open the balloon outline where the tail joins it
  for (int i = 0; i < nt; i++) tail[i].x += (i < nl ? 1.0f : -1.0f);
  fillPoly(s, tail, nt, PAPER);
  drawLines(s, b, g, true);
}

// ------------------------------------------------------------ actors

static void nameTag(TFT_eSprite &s, const char *nick, int cx) {
  int w = fontWidth(FONT_SMALL, nick) + 6;
  int x = constrain(cx - w / 2, BORDER + 1, PW - BORDER - 1 - w);
  int y = PH - BORDER - 12;
  s.fillRoundRect(x, y, w, 11, 3, PAPER);
  s.drawRoundRect(x, y, w, 11, 3, RGB(90, 90, 90));
  fontDraw(s, FONT_SMALL, nick, x + 3, y + 1, INK_B);
}

static void drawActor(TFT_eSprite &s, const Actor &a, const Placed &q) {
  if (q.art) artDrawPose(s, q.pose, q.x, q.y, q.w, q.h, q.f < 0);   // art faces right
  else drawFigure(s, a, q.x + q.w / 2, q.f);
}

// ------------------------------------------------------------ panels

static void drawTitlePanel(TFT_eSprite &s, const Panel &p) {
  // CUnitPanelPage::AddTitle: no border, no background; title, "Starring", the cast
  s.fillSprite(PAPER);
  int y = 16;
  int tw = fontWidth(FONT_TITLE, p.title);
  fontDraw(s, FONT_TITLE, p.title, (PW - tw) / 2, y, INK_B);
  y += fontLineH(FONT_TITLE) + 10;
  const char *star = "Starring";
  fontDraw(s, FONT_STAR, star, (PW - fontWidth(FONT_STAR, star)) / 2, y, INK_B);
  y += fontLineH(FONT_STAR) + 8;
  const int ICON = 20, ROW = 23;
  int maxW = 0;
  for (int i = 0; i < p.nStars; i++) maxW = max(maxW, fontWidth(FONT_STAR, p.stars[i]));
  int x0 = max(4, (PW - (ICON + 5 + maxW)) / 2);
  for (int i = 0; i < p.nStars && y + ROW <= PH; i++) {
    uint8_t look = p.starLook[i];
    if (ART_NCHARS > 0) {
      int c = look == LOOK_SELF ? (ART_SELF >= 0 ? ART_SELF : 0) : look % ART_NCHARS;
      int ic = ART_CHARS[c].icon;
      if (ic >= 0) artDrawScaled(s, ART_IMAGES[ic], x0, y, ICON, ICON, false);
      s.drawRect(x0, y, ICON, ICON, INK_B);
    } else {
      const Look &Lk = LOOKS[look == LOOK_SELF ? NLOOKS : look % NLOOKS];
      s.fillCircle(x0 + ICON / 2, y + ICON / 2, ICON / 2 - 1, Lk.skin);
      s.drawCircle(x0 + ICON / 2, y + ICON / 2, ICON / 2 - 1, INK_B);
    }
    fontDraw(s, FONT_STAR, p.stars[i], x0 + ICON + 5, y + (ICON - fontLineH(FONT_STAR)) / 2, INK_B);
    y += ROW;
  }
}

uint32_t renderTimes[4];
void renderPanel(TFT_eSprite &s, const Panel &p) {
  if (p.kind == P_TITLE) { drawTitlePanel(s, p); return; }
  uint32_t t0 = micros();
  Layout L;
  layout(p, L);
  if (ART_NBGS > 0) {
    s.fillSprite(PAPER);
    artDrawBackground(s, ART_BGS[renderBackground()], L.zoom, PH - MAX_BODY_H);
  } else {
    backdrop(s, p.seq);
  }
  uint32_t t1 = micros();
  for (int i = 0; i < p.nActors; i++) drawActor(s, p.actors[i], L.a[i]);
  uint32_t t2 = micros();
  static BPos pos[MAX_BALLOONS];
  placeBalloons(p, L, pos);
  uint32_t t3 = micros();
  for (int i = 0; i < p.nb; i++) drawBalloon(s, p, p.b[i], i, pos[i]);
  uint32_t t4 = micros();
  renderTimes[0] = t1 - t0; renderTimes[1] = t2 - t1; renderTimes[2] = t3 - t2; renderTimes[3] = t4 - t3;
  for (int i = 0; i < p.nActors; i++) nameTag(s, p.actors[i].nick, L.a[i].x + L.a[i].w / 2);
  for (int i = 0; i < BORDER; i++) s.drawRect(i, i, PW - 2 * i, PH - 2 * i, INK_B);
}

void renderEmptyPanel(TFT_eSprite &s, const char *msg) {
  s.fillSprite(RGB(235, 235, 235));
  int w = fontWidth(FONT_BALLOON, msg);
  fontDraw(s, FONT_BALLOON, msg, (PW - w) / 2, PH / 2 - 5, RGB(120, 120, 120));
  s.drawRect(0, 0, PW, PH, RGB(180, 180, 180));
}
