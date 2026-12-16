// Terminal emulation with libvterm (xterm-256color), rendered with bitmap fonts.
#include "term.h"
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "gfx.h"
#include "vterm.h"

typedef struct {
    uint32_t cp;
    uint32_t fg, bg;  // RGB888 | flags in the top byte
    uint8_t  attrs;
} sb_cell_t;
#define COL_DEFAULT 0x01000000u  // default fg/bg
#define COL_INDEXED 0x02000000u  // low byte = palette index 0..15
#define ATTR_BOLD      1
#define ATTR_UNDERLINE 2
#define ATTR_REVERSE   4
#define ATTR_STRIKE    8
#define ATTR_WIDE      16

typedef struct {
    int        cols;
    sb_cell_t* cells;
} sb_line_t;

struct term {
    VTerm*         vt;
    VTermScreen*   screen;
    VTermState*    state;
    int            cols, rows;
    term_output_fn out;
    void*          user;
    bool           dirty;
    VTermPos       cursor;
    bool           cursor_visible;
    char           title[96];
    void (*bell)(void*);
    void*          bell_user;
    sb_line_t*     sb;
    int            sb_max, sb_count, sb_head;  // ring: oldest at sb_head
};

static void* ps_alloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }

// libvterm colour -> packed
static uint32_t pack_color(term_t* t, VTermColor c, bool fg) {
    if (fg ? VTERM_COLOR_IS_DEFAULT_FG(&c) : VTERM_COLOR_IS_DEFAULT_BG(&c)) return COL_DEFAULT;
    if (VTERM_COLOR_IS_INDEXED(&c) && c.indexed.idx < 16) return COL_INDEXED | c.indexed.idx;
    vterm_screen_convert_color_to_rgb(t->screen, &c);
    return ((uint32_t)c.rgb.red << 16) | ((uint32_t)c.rgb.green << 8) | c.rgb.blue;
}

static void pack_cell(term_t* t, const VTermScreenCell* c, sb_cell_t* o) {
    o->cp    = c->chars[0];
    o->fg    = pack_color(t, c->fg, true);
    o->bg    = pack_color(t, c->bg, false);
    o->attrs = (c->attrs.bold ? ATTR_BOLD : 0) | (c->attrs.underline ? ATTR_UNDERLINE : 0) |
               (c->attrs.reverse ? ATTR_REVERSE : 0) | (c->attrs.strike ? ATTR_STRIKE : 0) |
               (c->width > 1 ? ATTR_WIDE : 0);
}

static int cb_damage(VTermRect r, void* u) {
    ((term_t*)u)->dirty = true;
    return 1;
}
static int cb_moverect(VTermRect d, VTermRect s, void* u) {
    ((term_t*)u)->dirty = true;
    return 1;
}
static int cb_movecursor(VTermPos pos, VTermPos old, int visible, void* u) {
    term_t* t = u;
    t->cursor = pos;
    t->dirty  = true;
    return 1;
}
static int cb_settermprop(VTermProp prop, VTermValue* val, void* u) {
    term_t* t = u;
    if (prop == VTERM_PROP_CURSORVISIBLE) t->cursor_visible = val->boolean;
    if (prop == VTERM_PROP_TITLE && val->string.initial) {
        size_t n = val->string.len < sizeof(t->title) - 1 ? val->string.len : sizeof(t->title) - 1;
        memcpy(t->title, val->string.str, n);
        t->title[n] = 0;
    }
    t->dirty = true;
    return 1;
}
static int cb_bell(void* u) {
    term_t* t = u;
    if (t->bell) t->bell(t->bell_user);
    return 1;
}

static int cb_sb_pushline(int cols, const VTermScreenCell* cells, void* u) {
    term_t* t = u;
    if (t->sb_max <= 0) return 0;
    int        idx  = (t->sb_head + t->sb_count) % t->sb_max;
    sb_line_t* line = &t->sb[idx];
    if (t->sb_count == t->sb_max) {  // overwrite the oldest
        t->sb_head = (t->sb_head + 1) % t->sb_max;
    } else {
        t->sb_count++;
    }
    if (line->cells == NULL || line->cols < cols) {
        free(line->cells);
        line->cells = ps_alloc(sizeof(sb_cell_t) * cols);
        if (!line->cells) {
            line->cols = 0;
            return 0;
        }
    }
    line->cols = cols;
    for (int i = 0; i < cols; i++) pack_cell(t, &cells[i], &line->cells[i]);
    return 1;
}

