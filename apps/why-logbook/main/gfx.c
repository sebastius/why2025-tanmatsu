// Shapes, icons and the background pictures, on a canvas of GFX_W x GFX_H RGB565 pixels.
#include "gfx.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "plat.h"

uint16_t*        canvas;
static uint16_t* backdrop;  // the background picture, drawn once per theme
static int       cx0, cy0, cx1 = GFX_W, cy1 = GFX_H;

bool gfx_init(void) {
    canvas   = plat_alloc(GFX_W * GFX_H * 2 + 128);
    backdrop = plat_alloc(GFX_W * GFX_H * 2);
    if (canvas) canvas = (uint16_t*)(((uintptr_t)canvas + 127) & ~(uintptr_t)127);  // whole cache lines, for the PPA
    return canvas && backdrop;
}

void clip_set(int x, int y, int w, int h) {
    cx0 = x < 0 ? 0 : x;
    cy0 = y < 0 ? 0 : y;
    cx1 = x + w > GFX_W ? GFX_W : x + w;
    cy1 = y + h > GFX_H ? GFX_H : y + h;
}
void clip_none(void) { clip_set(0, 0, GFX_W, GFX_H); }

static bool clipped(int* x, int* y, int* w, int* h) {
    int x1 = *x + *w, y1 = *y + *h;
    if (*x < cx0) *x = cx0;
    if (*y < cy0) *y = cy0;
    if (x1 > cx1) x1 = cx1;
    if (y1 > cy1) y1 = cy1;
    *w = x1 - *x;
    *h = y1 - *y;
    return *w > 0 && *h > 0;
}

void fill(int x, int y, int w, int h, rgb_t color) {
    if (!clipped(&x, &y, &w, &h)) return;
    uint16_t c = RGB565(color);
    for (int j = 0; j < h; j++) {
        uint16_t* p = canvas + (y + j) * GFX_W + x;
        for (int i = 0; i < w; i++) p[i] = c;
    }
}

void rect(int x, int y, int w, int h, rgb_t c) {
    fill(x, y, w, 1, c);
    fill(x, y + h - 1, w, 1, c);
    fill(x, y, 1, h, c);
    fill(x + w - 1, y, 1, h, c);
}

void background(int x, int y, int w, int h) {
    if (!clipped(&x, &y, &w, &h)) return;
    for (int j = y; j < y + h; j++) memcpy(canvas + j * GFX_W + x, backdrop + j * GFX_W + x, w * 2);
}

void brackets(int x, int y, int w, int h, rgb_t c) {
    const int s = 12;
    for (int i = 0; i < 4; i++) {
        int bx = i & 1 ? x + w - s : x, by = i & 2 ? y + h - 2 : y;
        fill(bx, by, s, 2, c);
        fill(i & 1 ? x + w - 2 : x, i & 2 ? y + h - s : y, 2, s, c);
    }
}

void panel(int x, int y, int w, int h, bool selected) {
    fill(x, y, w, h, selected ? T.active_bg : T.bar);
    rect(x, y, w, h, T.rule);
    if (selected) brackets(x, y, w, h, T.primary);
}

static void blend(int x, int y, rgb_t c, int a) {
    if (x < cx0 || x >= cx1 || y < cy0 || y >= cy1 || a <= 0) return;
    uint16_t* p = canvas + y * GFX_W + x;
    if (a >= 255) {
        *p = RGB565(c);
        return;
    }
    uint32_t d = *p;
    rgb_t    o = ((d & 0xF800) << 8) | ((d & 0x07E0) << 5) | ((d & 0x1F) << 3);
    *p         = RGB565(mix(o, c, a));
}

// ---- icons: strokes in a box of 24 x 24 units; 99 lifts the pen ----

#define UP 99, 99
static const float P_CROSS[]    = {4, 4, 20, 20, UP, 20, 4, 4, 20};
static const float P_TRIANGLE[] = {12, 3.5f, 21, 20, 3, 20, 12, 3.5f};
static const float P_SQUARE[]   = {4, 4, 20, 4, 20, 20, 4, 20, 4, 4};
static const float P_CIRCLE[]   = {21, 12, 20.3f, 15.4f, 18.4f, 18.4f, 15.4f, 20.3f, 12, 21, 8.6f, 20.3f, 5.6f, 18.4f, 3.7f, 15.4f,
                                   3, 12, 3.7f, 8.6f, 5.6f, 5.6f, 8.6f, 3.7f, 12, 3, 15.4f, 3.7f, 18.4f, 5.6f, 20.3f, 8.6f, 21, 12};
