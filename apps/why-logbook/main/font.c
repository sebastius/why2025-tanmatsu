// Text from TrueType fonts: the built-in ones, and the .ttf files in fonts/ next to the notes. A glyph is drawn
// once per size and kept in PSRAM.
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gfx.h"
#include "plat.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#define STBTT_malloc(x, u) ((void)(u), plat_alloc(x))
#define STBTT_free(x, u)   ((void)(u), free(x))
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_truetype.h"
#pragma GCC diagnostic pop

#define EMBED(n) extern const uint8_t n##_ttf[] asm("_binary_" #n "_ttf_start")
EMBED(atkinson_r); EMBED(atkinson_b); EMBED(atkinson_i);
EMBED(chakra_r);   EMBED(chakra_b);
EMBED(literata_r); EMBED(literata_b); EMBED(literata_i);
EMBED(jetbrains_r); EMBED(jetbrains_b);

typedef struct {
    bool           ok;
    stbtt_fontinfo info;
    int            ascent, descent;  // font units
    float          em;               // scale for 1 px
} face_t;

#define FAMILIES  16
#define BUILT_IN  4
typedef struct {
    char   name[40];
    face_t face[3];  // regular, bold, italic; without one, it is made from the regular face
} family_t;
static family_t* fam;
static int       fam_count;
static int       selected[3] = {1, 0, 3};  // FAM_UI, FAM_READ, FAM_SOURCE
static bool      smooth = true;

static bool face_load(face_t* f, const uint8_t* data) {
    f->ok = stbtt_InitFont(&f->info, data, stbtt_GetFontOffsetForIndex(data, 0)) != 0;
    if (!f->ok) return false;
    int gap;
    stbtt_GetFontVMetrics(&f->info, &f->ascent, &f->descent, &gap);
    f->em = stbtt_ScaleForMappingEmToPixels(&f->info, 1);
    return true;
}

static void add(const char* name, const uint8_t* r, const uint8_t* b, const uint8_t* i) {
    family_t* f = &fam[fam_count];
    if (!face_load(&f->face[0], r)) return;
    if (b) face_load(&f->face[1], b);
    if (i) face_load(&f->face[2], i);
    snprintf(f->name, sizeof(f->name), "%s", name);
    fam_count++;
}