static int cb_sb_popline(int cols, VTermScreenCell* cells, void* u) {
    term_t* t = u;
    if (t->sb_count == 0) return 0;
    int        idx  = (t->sb_head + t->sb_count - 1) % t->sb_max;
    sb_line_t* line = &t->sb[idx];
    t->sb_count--;
    for (int i = 0; i < cols; i++) {
        VTermScreenCell* c = &cells[i];
        memset(c, 0, sizeof(*c));
        c->width = 1;
        vterm_color_indexed(&c->fg, 7);
        vterm_color_indexed(&c->bg, 0);
        c->fg.type = VTERM_COLOR_DEFAULT_FG | VTERM_COLOR_INDEXED;
        c->bg.type = VTERM_COLOR_DEFAULT_BG | VTERM_COLOR_INDEXED;
        if (i < line->cols) {
            const sb_cell_t* s = &line->cells[i];
            c->chars[0]        = s->cp;
            c->attrs.bold      = !!(s->attrs & ATTR_BOLD);
            c->attrs.underline = !!(s->attrs & ATTR_UNDERLINE);
            c->attrs.reverse   = !!(s->attrs & ATTR_REVERSE);
            if (!(s->fg & COL_DEFAULT)) {
                if (s->fg & COL_INDEXED) vterm_color_indexed(&c->fg, s->fg & 0xFF);
                else vterm_color_rgb(&c->fg, (s->fg >> 16) & 0xFF, (s->fg >> 8) & 0xFF, s->fg & 0xFF);
            }
            if (!(s->bg & COL_DEFAULT)) {
                if (s->bg & COL_INDEXED) vterm_color_indexed(&c->bg, s->bg & 0xFF);
                else vterm_color_rgb(&c->bg, (s->bg >> 16) & 0xFF, (s->bg >> 8) & 0xFF, s->bg & 0xFF);
            }
        }
    }
    return 1;
}

static int cb_sb_clear(void* u) {
    term_t* t   = u;
    t->sb_count = 0;
    t->sb_head  = 0;
    return 1;
}

static const VTermScreenCallbacks screen_cbs = {
    .damage      = cb_damage,
    .moverect    = cb_moverect,
    .movecursor  = cb_movecursor,
    .settermprop = cb_settermprop,
    .bell        = cb_bell,
    .sb_pushline = cb_sb_pushline,
    .sb_popline  = cb_sb_popline,
    .sb_clear    = cb_sb_clear,
};

static void vt_output(const char* s, size_t len, void* u) {
    term_t* t = u;
    if (t->out) t->out(s, len, t->user);
}

term_t* term_create(int cols, int rows, int scrollback, term_output_fn out, void* user) {
    term_t* t = calloc(1, sizeof(term_t));
    if (!t) return NULL;
    t->cols           = cols;
    t->rows           = rows;
    t->out            = out;
    t->user           = user;
    t->cursor_visible = true;
    t->sb_max         = scrollback;
    if (scrollback > 0) {
        t->sb = heap_caps_calloc(scrollback, sizeof(sb_line_t), MALLOC_CAP_SPIRAM);
        if (!t->sb) t->sb_max = 0;
    }
    t->vt = vterm_new(rows, cols);
    vterm_set_utf8(t->vt, 1);
    vterm_output_set_callback(t->vt, vt_output, t);
    t->screen = vterm_obtain_screen(t->vt);
    t->state  = vterm_obtain_state(t->vt);
    vterm_screen_set_callbacks(t->screen, &screen_cbs, t);
    vterm_screen_enable_altscreen(t->screen, 1);
    vterm_screen_enable_reflow(t->screen, true);
    vterm_screen_set_damage_merge(t->screen, VTERM_DAMAGE_SCROLL);
    vterm_screen_reset(t->screen, 1);
    t->dirty = true;
    return t;
}

