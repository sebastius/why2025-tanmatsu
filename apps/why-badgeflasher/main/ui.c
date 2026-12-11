#include "ui.h"
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "gfx.h"
#include "store.h"

static QueueHandle_t queue;
const char* (*ui_status_text)(void);
// Order of the symbol keys on the keyboard, left to right
#if CC_TANMATSU
const int ui_symbol_order[6] = {0, 1, 2, 3, 4, 5};
#else
const int ui_symbol_order[6] = {2, 1, 0, 3, 4, 5};
#endif

// Auto-repeat: the BSP reports scancode press/release; the key action (text or navigation)
// arrives just before or after the scancode of the same key.
#define REPEAT_DELAY_US 450000
#define REPEAT_RATE_US  45000
static ukey_t   last_key;
static int64_t  last_key_time;
static uint32_t held_sc;
static int64_t  held_time, next_repeat;

void ui_input_init(void) { bsp_input_get_queue(&queue); }

const theme_t* ui_theme_override;
const theme_t* ui_theme(void) { return ui_theme_override ? ui_theme_override : &themes[settings.theme]; }
const font_t*  ui_font(void) { return fonts[2]; }
const font_t*  ui_small(void) { return fonts[1]; }

static bool is_modifier_scancode(uint32_t sc) {
    switch (sc) {
        case BSP_INPUT_SCANCODE_LEFTSHIFT:
        case BSP_INPUT_SCANCODE_RIGHTSHIFT:
        case BSP_INPUT_SCANCODE_LEFTCTRL:
        case BSP_INPUT_SCANCODE_LEFTALT:
        case BSP_INPUT_SCANCODE_ESCAPED_RALT:
        case BSP_INPUT_SCANCODE_ESCAPED_LEFTMETA:
        case BSP_INPUT_SCANCODE_FN: return true;
        default: return false;
    }
}

static bool repeat_armed(void) {
    if (!held_sc || last_key.type == UK_NONE) return false;
    int64_t d = last_key_time - held_time;
    return d > -40000 && d < 40000;
}

bool ui_get_key(ukey_t* k, uint32_t timeout_ms) {
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        int64_t           now = esp_timer_get_time();
        bsp_input_event_t e;
        // Events that are waiting come first: a key released while the app was busy (drawing, loading) must
        // end its repeat before the repeat fires again, or the key repeats for ever.
        if (!queue || xQueueReceive(queue, &e, 0) != pdTRUE) {
            if (repeat_armed()) {
                if (next_repeat == 0) next_repeat = held_time + REPEAT_DELAY_US;
                if (now >= next_repeat) {
                    next_repeat = now + REPEAT_RATE_US;
                    *k          = last_key;
                    return true;
                }
            }
            int64_t wait = deadline - now;
            if (repeat_armed() && next_repeat - now < wait) wait = next_repeat - now;
            if (wait < 0) wait = 0;
            TickType_t ticks = wait > 0 ? pdMS_TO_TICKS(wait / 1000) + 1 : 0;
            if (!queue || xQueueReceive(queue, &e, ticks) != pdTRUE) {
                if (esp_timer_get_time() >= deadline && !(repeat_armed() && esp_timer_get_time() >= next_repeat))
                    return false;
                continue;
            }
        }
        now = esp_timer_get_time();
        switch (e.type) {
            case INPUT_EVENT_TYPE_SCANCODE: {
                uint32_t sc = e.args_scancode.scancode & ~(uint32_t)BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
                bool     rel = (e.args_scancode.scancode & BSP_INPUT_SCANCODE_RELEASE_MODIFIER) != 0;
                if (is_modifier_scancode(sc)) break;
                if (!rel) {
                    held_sc     = sc;
                    held_time   = now;
                    next_repeat = 0;
                } else if (sc == held_sc) {
                    held_sc = 0;
                }
                break;
            }
            case INPUT_EVENT_TYPE_NAVIGATION:
                if (!e.args_navigation.state) break;
                // Space arrives as text too; Super is handled by the launcher.
                if (e.args_navigation.key == BSP_INPUT_NAVIGATION_KEY_SPACE_M ||
                    e.args_navigation.key == BSP_INPUT_NAVIGATION_KEY_SPACE_L ||
                    e.args_navigation.key == BSP_INPUT_NAVIGATION_KEY_SPACE_R ||
                    e.args_navigation.key == BSP_INPUT_NAVIGATION_KEY_SUPER)
                    break;
                k->type  = UK_NAV;
                k->nav   = e.args_navigation.key;
                k->cp    = 0;
                k->ascii = 0;
                k->mods  = e.args_navigation.modifiers;
                last_key = *k;
                last_key_time = now;
                next_repeat   = 0;
                return true;
            case INPUT_EVENT_TYPE_KEYBOARD: {
                const char* s = e.args_keyboard.utf8;
                k->type       = UK_CHAR;
                k->cp         = s[0] ? utf8_next(&s) : (uint8_t)e.args_keyboard.ascii;
                k->ascii      = e.args_keyboard.ascii;
                k->mods       = e.args_keyboard.modifiers;
                k->nav        = BSP_INPUT_NAVIGATION_KEY_NONE;
                if (!k->cp) break;
                last_key      = *k;
                last_key_time = now;
                next_repeat   = 0;
                return true;
            }
            case INPUT_EVENT_TYPE_ACTION:
                if (e.args_action.type == BSP_INPUT_ACTION_TYPE_ROTATION) gfx_rotation_event();  // the badge was turned
                break;
            default: break;
        }
    }
}

