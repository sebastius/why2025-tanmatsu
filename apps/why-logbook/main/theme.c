// The colours: the launcher's theme (main/common/theme*.c there), or one of our own choice.
#include <math.h>
#include "gfx.h"
#include "plat.h"

theme_t T;

typedef struct {
    rgb_t c[7];  // fg, bg, active fg, active bg, primary, secondary, tertiary
} palette_t;

static const palette_t TERMINAL = {{0x39FF7A, 0x040A06, 0xC8FFD8, 0x0C2A16, 0x39FF7A, 0xFFB000, 0x00E5FF}};
static const palette_t NEON     = {{0x00F0FF, 0x0D0221, 0xFFFFFF, 0x2A0B4A, 0xFF2BD6, 0x00F0FF, 0xFFE600}};
static const palette_t AMBER    = {{0xFFB000, 0x0C0700, 0xFFE2A8, 0x2E1D00, 0xFFB000, 0xFF6A00, 0xFFF1C2}};
static const palette_t DARK     = {{0xFFFFFF, 0x000000, 0xFFFFFF, 0x000000, 0x71B7B4, 0xCFED58, 0xFE6158}};
static const palette_t PAPER    = {{0x2B2620, 0xF4EFE4, 0x2B2620, 0xE6DDCB, 0x8A3B12, 0x1F5C4D, 0x1D4E89}};

#define COLOR_BLACK 0x340132  // the launcher's "Black" is the foreground of its light theme

const char* const theme_names[] = {"Follow launcher", "Terminal",    "Neon",  "Amber CRT", "Black",
                                   "Purple",          "Blue",        "Green", "Light",     "Paper"};
const int         theme_count   = sizeof(theme_names) / sizeof(theme_names[0]);

const char* const  accent_names[] = {"From theme", "Red", "Green", "Blue", "Purple", "Yellow", "Orange", "Gold", "Cyan"};
static const rgb_t accents[]      = {0, 0xC62828, 0x2E7D32, 0x283593, 0x6A1B9A, 0xFFEB3B, 0xEF6C00, 0xD4A537, 0x00E5FF};
const int          accent_count   = sizeof(accent_names) / sizeof(accent_names[0]);

const char* const pattern_names[] = {"Follow launcher", "Plain", "Hexagons", "Cyberdeck", "Grid", "Front panel"};
#if ON_TANMATSU
const int pattern_count = 5;
#else
const int pattern_count = 6;
#endif

// ---- colour math, as in the launcher's theme_derive.c ----

typedef struct {
    float h, s, l;
} hsl_t;

static hsl_t to_hsl(rgb_t c) {
    float r = ((c >> 16) & 255) / 255.0f, g = ((c >> 8) & 255) / 255.0f, b = (c & 255) / 255.0f;
    float max = fmaxf(r, fmaxf(g, b)), min = fminf(r, fminf(g, b)), d = max - min;
    hsl_t o = {0, 0, (max + min) / 2};
    if (d > 0) {
        o.s = d / (1 - fabsf(2 * o.l - 1));
        if (max == r) o.h = 60 * fmodf((g - b) / d + 6, 6);
        else if (max == g) o.h = 60 * ((b - r) / d + 2);
        else o.h = 60 * ((r - g) / d + 4);
    }
    return o;
}

static uint32_t byte(float v) { return (uint32_t)lroundf(fminf(fmaxf(v, 0), 1) * 255); }

static rgb_t from_hsl(hsl_t i) {
    float c = (1 - fabsf(2 * i.l - 1)) * i.s, x = c * (1 - fabsf(fmodf(i.h / 60, 2) - 1)), m = i.l - c / 2;
    float r = 0, g = 0, b = 0;
    if (i.h < 60) r = c, g = x;
    else if (i.h < 120) r = x, g = c;
    else if (i.h < 180) g = c, b = x;
    else if (i.h < 240) g = x, b = c;
    else if (i.h < 300) r = x, b = c;
    else r = c, b = x;
    return byte(r + m) << 16 | byte(g + m) << 8 | byte(b + m);
}

static float channel(uint32_t v) {
    float c = v / 255.0f;
    return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
}
static float luminance(rgb_t c) {
    return 0.2126f * channel((c >> 16) & 255) + 0.7152f * channel((c >> 8) & 255) + 0.0722f * channel(c & 255);
}

float contrast(rgb_t a, rgb_t b) {
    float la = luminance(a), lb = luminance(b);
    return la > lb ? (la + 0.05f) / (lb + 0.05f) : (lb + 0.05f) / (la + 0.05f);
}

