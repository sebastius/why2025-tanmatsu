#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "font.h"
#include "theme.h"
#include "ui.h"

typedef struct term term_t;
typedef void (*term_output_fn)(const char* data, size_t len, void* user);

term_t* term_create(int cols, int rows, int scrollback, term_output_fn out, void* user);
void    term_destroy(term_t* t);
void    term_set_bell(term_t* t, void (*fn)(void* user), void* user);
void    term_feed(term_t* t, const char* data, size_t len);
void    term_resize(term_t* t, int cols, int rows);
// Send a key to the program in the terminal. Returns false if the key means nothing here.
bool    term_key(term_t* t, const ukey_t* k);
void    term_paste(term_t* t, const char* text);
// Draw at (x, y). scroll = lines scrolled back (0 = live).
void    term_render(term_t* t, int x, int y, const font_t* font, const theme_t* theme, int scroll);
bool    term_take_dirty(term_t* t);
int     term_scrollback_lines(term_t* t);
const char* term_title(term_t* t);
void    term_size(term_t* t, int* cols, int* rows);