bool fonts_init(void) {
    fam = plat_alloc(FAMILIES * sizeof(family_t));
    if (!fam) return false;
    add("Atkinson Hyperlegible", atkinson_r_ttf, atkinson_b_ttf, atkinson_i_ttf);
    add("Chakra Petch", chakra_r_ttf, chakra_b_ttf, NULL);
    add("Literata", literata_r_ttf, literata_b_ttf, literata_i_ttf);
    add("JetBrains Mono", jetbrains_r_ttf, jetbrains_b_ttf, NULL);
    if (fam_count != BUILT_IN) return false;

    char dir[96];
    snprintf(dir, sizeof(dir), "%s/fonts", plat_notes_dir());
    DIR* d = opendir(dir);
    for (struct dirent* e; d && fam_count < FAMILIES && (e = readdir(d));) {
        const char* dot = strrchr(e->d_name, '.');
        if (e->d_name[0] == '.' || !dot || strcasecmp(dot, ".ttf")) continue;
        char path[400];
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        FILE* f = fopen(path, "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        rewind(f);
        uint8_t* data = size > 1000 && size < 2 * 1024 * 1024 ? plat_alloc(size) : NULL;
        int      had  = fam_count;
        if (data && fread(data, 1, size, f) == (size_t)size) {
            char name[40];
            snprintf(name, sizeof(name), "%.*s", (int)(dot - e->d_name) < 39 ? (int)(dot - e->d_name) : 39, e->d_name);
            add(name, data, NULL, NULL);
        }
        if (fam_count == had) free(data);
        fclose(f);
    }
    if (d) closedir(d);
    return true;
}

int         fonts_count(void) { return fam_count; }
const char* fonts_name(int i) { return i >= 0 && i < fam_count ? fam[i].name : ""; }
int         fonts_find(const char* name) {
    for (int i = 0; i < fam_count; i++)
        if (!strcmp(fam[i].name, name)) return i;
    return 0;
}

// ---- glyphs ----

typedef struct glyph {
    struct glyph* next;
    uint64_t      key;
    int16_t       x, y, w, h;  // y from the baseline
    int16_t       advance;
    uint8_t       px[];
} glyph_t;

#define BUCKETS   1024
#define CACHE_MAX (3 * 1024 * 1024)
static glyph_t** bucket;
static size_t    cache_bytes;
// The advances of plain ASCII, by far the most asked for (wrapping the lines of a note)
static struct {
    font_t  f;
    bool    used;
    int16_t w[128];
} ascii[8];
static int ascii_next;

static void cache_clear(void) {
    for (int i = 0; bucket && i < BUCKETS; i++)
        for (glyph_t *g = bucket[i], *n; g; g = n) n = g->next, free(g);
    if (bucket) memset(bucket, 0, BUCKETS * sizeof(*bucket));
    cache_bytes = 0;
}

void fonts_select(int reading, int source, bool smooth_) {
    selected[FAM_READ]   = reading >= 0 && reading < fam_count ? reading : 0;
    selected[FAM_SOURCE] = source >= 0 && source < fam_count ? source : 3;
    smooth               = smooth_;
    cache_clear();
    memset(ascii, 0, sizeof(ascii));
}

static const face_t* face_of(int family, int style, bool* fake_bold) {
    const family_t* f = &fam[family];
    *fake_bold        = false;
    if (style & BOLD) {
        if (f->face[1].ok) return &f->face[1];
        *fake_bold = true;
    }
    if ((style & ITALIC) && f->face[2].ok) return &f->face[2];
    return &f->face[0];
}
static bool slanted(int family, int style) {  // italic made by slanting another face
    return (style & ITALIC) && !(fam[family].face[2].ok && !((style & BOLD) && fam[family].face[1].ok));
}

static const glyph_t* glyph(font_t f, uint32_t cp) {
    if (!bucket && !(bucket = plat_alloc(BUCKETS * sizeof(*bucket)))) return NULL;
    uint64_t key = (uint64_t)selected[f.fam] << 48 | (uint64_t)f.style << 40 | (uint64_t)f.size << 32 | cp;
    uint32_t h   = (cp * 31 + f.size * 7 + f.style * 131 + selected[f.fam] * 257) % BUCKETS;
    for (glyph_t* g = bucket[h]; g; g = g->next)
        if (g->key == key) return g;
    if (cache_bytes > CACHE_MAX) cache_clear();

    // The font's own glyph, else another font's, else its "missing" box
    bool          fake;
    const face_t* fc    = face_of(selected[f.fam], f.style, &fake);
    int           index = stbtt_FindGlyphIndex(&fc->info, cp);
    for (int i = 0; !index && i < BUILT_IN; i++) {
        bool          fk;
        const face_t* alt = face_of(i, f.style, &fk);
        if ((index = stbtt_FindGlyphIndex(&alt->info, cp))) fc = alt, fake = fk;
    }
    float s = fc->em * f.size;
    int   adv, lsb, x0, y0, x1, y1;
    stbtt_GetGlyphHMetrics(&fc->info, index, &adv, &lsb);
    stbtt_GetGlyphBitmapBox(&fc->info, index, s, s, &x0, &y0, &x1, &y1);
    int w = x1 - x0, hh = y1 - y0;
    if (w < 0 || hh < 0 || cp == ' ' || cp == 0xA0) w = hh = 0;
    glyph_t* g = plat_alloc(sizeof(glyph_t) + (size_t)(w + 1) * hh);
    if (!g) return NULL;
    *g = (glyph_t){.key = key, .x = x0, .y = y0, .w = w + (fake && w), .h = hh, .advance = (int)lroundf(adv * s)};
    if (w && hh) {
        int stride = g->w;
        stbtt_MakeGlyphBitmap(&fc->info, g->px, w, hh, stride, s, s, index);
        if (fake)
            for (int j = 0; j < hh; j++)
                for (int i = w; i > 0; i--) {
                    uint8_t* p = g->px + j * stride + i;
                    if (i == w) *p = 0;
                    if (p[-1] > *p) *p = p[-1];
                }
        if (!smooth)
            for (int i = 0; i < stride * hh; i++) g->px[i] = g->px[i] > 110 ? 255 : 0;
    }
    g->next   = bucket[h];
    bucket[h] = g;
    cache_bytes += sizeof(glyph_t) + (size_t)(w + 1) * hh;
    return g;
}

int font_ascent(font_t f) {
    const face_t* fc = &fam[selected[f.fam]].face[0];
    return (int)lroundf(fc->ascent * fc->em * f.size);
}
int font_height(font_t f) {
    const face_t* fc = &fam[selected[f.fam]].face[0];
    return (int)lroundf((fc->ascent - fc->descent) * fc->em * f.size);
}

int glyph_w(font_t f, uint32_t cp) {
    if (cp < 128) {
        for (int i = 0; i < 8; i++)
            if (ascii[i].used && !memcmp(&ascii[i].f, &f, sizeof(f))) {
                if (ascii[i].w[cp] < 0) {
                    const glyph_t* g = glyph(f, cp);
                    ascii[i].w[cp]   = g ? g->advance : 0;
                }
                return ascii[i].w[cp];
            }
        int i         = ascii_next++ % 8;
        ascii[i].f    = f;
        ascii[i].used = true;
        memset(ascii[i].w, 0xFF, sizeof(ascii[i].w));
        return glyph_w(f, cp);
    }
    const glyph_t* g = glyph(f, cp);
    return g ? g->advance : 0;
}

uint32_t utf8_next(const char** s) {
    const uint8_t* p = (const uint8_t*)*s;
    uint32_t       c = *p++;
    int            n = 0;
    if (c >= 0xF0) c &= 0x07, n = 3;
    else if (c >= 0xE0) c &= 0x0F, n = 2;
    else if (c >= 0xC0) c &= 0x1F, n = 1;
    while (n-- > 0 && (*p & 0xC0) == 0x80) c = c << 6 | (*p++ & 0x3F);
    *s = (const char*)p;
    return c;
}

int utf8_put(char* out, uint32_t c) {
    if (c < 0x80) return out[0] = c, 1;
    if (c < 0x800) return out[0] = 0xC0 | c >> 6, out[1] = 0x80 | (c & 63), 2;
    if (c < 0x10000) return out[0] = 0xE0 | c >> 12, out[1] = 0x80 | (c >> 6 & 63), out[2] = 0x80 | (c & 63), 3;
    return out[0] = 0xF0 | c >> 18, out[1] = 0x80 | (c >> 12 & 63), out[2] = 0x80 | (c >> 6 & 63),
           out[3] = 0x80 | (c & 63), 4;
}

int text_w(font_t f, const char* s, int len) {
    if (len < 0) len = strlen(s);
    int w = 0;
    for (const char* end = s + len; s < end;) w += glyph_w(f, utf8_next(&s));
    return w;
}

extern uint16_t* canvas;
static int       tx0, ty0, tx1, ty1;
void             clip_get(int* x0, int* y0, int* x1, int* y1);

int text(int x, int y, font_t f, const char* s, int len, rgb_t color) {
    if (len < 0) len = strlen(s);
    clip_get(&tx0, &ty0, &tx1, &ty1);
    int      base = y + font_ascent(f);
    bool     lean = slanted(selected[f.fam], f.style);
    uint16_t full = RGB565(color);
    uint32_t cr = (color >> 19) & 31, cg = (color >> 10) & 63, cb = (color >> 3) & 31;
    for (const char* end = s + len; s < end;) {
        const glyph_t* g = glyph(f, utf8_next(&s));
        if (!g) continue;
        for (int j = 0; j < g->h; j++) {
            int py = base + g->y + j;
            if (py < ty0 || py >= ty1) continue;
            int            px  = x + g->x + (lean ? (base - py) / 5 : 0);
            uint16_t*      dst = canvas + py * GFX_W;
            const uint8_t* src = g->px + j * g->w;
            for (int i = 0; i < g->w; i++) {
                int a = src[i], qx = px + i;
                if (!a || qx < tx0 || qx >= tx1) continue;
                if (a == 255) {
                    dst[qx] = full;
                    continue;
                }
                uint32_t d = dst[qx], r = d >> 11, gr = (d >> 5) & 63, b = d & 31, n = 255 - a;
                r       = (r * n + cr * a + 127) / 255;
                gr      = (gr * n + cg * a + 127) / 255;
                b       = (b * n + cb * a + 127) / 255;
                dst[qx] = r << 11 | gr << 5 | b;
            }
        }
        x += g->advance;
    }
    return x;
}

int text_fit(int x, int y, int w, font_t f, const char* s, rgb_t c) {
    if (text_w(f, s, -1) <= w) return text(x, y, f, s, -1, c);
    int         dots = text_w(f, "\xE2\x80\xA6", -1), used = 0;
    const char* p = s;
    while (*p) {
        const char* q = p;
        int         a = glyph_w(f, utf8_next(&q));
        if (used + a + dots > w) break;
        used += a;
        p = q;
    }
    x = text(x, y, f, s, p - s, c);
    return text(x, y, f, "\xE2\x80\xA6", -1, c);
}

int text_right(int x, int y, font_t f, const char* s, rgb_t c) {
    x -= text_w(f, s, -1);
    text(x, y, f, s, -1, c);
    return x;
}

int text_wrap(int x, int y, int w, font_t f, const char* s, rgb_t c, int line_h) {
    while (*s) {
        const char *p = s, *brk = NULL;
        int         used = 0;
        while (*p && *p != '\n') {
            if (*p == ' ') brk = p;
            const char* q = p;
            int         a = glyph_w(f, utf8_next(&q));
            if (used + a > w && p > s) break;
            used += a;
            p = q;
        }
        if (*p && *p != '\n' && *p != ' ' && brk) p = brk;
        text(x, y, f, s, p - s, c);
        y += line_h;
        s = p;
        if (*s == ' ' || *s == '\n') s++;
    }
    return y;
}
