#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    const char*     name;
    uint8_t         w, h, bytes_per_row;
    uint16_t        count;
    const uint16_t* codepoints;  // sorted
    const uint8_t*  bitmaps;     // count * h * bytes_per_row, MSB first
} font_t;

extern const font_t* const fonts[];
extern const int           fonts_count;

// Inflate the packed font tables into PSRAM (fonts_packed.c). Before the first text; gfx_init calls it.
bool fonts_unpack(void);

// Glyph bitmap for a codepoint, or the replacement glyph when the font lacks it.
const uint8_t* font_glyph(const font_t* font, uint32_t codepoint);
