#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"

static char    toast[80];
static int64_t toast_until;

void ui_toast(const char* t) {
    snprintf(toast, sizeof(toast), "%s", t);
    toast_until = plat_ms() + 2500;
}

static void header(const char* path, const char* title, const char* status) {
    const int ty = (BAR_H - font_height(UI(16))) / 2;
    int       x  = GFX_W - 20;
    // From the right: clock, battery, WiFi, status
    char clock[8] = "--:--";
    if (clock_ok()) {
        time_t    now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        strftime(clock, sizeof(clock), "%H:%M", &tm);
    }
    background(0, 0, GFX_W, BAR_H);
    if (T.fancy) {
        fill(0, 0, GFX_W, BAR_H, T.bar);
        fill(0, BAR_H - 4, GFX_W, 2, T.glow);
        fill(0, BAR_H - 2, GFX_W, 2, T.primary);
    } else {
        fill(20, BAR_H - 1, GFX_W - 40, 1, T.fg);
    }
    x       = text_right(x, ty, UI(16), clock, T.fg) - 10;
    int bat = plat_battery();
    if (bat >= 0) {
        x -= 24;
        rect(x, 17, 21, 12, T.fg);
        fill(x + 21, 20, 2, 6, T.fg);
        fill(x + 2, 19, 17 * bat / 100, 8, bat > 15 ? T.fg : T.tertiary);
        x -= 10;
    }
    net_state_t n = net_state();
    if (n != NET_OFF) {
        x -= 20;
        bool on = n == NET_CONNECTED || n == NET_OWN;
        icon(on ? IC_WIFI : IC_NO_WIFI, x, 13, 20, on ? T.fg : T.dim);
        x -= 10;
    }
    if (plat_ms() < toast_until) status = toast;
    int status_w = status ? text_w(UI(16), status, -1) : 0;
    if (status_w > GFX_W / 2) status_w = GFX_W / 2;
    if (status) text_fit(x - status_w, ty, status_w, UI(16), status, T.fg);
    x -= status_w + 16;
    if (T.fancy) {
        int l = text(20, ty, UI(16), "root@why2025", -1, T.h1);
        l     = text_fit(l, ty, x - l - 24, UI(16), path, T.h2);
        l     = text(l, ty, UI(16), "$ ", -1, T.fg);
        fill(l, ty + 2, 8, 15, T.fg);
    } else {
        text_fit(20, ty, x - 20, UI(16), title, T.fg);
    }
}

// The symbol keys as they lie on the keyboard, left to right
#if ON_TANMATSU
static const int key_order[6] = {K_CROSS, K_TRIANGLE, K_SQUARE, K_CIRCLE, K_CLOUD, K_DIAMOND};
#else
static const int key_order[6] = {K_SQUARE, K_TRIANGLE, K_CROSS, K_CIRCLE, K_CLOUD, K_DIAMOND};
#endif

static void footer(const hints_t* h) {
    const int y = GFX_H - BAR_H, ty = y + 2 + (BAR_H - font_height(UI(16))) / 2;
    background(0, y, GFX_W, BAR_H);
    if (T.fancy) {
        fill(0, y, GFX_W, BAR_H, T.bar);
        fill(0, y, GFX_W, 2, T.primary);
        fill(0, y + 2, GFX_W, 2, T.glow);
    } else {
        fill(20, y, GFX_W - 40, 1, T.fg);
    }
    int n = 0, w = 0;
    for (int i = 0; h && i < 6; i++)
        if (h->label[i]) n++, w += 27 + text_w(UI(16), _(h->label[i]), -1);
    if (!n) return;
    int gap = n > 1 ? (GFX_W - 44 - w) / (n - 1) : 0, x = 22;
    for (int o = 0; o < 6; o++) {
        int i = key_order[o] - K_CROSS;
        if (!h->label[i]) continue;
        symbol(key_order[o], x, y + 14, 20);
        x = text(x + 27, ty, UI(16), _(h->label[i]), -1, T.fg) + gap;
    }
}

static int64_t started;
int            ui_ms, ui_present_ms;  // how long the last picture took, for the tests

void ui_frame(const char* path, const char* title, const char* status, const hints_t* hints) {
    started = plat_ms();
    clip_none();
    background(0, BAR_H, GFX_W, GFX_H - 2 * BAR_H);
    header(path, title, status);
    footer(hints);
}

void ui_show(void) {
    int64_t now = plat_ms();
    shot_remember();
    plat_present(canvas);
    ui_present_ms = plat_ms() - now;
    ui_ms         = now - started;
}

bool ui_back(const key_ev_t* k) { return k->code == K_ESC || k->code == K_CROSS; }

bool ui_key(key_ev_t* k, int timeout_ms) {
    if (!plat_key(k, timeout_ms)) return false;
    if (k->code == K_CHAR && (k->mods & MOD_CTRL) && (k->cp | 32) == 'p') {
        char name[80], msg[100];
        bool ok = shot_save(name, sizeof(name));
        snprintf(msg, sizeof(msg), ok ? _("Saved %s") : _("No screenshot"), name);
        ui_toast(msg);
        return false;
    }
    return true;
}