static const float P_CLOUD[]    = {7, 19, 4, 18, 2.6f, 15, 3.4f, 12, 6.4f, 10, 7.5f, 7, 10, 5.2f, 13, 5, 16, 6.5f, 18, 9.6f,
                                   20.6f, 11, 21.8f, 14, 20.6f, 17.4f, 17.5f, 19, 7, 19};
static const float P_DIAMOND[]  = {12, 2, 22, 12, 12, 22, 2, 12, 12, 2};
static const float P_WIFI[]     = {2, 9, 6, 6.2f, 12, 5, 18, 6.2f, 22, 9, UP, 6, 13.5f, 9, 11.7f, 12, 11.2f, 15, 11.7f, 18, 13.5f,
                                   UP, 11.5f, 18, 12.5f, 18};
static const float P_NO_WIFI[]  = {2, 9, 6, 6.2f, 12, 5, 18, 6.2f, 22, 9, UP, 6, 13.5f, 9, 11.7f, 12, 11.2f, 15, 11.7f, 18, 13.5f,
                                   UP, 11.5f, 18, 12.5f, 18, UP, 3, 3, 21, 21};
static const float P_BOX[]      = {3, 3, 21, 3, 21, 21, 3, 21, 3, 3};
static const float P_BOX_DONE[] = {3, 3, 21, 3, 21, 21, 3, 21, 3, 3, UP, 7, 12, 11, 16.5f, 18, 7.5f};
static const float P_BULLET[]   = {11, 12, 13, 12, UP, 12, 11, 12, 13};
static const float P_LOCK[]     = {5, 11, 19, 11, 19, 21, 5, 21, 5, 11, UP, 8, 11, 8, 6, 10, 3.5f, 14, 3.5f, 16, 6, 16, 11};
#define ICON(p, w) {p, sizeof(p) / sizeof(float), w}
static const struct {
    const float* p;
    int          n;
    float        width;
} icons[] = {
    ICON(P_CROSS, 3),   ICON(P_TRIANGLE, 2.6f), ICON(P_SQUARE, 2.8f), ICON(P_CIRCLE, 2.8f),
    ICON(P_CLOUD, 2.6f), ICON(P_DIAMOND, 2.6f), ICON(P_WIFI, 2.6f),   ICON(P_NO_WIFI, 2.6f),
    ICON(P_BOX, 2.6f),  ICON(P_BOX_DONE, 2.6f), ICON(P_BULLET, 7),    ICON(P_LOCK, 2.6f),
};

void icon(icon_t ic, int x, int y, int size, rgb_t c) {
    const float* p = icons[ic].p;
    int          n = icons[ic].n;
    float        k = size / 24.0f, hw = icons[ic].width * k / 2;
    if (hw < 0.8f) hw = 0.8f;
    for (int j = -1; j <= size; j++)
        for (int i = -1; i <= size; i++) {
            float px = i + 0.5f, py = j + 0.5f, best = 1e9f;
            for (int s = 0; s + 3 < n; s += 2) {
                if (p[s] == 99 || p[s + 2] == 99) continue;
                float ax = p[s] * k, ay = p[s + 1] * k, dx = p[s + 2] * k - ax, dy = p[s + 3] * k - ay;
                float t = ((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy + 1e-6f);
                t       = t < 0 ? 0 : t > 1 ? 1 : t;
                float ex = px - ax - t * dx, ey = py - ay - t * dy, d = ex * ex + ey * ey;
                if (d < best) best = d;
            }
            float a = hw - sqrtf(best) + 0.5f;
            if (a > 0) blend(x + i, y + j, c, a >= 1 ? 255 : (int)(a * 255));
        }
}

void symbol(int key, int x, int y, int size) {
#if ON_TANMATSU
    static const rgb_t caps[6] = {0xE04040, 0xE07A3A, 0xD8C828, 0x78C828, 0x28C0D0, 0xC050E8};
#else
    static const rgb_t caps[6] = {0xD8C828, 0xE07A3A, 0xE04040, 0x78C828, 0x28C0D0, 0xC050E8};
#endif
    int i = key - K_CROSS;
    if (i >= 0 && i < 6) {
        // The caps' colours are for a dark ground
        rgb_t c = caps[i];
        for (int n = 0; n < 12 && contrast(c, T.bar) < 3; n++) c = mix(c, 0x000000, 30);
        icon((icon_t)(IC_CROSS + i), x, y, size, c);
    }
}

// ---- the background pictures of the launcher (components/gui/gui_background.c there) ----

static void line(int x0, int y0, int x1, int y1, rgb_t c) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, err = dx + dy;
    for (;;) {
        fill(x0, y0, 1, 1, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) err += dy, x0 += sx;
        if (e2 <= dx) err += dx, y0 += sy;
    }
}
static void linef(float a, float b, float c, float d, rgb_t col) {
    line((int)lroundf(a), (int)lroundf(b), (int)lroundf(c), (int)lroundf(d), col);
}