void term_set_bell(term_t* t, void (*fn)(void*), void* user) {
    t->bell      = fn;
    t->bell_user = user;
}

void term_destroy(term_t* t) {
    if (!t) return;
    vterm_free(t->vt);
    for (int i = 0; i < t->sb_max; i++) free(t->sb[i].cells);
    free(t->sb);
    free(t);
}

void term_feed(term_t* t, const char* data, size_t len) {
    vterm_input_write(t->vt, data, len);
    vterm_screen_flush_damage(t->screen);
}

void term_resize(term_t* t, int cols, int rows) {
    if (cols == t->cols && rows == t->rows) return;
    t->cols = cols;
    t->rows = rows;
    vterm_set_size(t->vt, rows, cols);
    vterm_screen_flush_damage(t->screen);
    t->dirty = true;
}

void term_size(term_t* t, int* cols, int* rows) {
    *cols = t->cols;
    *rows = t->rows;
}

bool term_take_dirty(term_t* t) {
    bool d   = t->dirty;
    t->dirty = false;
    return d;
}

int         term_scrollback_lines(term_t* t) { return t->sb_count; }
const char* term_title(term_t* t) { return t->title; }

void term_paste(term_t* t, const char* text) {
    vterm_keyboard_start_paste(t->vt);
    while (*text) vterm_keyboard_unichar(t->vt, utf8_next(&text), VTERM_MOD_NONE);
    vterm_keyboard_end_paste(t->vt);
}

static VTermModifier vmods(uint32_t m) {
    int v = 0;
    if (m & BSP_INPUT_MODIFIER_SHIFT) v |= VTERM_MOD_SHIFT;
    if (m & BSP_INPUT_MODIFIER_CTRL) v |= VTERM_MOD_CTRL;
    if (m & BSP_INPUT_MODIFIER_ALT_L) v |= VTERM_MOD_ALT;  // right Alt is AltGr
    return (VTermModifier)v;
}

bool term_key(term_t* t, const ukey_t* k) {
    bool fn = (k->mods & BSP_INPUT_MODIFIER_FUNCTION) != 0;
    if (k->type == UK_CHAR) {
        if (fn) {  // Fn + 1..0, -, = : F1..F12
            static const char row[] = "1234567890-=";
            const char*       p     = k->ascii ? strchr(row, k->ascii) : NULL;
            if (p && k->ascii) {
                vterm_keyboard_key(t->vt, VTERM_KEY_FUNCTION((int)(p - row) + 1), vmods(k->mods & ~BSP_INPUT_MODIFIER_FUNCTION));
                return true;
            }
        }
        VTermModifier m  = vmods(k->mods);
        uint32_t      cp = k->cp;
        // Ctrl/Alt combinations use the plain key, not the AltGr character
        if ((m & (VTERM_MOD_CTRL | VTERM_MOD_ALT)) && k->ascii) cp = (uint8_t)k->ascii;
        if (cp < 0x80 && (m & VTERM_MOD_CTRL)) m &= ~VTERM_MOD_SHIFT;
        vterm_keyboard_unichar(t->vt, cp, m);
        return true;
    }
    if (k->type != UK_NAV) return false;
    VTermModifier m   = vmods(k->mods);
    VTermKey      key = VTERM_KEY_NONE;
    switch (k->nav) {
        case BSP_INPUT_NAVIGATION_KEY_UP: key = fn ? VTERM_KEY_PAGEUP : VTERM_KEY_UP; break;
        case BSP_INPUT_NAVIGATION_KEY_DOWN: key = fn ? VTERM_KEY_PAGEDOWN : VTERM_KEY_DOWN; break;
        case BSP_INPUT_NAVIGATION_KEY_LEFT: key = fn ? VTERM_KEY_HOME : VTERM_KEY_LEFT; break;
        case BSP_INPUT_NAVIGATION_KEY_RIGHT: key = fn ? VTERM_KEY_END : VTERM_KEY_RIGHT; break;
        case BSP_INPUT_NAVIGATION_KEY_RETURN: key = VTERM_KEY_ENTER; break;
        case BSP_INPUT_NAVIGATION_KEY_BACKSPACE: key = fn ? VTERM_KEY_DEL : VTERM_KEY_BACKSPACE; break;
        case BSP_INPUT_NAVIGATION_KEY_ESC: key = VTERM_KEY_ESCAPE; break;
        case BSP_INPUT_NAVIGATION_KEY_TAB: key = fn ? VTERM_KEY_INS : VTERM_KEY_TAB; break;
        case BSP_INPUT_NAVIGATION_KEY_F1: key = VTERM_KEY_FUNCTION(1); break;
        case BSP_INPUT_NAVIGATION_KEY_F2: key = VTERM_KEY_FUNCTION(2); break;
        case BSP_INPUT_NAVIGATION_KEY_F3: key = VTERM_KEY_FUNCTION(3); break;
        case BSP_INPUT_NAVIGATION_KEY_F4: key = VTERM_KEY_FUNCTION(4); break;
        case BSP_INPUT_NAVIGATION_KEY_F5: key = VTERM_KEY_FUNCTION(5); break;
        case BSP_INPUT_NAVIGATION_KEY_F6: key = VTERM_KEY_FUNCTION(6); break;
        default: return false;
    }
    vterm_keyboard_key(t->vt, key, m);
    return true;
}