int ui_list(const char* path, const char* title, const item_t* items, int n, int* selected, const hints_t* hints,
            const char* empty) {
    const int row = 40, top = BAR_H + 10, rows = (GFX_H - 2 * BAR_H - 20) / row;
    int       sel = *selected, scroll = 0;
    for (;;) {
        if (sel >= n) sel = n - 1;
        if (sel < 0) sel = 0;
        if (sel < scroll) scroll = sel;
        if (sel >= scroll + rows) scroll = sel - rows + 1;
        ui_frame(path, title, NULL, hints);
        if (!n && empty) text_wrap(28, top + 20, GFX_W - 56, UI(18), empty, T.dim, 28);
        for (int i = scroll; i < n && i < scroll + rows; i++) {
            int  y  = top + (i - scroll) * row;
            bool on = i == sel;
            if (on) {
                fill(12, y, GFX_W - 24, row - 2, T.active_bg);
                brackets(12, y, GFX_W - 24, row - 2, T.primary);
            }
            int right = GFX_W - 28;
            if (items[i].detail) right = text_right(right, y + 11, UI(14), items[i].detail, T.dim) - 14;
            text_fit(28, y + 8, right - 28, UI(18), items[i].text, on ? T.active_fg : T.fg);
        }
        if (n > rows) {
            int h = rows * row, b = h * rows / n;
            fill(GFX_W - 7, top + (h - b) * scroll / (n - rows), 3, b, T.dim);
        }
        ui_show();
        key_ev_t k;
        if (!ui_key(&k, 1000)) continue;
        *selected = sel;
        if (ui_back(&k)) return K_CROSS;
        switch (k.code) {
            case K_UP: sel = sel ? sel - 1 : n - 1; break;
            case K_DOWN: sel = sel < n - 1 ? sel + 1 : 0; break;
            case K_PGUP: case K_LEFT: sel -= rows; break;
            case K_PGDN: case K_RIGHT: sel += rows; break;
            case K_HOME: sel = 0; break;
            case K_END: sel = n - 1; break;
            case K_ENTER: if (n) return K_ENTER; break;
            default:
                if (k.code >= K_CROSS && hints && hints->label[k.code - K_CROSS]) return k.code;
        }
    }
}

int ui_edit_key(const key_ev_t* k, char* buf, int size) {
    int n = strlen(buf);
    if (k->code == K_BACKSPACE && n) {
        do n--;
        while (n && (buf[n] & 0xC0) == 0x80);
        buf[n] = 0;
        return true;
    }
    if (k->code == K_CHAR && k->cp >= 32 && !(k->mods & MOD_CTRL) && n + 5 < size) {
        buf[n + utf8_put(buf + n, k->cp)] = 0;
        return true;
    }
    return false;
}

bool ui_input(const char* title, const char* prompt, char* buf, int size, bool secret) {
    static const hints_t hints = {{"Cancel"}};
    char                 work[256], path[80];
    bool                 hide = secret;
    snprintf(work, sizeof(work), "%s", buf);
    snprintf(path, sizeof(path), ":~/%s", title);
    for (;;) {
        ui_frame(path, title, NULL, &hints);
        int y = text_wrap(40, BAR_H + 50, GFX_W - 80, UI(20), prompt, T.fg, 30) + 14;
        panel(40, y, GFX_W - 80, 52, true);
        const char* shown = work;
        char        stars[256];
        if (hide) {
            int n = 0;
            for (const char* p = work; *p; n++) utf8_next(&p);
            memset(stars, '*', n);
            stars[n] = 0;
            shown    = stars;
        }
        while (text_w(UI(20), shown, -1) > GFX_W - 120) utf8_next(&shown);
        int x = text(56, y + 13, UI(20), shown, -1, T.active_fg);
        fill(x + 1, y + 12, 2, 28, T.h2);
        text(40, y + 66, UI(16), secret ? _("Enter: OK     Tab: show or hide") : "Enter: OK", -1, T.dim);
        ui_show();
        key_ev_t k;
        if (!ui_key(&k, 1000)) continue;
        if (ui_back(&k)) return false;
        if (k.code == K_TAB) hide = secret && !hide;
        if (k.code == K_ENTER) {
            snprintf(buf, size, "%s", work);
            return true;
        }
        ui_edit_key(&k, work, size < (int)sizeof(work) ? size : (int)sizeof(work));
    }
}

bool ui_confirm(const char* title, const char* question, const char* yes) {
    hints_t hints = {{_("Cancel")}};
    char    path[80], enter[60];
    snprintf(path, sizeof(path), ":~/%s", title);
    snprintf(enter, sizeof(enter), "Enter: %s", yes);
    for (;;) {
        ui_frame(path, title, NULL, &hints);
        int y = text_wrap(40, BAR_H + 50, GFX_W - 80, UI(20), question, T.fg, 30) + 20;
        text(40, y, UI(18), enter, -1, T.h1);
        ui_show();
        key_ev_t k;
        if (!ui_key(&k, 1000)) continue;
        if (ui_back(&k)) return false;
        if (k.code == K_ENTER) return true;
    }
}

void ui_message(const char* title, const char* t) {
    static const hints_t hints = {{"Close"}};
    char                 path[80];
    snprintf(path, sizeof(path), ":~/%s", title);
    for (;;) {
        ui_frame(path, title, NULL, &hints);
        text_wrap(40, BAR_H + 50, GFX_W - 80, UI(20), t, T.fg, 30);
        ui_show();
        key_ev_t k;
        if (ui_key(&k, 1000) && (ui_back(&k) || k.code == K_ENTER)) return;
    }
}
