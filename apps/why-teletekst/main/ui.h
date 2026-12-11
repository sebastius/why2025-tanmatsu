#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "bsp/input.h"
#include "font.h"
#include "theme.h"

typedef enum { UK_NONE, UK_NAV, UK_CHAR } ukey_type_t;

typedef struct {
    ukey_type_t                type;
    bsp_input_navigation_key_t nav;   // UK_NAV
    uint32_t                   cp;    // UK_CHAR: codepoint
    char                       ascii; // UK_CHAR: plain ASCII (without AltGr), 0 if none
    uint32_t                   mods;  // BSP_INPUT_MODIFIER_*
} ukey_t;

// Wait up to timeout_ms for a key (with auto-repeat for held keys).
bool ui_get_key(ukey_t* k, uint32_t timeout_ms);
void ui_input_init(void);

// Symbol key index 0..5 for F1..F6 navigation keys, else -1
int ui_symbol_index(const ukey_t* k);
bool ui_is_back(const ukey_t* k);  // Esc or the cross (F1)
bool ui_is_enter(const ukey_t* k);

const theme_t* ui_theme(void);
extern const theme_t* ui_theme_override;  // when set: used instead of the menu theme
const font_t*  ui_font(void);   // 12x24
const font_t*  ui_small(void);  // 8x16

#define UI_HEADER_H 40
#define UI_FOOTER_H 48

// Status text shown at the right of the header (e.g. WiFi state)
extern const char* (*ui_status_text)(void);

// Symbol keys in the order printed on the keyboard, left to right: square, triangle, cross, circle, cloud, diamond.
extern const int ui_symbol_order[6];

// Draw the background, header and footer. hints[i] = label for symbol key i (NULL = none).
void ui_frame(const char* title, const char* const hints[6], const char* enter_hint);

typedef struct {
    const char* text;
    const char* detail;  // dim, right aligned (may be NULL)
} ui_item_t;

// List: returns 'E' for Enter, 0..5 for a symbol key, -1 for Esc/back (cross = back unless hints[0] is set).
int  ui_list(const char* title, const ui_item_t* items, int count, int* selected, const char* const hints[6],
             const char* enter_hint, const char* empty_text);
// Optional: called with the highlighted index whenever it changes, for the next ui_list call only.
extern void (*ui_list_on_move)(int selected);
bool ui_input(const char* title, const char* prompt, char* buf, int len, bool masked);
void ui_message(const char* title, const char* text);
void ui_settings_screen(void);  // this app's settings: rotate with the badge
bool ui_confirm(const char* title, const char* text);
void ui_busy(const char* title, const char* text);
// Wrapped text inside a box; returns the y after it.
int  ui_wrap_text(int x, int y, int w, const font_t* f, const char* text, uint16_t color);