int ui_symbol_index(const ukey_t* k) {
    if (k->type != UK_NAV) return -1;
    switch (k->nav) {
        case BSP_INPUT_NAVIGATION_KEY_F1: return 0;
        case BSP_INPUT_NAVIGATION_KEY_F2: return 1;
        case BSP_INPUT_NAVIGATION_KEY_F3: return 2;
        case BSP_INPUT_NAVIGATION_KEY_F4: return 3;
        case BSP_INPUT_NAVIGATION_KEY_F5: return 4;
        case BSP_INPUT_NAVIGATION_KEY_F6: return 5;
        default: return -1;
    }
}

bool ui_is_back(const ukey_t* k) {
    return k->type == UK_NAV && (k->nav == BSP_INPUT_NAVIGATION_KEY_ESC || k->nav == BSP_INPUT_NAVIGATION_KEY_F1);
}
bool ui_is_enter(const ukey_t* k) { return k->type == UK_NAV && k->nav == BSP_INPUT_NAVIGATION_KEY_RETURN; }

void ui_frame(const char* title, const char* const hints[6], const char* enter_hint) {
    const theme_t* t = ui_theme();
    gfx_fill(0, 0, GFX_W, GFX_H, RGB(t->bg));
    gfx_fill(0, 0, GFX_W, UI_HEADER_H, RGB(t->bar_bg));
    gfx_fill(0, UI_HEADER_H - 2, GFX_W, 2, RGB(t->accent));
    gfx_text(12, (UI_HEADER_H - 24) / 2, ui_font(), title, RGB(t->bar_fg), -1, 520);
    if (ui_status_text) {
        const char* s = ui_status_text();
        gfx_text(GFX_W - 12 - gfx_text_width(ui_small(), s), (UI_HEADER_H - 16) / 2, ui_small(), s, RGB(t->dim), -1,
                 0);
    }
    // Symbol keys: the left three keys at the left of the bar, the right three at the right.
    // (enter_hint is no longer shown: Enter does the obvious thing.)
    (void)enter_hint;
    int y = GFX_H - UI_FOOTER_H;
    gfx_fill(0, y, GFX_W, UI_FOOTER_H, RGB(t->bar_bg));
    gfx_fill(0, y, GFX_W, 2, RGB(t->accent));
    if (!hints) return;
    // big font with room between the keys; less room; then the small font
    const int     sym = 26, pad = 10;
    const font_t* f   = ui_font();
    int           gap = 22, n = 0, textw = 0;
    for (int i = 0; i < 6; i++)
        if (hints[i]) {
            n++;
            textw += gfx_text_width(f, hints[i]);
        }
    int fixed = 2 * pad + n * (sym + 6) + 24;  // 24: between the two groups
    if (fixed + textw + n * gap > GFX_W) gap = (GFX_W - fixed - textw) / (n ? n : 1);
    if (gap < 8) {
        f     = ui_small();
        gap   = 18;
        textw = 0;
        for (int i = 0; i < 6; i++)
            if (hints[i]) textw += gfx_text_width(f, hints[i]);
    }
    int ty = y + 1 + (UI_FOOTER_H - f->h) / 2, cy = y + 1 + UI_FOOTER_H / 2;
    int x  = pad;
    for (int o = 0; o < 3; o++) {
        int i = ui_symbol_order[o];
        if (!hints[i]) continue;
        gfx_symbol(i, x + sym / 2, cy, sym);
        x = gfx_text(x + sym + 6, ty, f, hints[i], RGB(t->bar_fg), -1, 0) + gap;
    }
    x = GFX_W - pad;
    for (int o = 5; o >= 3; o--) {
        int i = ui_symbol_order[o];
        if (!hints[i]) continue;
        int w = gfx_text_width(f, hints[i]);
        gfx_text(x - w, ty, f, hints[i], RGB(t->bar_fg), -1, 0);
        gfx_symbol(i, x - w - 6 - sym / 2, cy, sym);
        x -= w + 6 + sym + gap;
    }
}