static void hexagons(rgb_t faint, rgb_t accent) {
    const float R = 26, DX = 1.7320508f * R, DY = 1.5f * R;
    float       px[6], py[6];
    for (int i = 0; i < 6; i++) {
        float a = (float)M_PI / 3 * i - (float)M_PI / 2;
        px[i]   = R * cosf(a);
        py[i]   = R * sinf(a);
    }
    for (int pass = 0; pass < 2; pass++)
        for (int row = -1; row <= GFX_H / DY + 1; row++)
            for (int col = -1; col <= GFX_W / DX + 1; col++) {
                uint32_t h = (uint32_t)(row + 7) * 73856093u ^ (uint32_t)(col + 7) * 19349663u;
                h ^= h >> 13;
                h *= 0x5bd1e995u;
                h ^= h >> 15;
                if (pass && h % 23) continue;
                float x = col * DX + (row & 1 ? DX / 2 : 0), y = row * DY;
                for (int i = pass ? 0 : 3; i < 6; i++) {
                    int j = (i + 1) % 6;
                    linef(x + px[i], y + py[i], x + px[j], y + py[j], pass ? accent : faint);
                }
            }
}

static void cyberdeck(rgb_t faint, rgb_t accent) {
    float k = fminf(GFX_W / 800.0f, GFX_H / 480.0f);
    float t = BAR_H + 6 * k, b = GFX_H - BAR_H - 6 * k, l = 8 * k, r = GFX_W - 8 * k, c = 18 * k;
    float fr[][2] = {{l + c, t}, {r - c, t}, {r, t + c}, {r, b - c}, {r - c, b}, {l + c, b}, {l, b - c}, {l, t + c}};
    for (int i = 0; i < 8; i++) linef(fr[i][0], fr[i][1], fr[(i + 1) % 8][0], fr[(i + 1) % 8][1], faint);
    float d = 5 * k, cc = c - d * 0.4142f, s = 7 * k, x0 = l + d, x1 = r - d, y0 = t + d, y1 = b - d;
    float ys = y0 + (y1 - y0) * 0.38f;
    float in[][2] = {{x0 + cc, y0}, {x1 - cc, y0}, {x1, y0 + cc}, {x1, y1 - cc}, {x1 - cc, y1},
                     {x0 + s + cc, y1}, {x0 + s, y1 - cc}, {x0 + s, ys + s}, {x0, ys}, {x0, y0 + cc}};
    for (int i = 0; i < 10; i++) linef(in[i][0], in[i][1], in[(i + 1) % 10][0], in[(i + 1) % 10][1], accent);
    const float tabs[] = {0.12f, 0.58f, 0.68f};
    for (int i = 0; i < 3; i++) {
        fill(l - 5 * k, t + (b - t) * tabs[i], 4 * k, 14 * k, accent);
        if (i) fill(r + k, t + (b - t) * tabs[i], 4 * k, 14 * k, accent);
    }
    for (int i = 0; i < 6; i++) {
        float y = b - c - 14 * k - i * 6 * k;
        fill(l + 14 * k, y, 24 * k, 2 * k, faint);
        fill(r - 34 * k, y, 24 * k, 2 * k, faint);
    }
}

#if !ON_TANMATSU
#include "why_front_art.h"
static int art16(const uint8_t* p) { return (int16_t)(p[0] | p[1] << 8); }