static uint16_t resolve(uint32_t c, const theme_t* th, bool fg, bool bold) {
    if (c & COL_DEFAULT) return RGB(fg ? th->fg : th->bg);
    if (c & COL_INDEXED) {
        int i = c & 0xFF;
        if (fg && bold && i < 8) i += 8;
        return RGB(th->ansi[i]);
    }
    return RGB(c & 0xFFFFFF);
}

static void draw_cell(int px, int py, const font_t* f, const theme_t* th, const sb_cell_t* c, bool cursor) {
    bool     rev = (c->attrs & ATTR_REVERSE) != 0;
    uint16_t fg  = resolve(c->fg, th, true, c->attrs & ATTR_BOLD);
    uint16_t bg  = resolve(c->bg, th, false, false);
    if (rev) {
        uint16_t x = fg;
        fg         = bg;
        bg         = x;
    }
    if (cursor) {
        bg = RGB(th->cursor);
        fg = RGB(th->bg);
    }
    uint32_t cp = c->cp ? c->cp : ' ';
    int      a  = ((c->attrs & ATTR_BOLD) ? GFX_BOLD : 0) | ((c->attrs & ATTR_UNDERLINE) ? GFX_UNDERLINE : 0) |
            ((c->attrs & ATTR_STRIKE) ? GFX_STRIKE : 0);
    if (cp == ' ' && !a) gfx_fill(px, py, f->w, f->h, bg);
    else gfx_glyph(px, py, f, cp, fg, bg, a);
}

void term_render(term_t* t, int x0, int y0, const font_t* f, const theme_t* th, int scroll) {
    if (scroll > t->sb_count) scroll = t->sb_count;
    sb_cell_t blank = {.cp = ' ', .fg = COL_DEFAULT, .bg = COL_DEFAULT};
    for (int r = 0; r < t->rows; r++) {
        int py = y0 + r * f->h;
        if (r < scroll) {
            const sb_line_t* line = &t->sb[(t->sb_head + t->sb_count - scroll + r) % t->sb_max];
            for (int c = 0; c < t->cols; c++)
                draw_cell(x0 + c * f->w, py, f, th, c < line->cols ? &line->cells[c] : &blank, false);
            continue;
        }
        int vr = r - scroll;
        for (int c = 0; c < t->cols; c++) {
            VTermScreenCell cell;
            sb_cell_t       sc;
            if (!vterm_screen_get_cell(t->screen, (VTermPos){.row = vr, .col = c}, &cell)) sc = blank;
            else pack_cell(t, &cell, &sc);
            bool cur = scroll == 0 && t->cursor_visible && vr == t->cursor.row && c == t->cursor.col;
            draw_cell(x0 + c * f->w, py, f, th, &sc, cur);
        }
    }
}
