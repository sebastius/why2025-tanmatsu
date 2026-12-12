#pragma once
#include <stdint.h>

typedef struct {
    const char* name;
    uint32_t    bg, fg, cursor, selection;  // RGB888
    uint32_t    accent, dim, bar_bg, bar_fg, warn;
    uint32_t    ansi[16];
} theme_t;

extern const theme_t themes[];
extern const int     themes_count;