// An Enter key in the middle of the footer, for questions where Enter is not the obvious thing (Yes).
static void ui_enter_key(const char* label) {
    const theme_t* t  = ui_theme();
    const font_t*  f  = ui_font();
    const char*    kc = "Enter";
    const font_t*  kf = ui_small();
    int kw = gfx_text_width(kf, kc) + 14, kh = kf->h + 8;
    int w  = kw + 8 + gfx_text_width(f, label);
    int x  = (GFX_W - w) / 2, y = GFX_H - UI_FOOTER_H;
    int ky = y + 1 + (UI_FOOTER_H - kh) / 2;
    gfx_rect(x, ky, kw, kh, 2, RGB(t->bar_fg));
    gfx_text(x + 7, ky + 4, kf, kc, RGB(t->bar_fg), -1, 0);
    gfx_text(x + kw + 8, y + 1 + (UI_FOOTER_H - f->h) / 2, f, label, RGB(t->bar_fg), -1, 0);
}

int ui_wrap_text(int x, int y, int w, const font_t* f, const char* text, uint16_t color) {
    int cols = w / f->w;
    const char* p = text;
    while (*p) {
        // take up to cols codepoints, break at last space
        const char* line = p;
        const char* q    = p;
        const char* brk  = NULL;
        int         n    = 0;
        while (*q && *q != '\n' && n < cols) {
            if (*q == ' ') brk = q;
            utf8_next(&q);
            n++;
        }
        const char* end = q;
        if (*q && *q != '\n' && brk && brk > line) end = brk;
        char buf[256];
        int  len = end - line < (int)sizeof(buf) - 1 ? end - line : (int)sizeof(buf) - 1;
        memcpy(buf, line, len);
        buf[len] = 0;
        gfx_text(x, y, f, buf, color, -1, 0);
        y += f->h + 4;
        p = end;
        if (*p == '\n' || *p == ' ') p++;
    }
    return y;
}

void (*ui_list_on_move)(int selected);