// The moon, its rings and the head of the badge's front panel, running on across the screen
static void front_panel(rgb_t solid, rgb_t stroke) {
    const float k = GFX_W / 71.93f / WHY_FRONT_UNITS_PER_MM, ox = GFX_W / 2.0f, oy = GFX_H / 2.0f;
    enum { EDGES = 4096, CROSS = 96 };
    float(*e)[4] = plat_alloc(sizeof(float[EDGES][4]));
    int n        = 0;
    if (!e) return;
    for (size_t at = 0; at + 6 <= sizeof(why_front_fill);) {
        int count = why_front_fill[at] | why_front_fill[at + 1] << 8;
        int x = art16(why_front_fill + at + 2), y = art16(why_front_fill + at + 4);
        at += 6;
        for (int i = 1; i < count && at + 2 <= sizeof(why_front_fill); i++, at += 2) {
            int nx = x + (int8_t)why_front_fill[at], ny = y + (int8_t)why_front_fill[at + 1];
            if (ny != y && n < EDGES) {
                e[n][0] = ox + x * k, e[n][1] = oy + y * k, e[n][2] = ox + nx * k, e[n][3] = oy + ny * k;
                n++;
            }
            x = nx, y = ny;
        }
    }
    for (int row = 0; row < GFX_H; row++) {
        float sy = row + 0.5f, xs[CROSS];
        int   m  = 0;
        for (int i = 0; i < n && m < CROSS; i++)
            if ((sy >= e[i][1]) != (sy >= e[i][3]))
                xs[m++] = e[i][0] + (sy - e[i][1]) * (e[i][2] - e[i][0]) / (e[i][3] - e[i][1]);
        for (int a = 1; a < m; a++) {
            float v = xs[a];
            int   b = a - 1;
            while (b >= 0 && xs[b] > v) xs[b + 1] = xs[b], b--;
            xs[b + 1] = v;
        }
        for (int a = 0; a + 1 < m; a += 2) {
            int x0 = (int)lroundf(xs[a]);
            fill(x0, row, (int)lroundf(xs[a + 1]) - x0, 1, solid);
        }
    }
    free(e);
    for (size_t at = 0; at + 6 <= sizeof(why_front_lines);) {
        int count = why_front_lines[at] | why_front_lines[at + 1] << 8;
        int x = art16(why_front_lines + at + 2), y = art16(why_front_lines + at + 4);
        at += 6;
        for (int i = 1; i < count && at + 2 <= sizeof(why_front_lines); i++, at += 2) {
            int nx = x + (int8_t)why_front_lines[at], ny = y + (int8_t)why_front_lines[at + 1];
            linef(ox + x * k, oy + y * k, ox + nx * k, oy + ny * k, stroke);
            x = nx, y = ny;
        }
    }
}
#endif

void background_build(int strength) {  // strength in percent; 100 = as strong as in the launcher
    clip_none();
    fill(0, 0, GFX_W, GFX_H, T.bg);
    rgb_t faint  = mix(T.bg, T.fg, (T.pattern == 2 ? 50 : 28) * strength / 100);
    rgb_t accent = mix(T.bg, T.primary, 90 * strength / 100);
    switch (strength > 0 ? T.pattern : 0) {
        case 1: hexagons(faint, accent); break;
        case 2: cyberdeck(faint, accent); break;
        case 3:
            for (int i = 0, x = 20; x < GFX_W; x += 40, i++)
                fill(x, 0, 1, GFX_H, mix(T.bg, T.fg, (i % 4 ? 14 : 30) * strength / 100));
            for (int i = 0, y = 20; y < GFX_H; y += 40, i++)
                fill(0, y, GFX_W, 1, mix(T.bg, T.fg, (i % 4 ? 14 : 30) * strength / 100));
            break;
#if !ON_TANMATSU
        case 4: front_panel(mix(T.bg, T.fg, 45 * strength / 100), mix(T.bg, T.fg, 70 * strength / 100)); break;
#endif
        default: break;
    }
    memcpy(backdrop, canvas, GFX_W * GFX_H * 2);
}

void clip_get(int* x0, int* y0, int* x1, int* y1) { *x0 = cx0, *y0 = cy0, *x1 = cx1, *y1 = cy1; }