rgb_t mix(rgb_t a, rgb_t b, int part) {
    int r = (((a >> 16) & 255) * (255 - part) + ((b >> 16) & 255) * part) / 255;
    int g = (((a >> 8) & 255) * (255 - part) + ((b >> 8) & 255) * part) / 255;
    int l = ((a & 255) * (255 - part) + (b & 255) * part) / 255;
    return r << 16 | g << 8 | l;
}

static rgb_t with_contrast(rgb_t c, rgb_t a, rgb_t b, float min, bool darker) {
    hsl_t h = to_hsl(c);
    while (contrast(c, a) < min || contrast(c, b) < min) {
        if (darker ? h.l <= 0 : h.l >= 1) break;
        h.l = darker ? fmaxf(h.l - 0.01f, 0) : fminf(h.l + 0.01f, 1);
        c   = from_hsl(h);
    }
    return c;
}

static rgb_t tinted(hsl_t h, float max_s, float l) { return from_hsl((hsl_t){h.h, fminf(h.s, max_s), l}); }

static palette_t derive(rgb_t base, bool dark) {
    if (dark && base == COLOR_BLACK) return DARK;
    hsl_t     h = to_hsl(base);
    palette_t p;
    if (dark) {
        p = (palette_t){{0, tinted(h, 0.15f, 0.06f), 0, tinted(h, 0.15f, 0.14f), 0x71B7B4, 0xCFED58, 0xFE6158}};
    } else {
        p = (palette_t){{0, 0xEEEAEE, 0, 0xFFFFFF, 0x01BC99, 0xFFCF53, 0xFF017F}};
    }
    p.c[0] = p.c[2] = with_contrast(base, p.c[1], p.c[3], 7, !dark);
    return p;
}

// ---- background picture: gfx.c ----
void background_build(int strength);

static rgb_t readable(rgb_t c, const palette_t* p) {
    return contrast(c, p->c[1]) >= 4.5f && contrast(c, p->c[3]) >= 4.5f ? c : p->c[0];
}

void theme_apply(int theme, int accent, int pattern, int strength) {
    launcher_theme_t l = {.style = 1, .pattern = 4};
    plat_launcher_theme(&l);
    palette_t p;
    bool      fancy = !ON_TANMATSU;
    switch (theme) {
        case 1: p = TERMINAL; break;
        case 2: p = NEON; break;
        case 3: p = AMBER; break;
        case 4: p = DARK; break;
        case 5: p = derive(0x6A1B9A, true); break;
        case 6: p = derive(0x283593, true); break;
        case 7: p = derive(0x2E7D32, true); break;
        case 8: p = derive(COLOR_BLACK, false); break;
        case 9: p = PAPER; break;
        default:
            fancy = l.style != 0;
            if (l.style == 1) p = TERMINAL;
            else if (l.style == 2) p = NEON;
            else if (l.style == 3) p = AMBER;
            else {
                p = derive(l.base ? l.base & 0xFFFFFF : COLOR_BLACK, l.dark);
                if (l.accent && !accent) p.c[4] = with_contrast(l.accent & 0xFFFFFF, p.c[1], p.c[3], 3, !l.dark);
            }
    }
    bool dark = luminance(p.c[1]) < 0.2f;
    if (accent > 0 && accent < accent_count) p.c[4] = with_contrast(accents[accent], p.c[1], p.c[3], 3, !dark);
    // The launcher's black theme marks what is selected with a border only; here it is also a bar behind text
    if (p.c[3] == p.c[1]) p.c[3] = mix(p.c[1], p.c[4], 56);

    T = (theme_t){.fg = p.c[0], .bg = p.c[1], .active_fg = p.c[2], .active_bg = p.c[3],
                  .primary = p.c[4], .secondary = p.c[5], .tertiary = p.c[6]};
    T.h1   = readable(p.c[4], &p);
    T.h2   = readable(p.c[5], &p);
    T.link = readable(p.c[6], &p);
    int part = 158;
    do {
        T.dim = mix(T.bg, T.fg, part);
        part += 5;
    } while (part <= 255 && (contrast(T.dim, T.bg) < 4.6f || contrast(T.dim, T.active_bg) < 4.5f));
    T.bar     = mix(T.bg, T.fg, 18);
    T.glow    = mix(T.bg, T.primary, 90);
    T.rule    = mix(T.bg, T.fg, 76);
    T.fancy   = fancy;
    T.pattern = pattern > 0 ? pattern - 1 : l.pattern;
    if (T.pattern >= pattern_count - 1) T.pattern = 0;
    background_build(strength);
}