int ui_list(const char* title, const ui_item_t* items, int count, int* selected, const char* const hints[6],
            const char* enter_hint, const char* empty_text) {
    const theme_t* t      = ui_theme();
    const font_t*  f      = ui_font();
    const int      row_h  = 36;
    const int      top    = UI_HEADER_H + 8;
    const int      rows   = (GFX_H - UI_FOOTER_H - top - 4) / row_h;
    int            sel    = *selected;
    int            scroll = 0;
    int            moved  = -1;
    void (*on_move)(int) = ui_list_on_move;
    ui_list_on_move      = NULL;  // only for this list, not for lists opened from it
    for (;;) {
        if (count > 0) {
            if (sel < 0) sel = 0;
            if (sel >= count) sel = count - 1;
        } else {
            sel = 0;
        }
        if (on_move && count > 0 && sel != moved) {
            on_move(sel);
            moved = sel;
            t     = ui_theme();
        }
        if (sel < scroll) scroll = sel;
        if (sel >= scroll + rows) scroll = sel - rows + 1;
        ui_frame(title, hints, count > 0 ? enter_hint : NULL);
        if (count == 0 && empty_text) {
            ui_wrap_text(24, top + 20, GFX_W - 48, f, empty_text, RGB(t->dim));
        }
        for (int r = 0; r < rows && scroll + r < count; r++) {
            int              i  = scroll + r;
            int              y  = top + r * row_h;
            const ui_item_t* it = &items[i];
            bool             s  = i == sel;
            if (s) {
                gfx_fill(6, y, GFX_W - 12, row_h - 2, RGB(t->selection));
                gfx_fill(6, y, 4, row_h - 2, RGB(t->accent));
            }
            int dw = it->detail ? gfx_text_width(ui_small(), it->detail) : 0;
            gfx_text(20, y + (row_h - 24) / 2 - 1, f, it->text, RGB(s ? t->fg : t->fg), -1, GFX_W - 60 - dw);
            if (it->detail)
                gfx_text(GFX_W - 20 - dw, y + (row_h - 16) / 2, ui_small(), it->detail, RGB(t->dim), -1, 0);
        }
        if (count > rows) {  // scrollbar
            int h  = (GFX_H - UI_FOOTER_H - top - 8);
            int bh = h * rows / count;
            int by = top + (h - bh) * scroll / (count - rows);
            gfx_fill(GFX_W - 6, by, 3, bh, RGB(t->dim));
        }
        gfx_present();
        ukey_t k;
        if (!ui_get_key(&k, 1000)) continue;  // redraw for the status text
        if (k.type == UK_NAV) {
            switch (k.nav) {
                case BSP_INPUT_NAVIGATION_KEY_UP: sel = sel > 0 ? sel - 1 : count - 1; continue;
                case BSP_INPUT_NAVIGATION_KEY_DOWN: sel = sel < count - 1 ? sel + 1 : 0; continue;
                case BSP_INPUT_NAVIGATION_KEY_LEFT: sel -= rows; continue;
                case BSP_INPUT_NAVIGATION_KEY_RIGHT: sel += rows; continue;
                case BSP_INPUT_NAVIGATION_KEY_RETURN:
                    if (count > 0) {
                        *selected = sel;
                        return 'E';
                    }
                    continue;
                case BSP_INPUT_NAVIGATION_KEY_ESC: *selected = sel; return -1;
                default: break;
            }
            int si = ui_symbol_index(&k);
            if (si == 0 && (!hints || !hints[0])) {
                *selected = sel;
                return -1;
            }
            if (si >= 0 && hints && hints[si]) {
                *selected = sel;
                return si;
            }
        }
    }
}

