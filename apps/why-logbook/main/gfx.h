// Drawing on the canvas, the fonts and the theme
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "device.h"

typedef uint32_t rgb_t;  // 0xRRGGBB
#define RGB565(c) ((uint16_t)((((c) >> 8) & 0xF800) | (((c) >> 5) & 0x07E0) | (((c) >> 3) & 0x001F)))

extern uint16_t* canvas;
bool gfx_init(void);

// ---- theme ----

typedef struct {
    rgb_t   fg, bg, active_fg, active_bg, primary, secondary, tertiary;  // the launcher's palette
    rgb_t   h1, h2, link;  // primary, secondary and tertiary as text: the text colour when they are unreadable
    rgb_t   dim, bar, glow, rule;
    bool    fancy;         // WHY2025: the decorated header and footer
    uint8_t pattern;       // background, as in launcher_theme_t
} theme_t;
extern theme_t T;

extern const char* const theme_names[];
extern const int         theme_count;
extern const char* const accent_names[];
extern const int         accent_count;
extern const char* const pattern_names[];
extern const int         pattern_count;

rgb_t mix(rgb_t a, rgb_t b, int part);  // part 0 = a, 255 = b
float contrast(rgb_t a, rgb_t b);
// theme: 0 = the launcher's; accent: 0 = the theme's; pattern: 0 = the launcher's, else pattern + 1
void  theme_apply(int theme, int accent, int pattern, int strength);

// ---- shapes ----

void clip_set(int x, int y, int w, int h);
void clip_none(void);
void fill(int x, int y, int w, int h, rgb_t c);
void rect(int x, int y, int w, int h, rgb_t c);       // outline, 1 px
void background(int x, int y, int w, int h);          // the background pattern
void brackets(int x, int y, int w, int h, rgb_t c);   // corner brackets around what is selected
void panel(int x, int y, int w, int h, bool selected);
// Anti-aliased lines through points, in a size x size box of 24 units: the symbols and icons
typedef enum {
    IC_CROSS, IC_TRIANGLE, IC_SQUARE, IC_CIRCLE, IC_CLOUD, IC_DIAMOND,  // as K_CROSS ...
    IC_WIFI, IC_NO_WIFI, IC_BOX, IC_BOX_DONE, IC_BULLET, IC_LOCK,
} icon_t;
void icon(icon_t ic, int x, int y, int size, rgb_t c);
void symbol(int key, int x, int y, int size);  // K_CROSS..K_DIAMOND in the colour on the key cap

// ---- text ----

#define BOLD   1
#define ITALIC 2

typedef enum { FAM_UI, FAM_READ, FAM_SOURCE } fam_t;
typedef struct {
    uint8_t fam, style, size;  // size in px
} font_t;
#define UI(size_)  ((font_t){FAM_UI, 0, (size_)})
#define UIB(size_) ((font_t){FAM_UI, BOLD, (size_)})

bool        fonts_init(void);
int         fonts_count(void);          // the built-in ones and those in fonts/ next to the notes
const char* fonts_name(int i);
int         fonts_find(const char* name);  // 0 when there is none
void        fonts_select(int reading, int source, bool smooth);

int  font_ascent(font_t f);
int  font_height(font_t f);             // ascent + descent
int  glyph_w(font_t f, uint32_t cp);
int  text_w(font_t f, const char* s, int len);                      // len < 0: to the NUL
int  text(int x, int y, font_t f, const char* s, int len, rgb_t c); // y = top; returns the x after it
int  text_fit(int x, int y, int w, font_t f, const char* s, rgb_t c);  // cut off with "..."
int  text_right(int x, int y, font_t f, const char* s, rgb_t c);    // ends at x; returns where it starts
int  text_wrap(int x, int y, int w, font_t f, const char* s, rgb_t c, int line_h);  // returns the y after it

uint32_t utf8_next(const char** s);
int      utf8_put(char* out, uint32_t cp);  // returns the length, 1..4