bool ui_input(const char* title, const char* prompt, char* buf, int len, bool masked) {
    const theme_t*     t        = ui_theme();
    const font_t*      f        = ui_font();
    static const char* hints[6] = {"Cancel", NULL, NULL, NULL, NULL, NULL};
    char               work[256];
    strlcpy(work, buf, sizeof(work));
    if (len > (int)sizeof(work)) len = sizeof(work);
    bool show = !masked;
    for (;;) {
        ui_frame(title, hints, "OK");
        int y = ui_wrap_text(24, UI_HEADER_H + 30, GFX_W - 48, f, prompt, RGB(t->fg)) + 16;
        gfx_rect(20, y, GFX_W - 40, 44, 2, RGB(t->accent));
        // visible tail of the text
        char shown[256];
        if (show) {
            strlcpy(shown, work, sizeof(shown));
        } else {
            int n = 0;
            for (const char* p = work; *p; n++) utf8_next(&p);
            memset(shown, '*', n);
            shown[n] = 0;
        }
        const char* vis  = shown;
        int         cols = (GFX_W - 64) / f->w;
        int         n    = 0;
        for (const char* p = shown; *p; n++) utf8_next(&p);
        while (n > cols) {
            utf8_next(&vis);
            n--;
        }
        int cx = gfx_text(32, y + 10, f, vis, RGB(t->fg), -1, 0);
        gfx_fill(cx + 1, y + 8, 3, 28, RGB(t->cursor));
        if (masked)
            gfx_text(24, y + 60, ui_small(), "Tab: show/hide", RGB(t->dim), -1, 0);
        gfx_present();
        ukey_t k;
        if (!ui_get_key(&k, 1000)) continue;
        if (ui_is_back(&k)) return false;
        if (ui_is_enter(&k)) {
            strlcpy(buf, work, len);
            return true;
        }
        if (k.type == UK_NAV && k.nav == BSP_INPUT_NAVIGATION_KEY_TAB && masked) show = !show;
        if (k.type == UK_NAV && k.nav == BSP_INPUT_NAVIGATION_KEY_BACKSPACE) {
            int l = strlen(work);
            while (l > 0 && (work[l - 1] & 0xC0) == 0x80) l--;  // UTF-8 continuation bytes
            if (l > 0) l--;
            work[l] = 0;
        }
        if (k.type == UK_CHAR && k.cp >= 0x20 && !(k.mods & BSP_INPUT_MODIFIER_CTRL)) {
            char     enc[5];
            int      el = 0;
            uint32_t c  = k.cp;
            if (c < 0x80) enc[el++] = c;
            else if (c < 0x800) { enc[el++] = 0xC0 | (c >> 6); enc[el++] = 0x80 | (c & 0x3F); }
            else { enc[el++] = 0xE0 | (c >> 12); enc[el++] = 0x80 | ((c >> 6) & 0x3F); enc[el++] = 0x80 | (c & 0x3F); }
            int l = strlen(work);
            if (l + el < len) {
                memcpy(work + l, enc, el);
                work[l + el] = 0;
            }
        }
    }
}

void ui_message(const char* title, const char* text) {
    static const char* hints[6] = {"Close", NULL, NULL, NULL, NULL, NULL};
    ui_frame(title, hints, "OK");
    ui_wrap_text(24, UI_HEADER_H + 30, GFX_W - 48, ui_font(), text, RGB(ui_theme()->fg));
    gfx_present();
    ukey_t k;
    for (;;) {
        if (ui_get_key(&k, 60000) && (ui_is_back(&k) || ui_is_enter(&k))) return;
    }
}

bool ui_confirm(const char* title, const char* text) {
    static const char* hints[6] = {"No", NULL, NULL, NULL, NULL, NULL};
    ui_frame(title, hints, "Yes");
    ui_enter_key("Yes");
    ui_wrap_text(24, UI_HEADER_H + 30, GFX_W - 48, ui_font(), text, RGB(ui_theme()->fg));
    gfx_present();
    ukey_t k;
    for (;;) {
        if (!ui_get_key(&k, 60000)) continue;
        if (ui_is_enter(&k) || (k.type == UK_CHAR && (k.cp == 'y' || k.cp == 'Y'))) return true;
        if (ui_is_back(&k) || (k.type == UK_CHAR && (k.cp == 'n' || k.cp == 'N'))) return false;
    }
}

void ui_busy(const char* title, const char* text) {
    ui_frame(title, NULL, NULL);
    ui_wrap_text(24, UI_HEADER_H + 30, GFX_W - 48, ui_font(), text, RGB(ui_theme()->fg));
    gfx_present();
}

// This app's settings screen: whether the picture turns with the badge (Fn + R switches it for all apps)
void ui_settings_screen(void) {
    int sel = 0;
    for (;;) {
        ui_item_t   items[]  = {{"Rotate with the badge", gfx_autorotate() ? "on" : "off"}};
        const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
        if (ui_list("Settings", items, 1, &sel, hints, "Change", NULL) != 'E') return;
        gfx_set_autorotate(!gfx_autorotate());
    }
}
