// Comic Chat for the WHY2025 badge: an IRC client that draws the channel as a comic,
// like Microsoft Comic Chat did. The comic engine comes from the CYD port
// (github.com/sebastius/cyd-comicchat); this file is the badge's user interface.
#include <stdio.h>
#include <ctype.h>
#include <time.h>
#include <string.h>
#include <algorithm>
#include <string>
#include <vector>
#include "Arduino.h"
#include "TFT_eSPI.h"
#include "art.h"
#include "art_blob.h"
#include "bsp/device.h"
#include "bsp/storage.h"
#include "comic.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "irc.h"
#include "nvs_flash.h"
#include "render.h"

extern "C" {
#include "gfx.h"
#include "selfreg.h"
#include "net.h"
#include "store.h"
#include "theme.h"
#include "ui.h"
}

static const char* TAG = "comicchat";

#define LOCK()   xSemaphoreTakeRecursive(ccLock, portMAX_DELAY)
#define UNLOCK() xSemaphoreGiveRecursive(ccLock)

// index = F1..F6: cross, triangle, square, circle, cloud, diamond
static const char* const SYMBOL_HINTS[6] = {"Leave", "Menu", "Character", "Backdrop", "People", "Live"};

// ---------------------------------------------------------------- small helpers

static int pick_character(const char* title, int current, bool allow_auto) {
    static std::vector<ui_item_t> items;
    items.clear();
    if (allow_auto) items.push_back({"automatic", current < 0 ? "current" : nullptr});
    for (int c = 0; c < ART_NCHARS; c++) items.push_back({ART_CHARS[c].name, c == current ? "current" : nullptr});
    int         sel      = allow_auto ? current + 1 : (current < 0 ? 0 : current);
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list(title, items.data(), (int)items.size(), &sel, hints, "Choose", NULL) != 'E') return -2;
    return allow_auto ? sel - 1 : sel;
}

static int pick_background(int current) {
    static std::vector<ui_item_t> items;
    items.clear();
    for (int b = 0; b < ART_NBGS; b++) items.push_back({ART_BGS[b].name, b == current ? "current" : nullptr});
    int         sel      = current;
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list("Backdrop", items.data(), (int)items.size(), &sel, hints, "Choose", NULL) != 'E') return -1;
    return sel;
}


static bool valid_nick(const char* n) {
    if (!n[0] || strchr("0123456789-", n[0])) return false;
    for (const char* p = n; *p; p++)
        if (!(isalnum((unsigned char)*p) || strchr("-_[]{}\\`^|", *p))) return false;
    return true;
}

// ---------------------------------------------------------------- the chat view

struct View {
    TFT_eSprite spr[CC_PANELS];
    uint32_t    drawnSeq[CC_PANELS];
    uint16_t    drawnRev[CC_PANELS];
    int         drawnBg     = -1;
    bool        text        = false;  // plain IRC view instead of the comic
    std::string input;
    size_t      cur = 0;  // cursor: byte offset in input
    std::vector<std::string> history;
    int         histPos     = -1;
    // Tab completion: the matches for the word at tabStart, and the one shown (-1: not completing)
    std::vector<std::string> tabMatches;
    int         tabIdx      = -1;
    size_t      tabStart    = 0;
    bool        dirty       = true;
    uint32_t    seenRev     = 0;
};

static const int PANEL_GAP = 6;
static int       panelX[CC_PANELS], panelY;
// the panels: PH panel units high, CC_SCALE px each
static const int CONTENT_TOP = UI_HEADER_H + 4, CONTENT_BOTTOM = UI_HEADER_H + 6 + (int)(PH * CC_SCALE + 0.5f);

// The comic's right-hand panel for the active channel (ccLock held)
static int right_index(Chan* c) {
    int n = comicCount();
    if (!n || !c) return -1;
    if (c->live) return n - 1;
    int i = comicIndexOfSeq(c->viewSeq);
    if (i < 0) {
        i          = 0;
        c->viewSeq = comicPanel(0)->seq;
    }
    return i;
}

static void step_comic(Chan* c, int dir) {
    int n = comicCount();
    if (!n || !c) return;
    if (dir == -1000) {  // to the start
        c->live    = false;
        c->viewSeq = comicPanel(min(CC_PANELS - 1, n - 1))->seq;
        return;
    }
    int r = right_index(c) + dir;
    if (r >= n - 1) {
        c->live = true;
        return;
    }
    r          = max(r, min(CC_PANELS - 1, n - 1));
    c->live    = false;
    c->viewSeq = comicPanel(r)->seq;
}

static const font_t*  text_font(void) { return fonts[settings.text_font]; }
static const theme_t* text_theme(void) { return &themes[settings.text_theme]; }
static const theme_t* comic_theme(void) { return text_theme(); }  // one theme for both chat views
static int            text_rows(void) { return (CONTENT_BOTTOM - CONTENT_TOP) / text_font()->h; }

static void step_text(Chan* c, int dir) {
    if (!c) return;
    int page = max(1, text_rows() / 2);
    if (dir == -1000) c->textBack = max(0, (int)c->log.size() - 1);
    else c->textBack = constrain(c->textBack - dir * page, 0, max(0, (int)c->log.size() - 1));
    c->live = c->textBack == 0;
}

// Render a panel slot if it changed (with ccLock held). Returns true if drawn.
static bool render_slot(View& v, int slot, int idx) {
    const Panel* p   = idx >= 0 ? comicPanel(idx) : nullptr;
    uint32_t     seq = p ? p->seq : 0;
    uint16_t     rev = p ? p->rev : 0;
    if (v.drawnSeq[slot] == seq && v.drawnRev[slot] == rev && v.drawnBg == renderBackground()) return false;
    if (p) renderPanel(v.spr[slot], *p);
    else renderEmptyPanel(v.spr[slot], comicCount() ? "" : "one moment...");
    v.drawnSeq[slot] = seq;
    v.drawnRev[slot] = rev;
    return true;
}

static void blit_sprite(TFT_eSprite& s, int x, int y) {
    for (int row = 0; row < s.pheight() && y + row < GFX_H; row++)
        memcpy(&gfx_canvas[(y + row) * GFX_W + x], &s.pixels()[row * s.pwidth()], s.pwidth() * 2);
}

static std::string g_status;
static const char* view_status(void) { return g_status.c_str(); }

// Channel tabs in the header, the active one highlighted (ccLock held)
static void draw_tabs(void) {
    const theme_t* t     = ui_theme();
    const font_t*  f     = ui_small();
    int            limit = GFX_W - 24 - gfx_text_width(f, g_status.c_str());
    int            x     = 8;
    int            n     = ircChanCount();
    if (!n) gfx_text(12, (UI_HEADER_H - 24) / 2, ui_font(), "Comic Chat", RGB(t->bar_fg), -1, 0);
    auto label_of = [](Chan* c, char* label, size_t len) {
        if (c->unread) snprintf(label, len, "%s %d", c->name.c_str(), min(c->unread, 999));
        else snprintf(label, len, "%s", c->name.c_str());
    };
    // scroll the tabs so the active one is visible
    int first = 0, act = ircActive();
    for (;;) {
        int w = 8;
        for (int i = first; i <= act && i < n; i++) {
            char l[64];
            label_of(ircChan(i), l, sizeof(l));
            w += gfx_text_width(f, l) + 18;
        }
        if (w + 24 <= limit || first >= act) break;
        first++;
    }
    if (first > 0) x = gfx_text(x, (UI_HEADER_H - f->h) / 2, f, "< ", RGB(t->dim), -1, 0);
    for (int i = first; i < n; i++) {
        Chan* c = ircChan(i);
        char  label[64];
        label_of(c, label, sizeof(label));
        int w = gfx_text_width(f, label) + 16;
        if (x + w > limit) {
            gfx_text(x, (UI_HEADER_H - f->h) / 2, f, "...", RGB(t->dim), -1, 0);
            break;
        }
        bool act = i == ircActive();
        if (act) gfx_fill(x, 4, w, UI_HEADER_H - 8, RGB(t->selection));
        uint32_t col = act ? t->fg : c->mention ? t->warn : c->unread ? t->accent : t->dim;
        if (!c->in) col = t->dim;
        gfx_text(x + 8, (UI_HEADER_H - f->h) / 2, f, label, RGB(col), -1, 0);
        x += w + 2;
    }
}

static uint32_t nick_color(const theme_t* t, const String& nick) {
    static const int pick[] = {1, 2, 3, 4, 5, 6, 9, 10, 11, 12, 13, 14};
    uint32_t h = 2166136261u;
    for (char ch : nick) h = (h ^ (uint8_t)tolower((unsigned char)ch)) * 16777619u;
    return t->ansi[pick[h % 12]];
}

// Split UTF-8 text into rows of at most cols characters, breaking at spaces where possible
static void wrap_utf8(const char* s, int first_cols, int cols, std::vector<std::string>& out) {
    while (*s) {
        int         room = out.empty() ? first_cols : cols;
        const char* p = s;
        const char* brk = nullptr;
        int         n = 0;
        while (*p && n < room) {
            if (*p == ' ') brk = p;
            utf8_next(&p);
            n++;
        }
        if (!*p) {
            out.push_back(s);
            return;
        }
        const char* end = (brk && brk > s) ? brk : p;
        out.push_back(std::string(s, end - s));
        s = end;
        while (*s == ' ') s++;
    }
    if (out.empty()) out.push_back("");
}

// The plain IRC view (ccLock held)
// Colours and font of the chat, in one screen with a live preview.
// Up/down: which setting, left/right: change it.
static void screen_appearance(void) {
    int order[64], nf = min(fonts_count, 64);
    for (int i = 0; i < nf; i++) order[i] = i;
    std::stable_sort(order, order + nf, [](int a, int b) {
        return fonts[a]->h != fonts[b]->h ? fonts[a]->h < fonts[b]->h : fonts[a]->w < fonts[b]->w;
    });
    int th = settings.text_theme, fpos = 0, row = 0;
    for (int i = 0; i < nf; i++)
        if (order[i] == settings.text_font) fpos = i;
    const char* hints[6] = {"Cancel", NULL, NULL, NULL, NULL, "Save"};
    static const struct {
        const char* time;
        int         kind;  // 0 message, 1 action, 2 event, 3 own message, 4 mention
        const char* nick;
        const char* text;
    } sample[] = {
        {"20:31", 2, "", "Ada joined #hackerspace"},
        {"20:31", 0, "Ada", "heeft iemand de soldeerbout van de werkbank gezien?"},
        {"20:32", 3, "Robin", "ligt naast de 3D printer, onder de rol filament"},
        {"20:32", 1, "Mo", "zet thee"},
        {"20:33", 4, "Kim", "Robin: werkt Comic Chat al op de badge? \xe2\x98\xba"},
        {"20:33", 0, "Zed", "ÄÖÜ äöü ß é ç ø € £ \xe2\x86\x92 \xe2\x94\x80\xe2\x94\x80 ok"},
        {"20:34", 3, "Robin", "ja! met strip \xc3\xa9n gewone IRC weergave"},
    };
    for (;;) {
        const theme_t* t = &themes[th];
        const font_t*  f = fonts[order[fpos]];
        ui_theme_override = t;
        ui_frame("Appearance", hints, NULL);
        const font_t* uf = ui_font();
        // the two settings
        char val[2][64], info[2][40];
        snprintf(val[0], sizeof(val[0]), "%s", t->name);
        snprintf(info[0], sizeof(info[0]), "%d/%d", th + 1, themes_count);
        snprintf(val[1], sizeof(val[1]), "%s", f->name);
        snprintf(info[1], sizeof(info[1]), "%d columns", (GFX_W - 16) / f->w);
        const char* label[2] = {"Colours", "Text font"};
        int         y        = UI_HEADER_H + 8;
        for (int r = 0; r < 2; r++, y += 38) {
            bool s = r == row;
            if (s) {
                gfx_fill(6, y, GFX_W - 12, 36, RGB(t->selection));
                gfx_fill(6, y, 4, 36, RGB(t->accent));
            }
            gfx_text(20, y + 5, uf, label[r], RGB(t->dim), -1, 0);
            int x = gfx_text(190, y + 5, uf, s ? "< " : "  ", RGB(t->accent), -1, 0);
            x     = gfx_text(x, y + 5, uf, val[r], RGB(t->fg), -1, 0);
            gfx_text(x, y + 5, uf, s ? " >" : "", RGB(t->accent), -1, 0);
            int iw = gfx_text_width(ui_small(), info[r]);
            gfx_text(GFX_W - 20 - iw, y + 10, ui_small(), info[r], RGB(t->dim), -1, 0);
        }
        // preview: a tab bar, the text view and the input box, like in a chat
        y += 6;
        gfx_fill(0, y, GFX_W, 2, RGB(t->accent));
        y += 2;
        gfx_fill(0, y, GFX_W, 30, RGB(t->bar_bg));
        int x = gfx_text(12, y + 7, ui_small(), "#hackerspace", RGB(t->bar_fg), -1, 0);
        x     = gfx_text(x + 24, y + 7, ui_small(), "#badge", RGB(t->dim), -1, 0);
        gfx_text(x + 24, y + 7, ui_small(), "Kim", RGB(t->warn), -1, 0);
        y += 34;
        int inputTop = GFX_H - UI_FOOTER_H - 10 - 2 * f->h;
        int cols     = (GFX_W - 16) / f->w;
        for (auto& l : sample) {
            if (y + f->h > inputTop - 6) break;
            int      lx = 8;
            uint32_t ncol = l.kind == 3 ? t->accent : nick_color(t, String(l.nick));
            lx = gfx_text(lx, y, f, l.time, RGB(t->dim), -1, 0) + f->w;
            std::string pre, body = l.text;
            uint32_t    bcol = t->fg;
            if (l.kind == 2) { pre = "-- "; bcol = t->dim; ncol = t->dim; }
            else if (l.kind == 1) { pre = std::string("* ") + l.nick + " "; bcol = ncol; }
            else pre = std::string("<") + l.nick + "> ";
            if (l.kind == 4) bcol = t->warn;
            lx = gfx_text(lx, y, f, pre.c_str(), RGB(ncol), -1, 0);
            std::vector<std::string> parts;
            int                      used = (lx - 8) / f->w;
            wrap_utf8(body.c_str(), max(8, cols - used), cols - 6, parts);
            for (size_t k = 0; k < parts.size() && y + f->h <= inputTop - 6; k++, y += f->h)
                gfx_text(k ? 8 + 6 * f->w : lx, y, f, parts[k].c_str(), RGB(bcol), -1, 0);
        }
        gfx_fill(0, inputTop - 4, GFX_W, 2, RGB(t->accent));
        x = gfx_text(20, inputTop + 2, f, "Typ hier", RGB(t->fg), -1, 0);
        gfx_fill(x, inputTop + 2, f->w, f->h, RGB(t->accent));
        ui_theme_override = nullptr;
        gfx_present();

        ukey_t k;
        if (!ui_get_key(&k, 1000)) continue;
        int si = ui_symbol_index(&k);
        if (si == 0 || (k.type == UK_NAV && k.nav == BSP_INPUT_NAVIGATION_KEY_ESC)) return;
        if (si == 5 || ui_is_enter(&k)) {
            settings.text_theme = th;
            settings.text_font  = order[fpos];
            settings_save();
            return;
        }
        if (k.type != UK_NAV) continue;
        int d = k.nav == BSP_INPUT_NAVIGATION_KEY_LEFT ? -1 : k.nav == BSP_INPUT_NAVIGATION_KEY_RIGHT ? 1 : 0;
        if (k.nav == BSP_INPUT_NAVIGATION_KEY_UP || k.nav == BSP_INPUT_NAVIGATION_KEY_DOWN) row ^= 1;
        if (d && row == 0) th = (th + d + themes_count) % themes_count;
        if (d && row == 1) fpos = (fpos + d + nf) % nf;
    }
}

static void draw_text(Chan* c) {
    const theme_t* t    = text_theme();
    const font_t*  f    = text_font();
    int            cols = (GFX_W - 16) / f->w, rows = text_rows();
    int            y    = CONTENT_TOP + rows * f->h;
    gfx_fill(0, UI_HEADER_H, GFX_W, CONTENT_BOTTOM + 4 - UI_HEADER_H, RGB(t->bg));
    if (!c) return;
    int last = (int)c->log.size() - 1 - c->textBack;
    for (int i = last; i >= 0 && y > CONTENT_TOP; i--) {
        const LogLine& l = c->log[i];
        char           tm[8] = "";
        if (l.time) {
            time_t    tt = l.time;
            struct tm lt;
            localtime_r(&tt, &lt);
            snprintf(tm, sizeof(tm), "%02d:%02d ", lt.tm_hour, lt.tm_min);
        }
        std::string prefix, body;
        uint32_t    pcol = t->fg, bcol = t->fg;
        switch (l.kind) {
            case L_MSG:
                prefix = std::string("<") + l.nick.c_str() + "> ";
                pcol   = l.self ? t->accent : nick_color(t, l.nick);
                body   = l.text.c_str();
                break;
            case L_ACTION:
                prefix = std::string("* ") + l.nick.c_str() + " ";
                pcol   = l.self ? t->accent : nick_color(t, l.nick);
                body   = l.text.c_str();
                bcol   = pcol;
                break;
            case L_NOTICE:
                prefix = l.nick.length() ? std::string("-") + l.nick.c_str() + "- " : "";
                pcol   = t->accent;
                body   = l.text.c_str();
                bcol   = t->accent;
                break;
            case L_ERROR:
                body = std::string("! ") + l.text.c_str();
                bcol = t->warn;
                break;
            default:
                body = std::string("-- ") + l.text.c_str();
                bcol = t->dim;
                break;
        }
        if (l.mention) bcol = t->warn;
        int                      tmw = strlen(tm), pw = 0;
        for (const char* q = prefix.c_str(); *q; utf8_next(&q)) pw++;
        std::vector<std::string> parts;
        wrap_utf8(body.c_str(), max(8, cols - tmw - pw), cols - tmw, parts);
        int h = (int)parts.size() * f->h;
        y -= h;
        int ry = y;
        for (size_t k = 0; k < parts.size(); k++, ry += f->h) {
            if (ry < CONTENT_TOP) continue;
            int x = 8;
            if (k == 0) {
                if (tmw) x = gfx_text(x, ry, f, tm, RGB(t->dim), -1, 0);
                else x += 0;
                if (pw) x = gfx_text(x, ry, f, prefix.c_str(), RGB(pcol), -1, 0);
            } else {
                x += tmw * f->w;
            }
            gfx_text(x, ry, f, parts[k].c_str(), RGB(bcol), -1, GFX_W - 8 - x);
        }
    }
    if (c->textBack) {
        char nav[64];
        snprintf(nav, sizeof(nav), " %d lines back  (Fn+\xe2\x86\x92: newest) ", c->textBack);
        int w = gfx_text_width(ui_small(), nav);
        gfx_text(GFX_W - 12 - w, CONTENT_TOP, ui_small(), nav, RGB(t->bg), RGB(t->dim), 0);
    }
}

static const char* const HINTS_COMIC[6] = {"Leave", "Menu", "Channels", "Text", "People", "Live"};
static const char* const HINTS_TEXT[6]  = {"Leave", "Menu", "Channels", "Comic", "People", "Live"};

static void draw_view(View& v) {
    // the bars and the input box follow the colours of the view
    ui_theme_override = v.text ? text_theme() : comic_theme();
    const theme_t* t  = ui_theme();
    Chan*          c  = ircChan(ircActive());
    ui_frame("", v.text ? HINTS_TEXT : HINTS_COMIC, "Send");
    draw_tabs();
    if (v.text) {
        draw_text(c);
    } else {
        for (int i = 0; i < CC_PANELS; i++) blit_sprite(v.spr[i], panelX[i], panelY);
    }

    // input box
    int top = CONTENT_BOTTOM + 8, bottom = GFX_H - UI_FOOTER_H - 6;
    gfx_fill(6, top, GFX_W - 12, bottom - top, RGB(t->selection));
    gfx_fill(6, top, 4, bottom - top, RGB(t->accent));
    const font_t* f    = ui_font();
    int           cols = (GFX_W - 40) / f->w, rows = (bottom - top - 8) / f->h;
    if (!v.text && c && !c->live) {
        int  r = right_index(c), n = comicCount();
        char nav[48];
        snprintf(nav, sizeof(nav), "%d panel%s back  (Fn+\xe2\x86\x92: live)", n - 1 - r, n - 1 - r == 1 ? "" : "s");
        gfx_text(GFX_W - 20 - gfx_text_width(ui_small(), nav), top + 4, ui_small(), nav, RGB(t->dim), -1, 0);
    }
    {  // the input, wrapped per character so the cursor cell is known
        std::vector<uint32_t> cps;
        int                   curIdx = 0;
        for (const char* q = v.input.c_str(); *q;) {
            if ((size_t)(q - v.input.c_str()) == v.cur) curIdx = (int)cps.size();
            cps.push_back(utf8_next(&q));
        }
        if (v.cur >= v.input.size()) curIdx = (int)cps.size();
        int nlines = (int)cps.size() / cols + 1, curLine = curIdx / cols;
        int first  = nlines > rows ? nlines - rows : 0;
        if (curLine < first) first = curLine;
        for (int i = 0; i <= (int)cps.size(); i++) {
            int line = i / cols;
            if (line < first || line >= first + rows) continue;
            int  x = 20 + (i % cols) * f->w, y = top + 4 + (line - first) * f->h;
            bool atCur = i == curIdx;
            if (atCur) gfx_fill(x, y, f->w, f->h, RGB(t->accent));
            if (i < (int)cps.size()) gfx_glyph(x, y, f, cps[i], RGB(atCur ? t->bg : t->fg), -1, 0);
        }
    }
    if (v.input.empty()) {
        const char* hint = c ? "Type to talk. Tab: next channel. /help" : "/join #channel to start.";
        gfx_text(20 + f->w, top + 4, f, hint, RGB(t->dim), -1, GFX_W - 60);
    }
    ui_theme_override = nullptr;
    gfx_present();
}

static void show_people(void) {
    std::vector<String> m;
    LOCK();
    Chan* c = ircChan(ircActive());
    if (c) m = c->members;
    std::string title = c ? std::string("People in ") + c->name.c_str() : "People";
    UNLOCK();
    std::sort(m.begin(), m.end(), [](const String& a, const String& b) { return strcasecmp(a.c_str(), b.c_str()) < 0; });
    static std::vector<ui_item_t>   items;
    static std::vector<std::string> looks;
    items.clear();
    looks.clear();
    looks.reserve(m.size());
    LOCK();
    for (auto& n : m) {
        uint8_t l = comicLookFor(n.c_str());
        int     ch = l == LOOK_SELF ? (ART_SELF >= 0 ? ART_SELF : 0) : l % max(1, ART_NCHARS);
        looks.push_back(ART_NCHARS > 0 ? ART_CHARS[ch].name : "");
    }
    UNLOCK();
    for (size_t i = 0; i < m.size(); i++) items.push_back({m[i].c_str(), looks[i].c_str()});
    int         sel      = 0;
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    ui_list(title.c_str(), items.data(), (int)items.size(), &sel, hints, NULL, "Nobody (yet).");
}

static void set_character(int c) {
    settings.character = c;
    settings_save();
    // Only drawn here: no "# Appears as" announcement in the channel.
    LOCK();
    ART_SELF = c;
    UNLOCK();
}

// "# Appears as X" sent by ourselves from another client (ccLock held): keep it as our character
static void self_look(int c) {
    if (settings.character == c) return;
    settings.character = c;
    settings_save();
}

static void set_background(View& v, int b) {
    if (b < 0 || b >= ART_NBGS) return;
    settings.background = b;
    settings_save();
    ui_busy("Backdrop", "Drawing...");
    LOCK();
    renderSetBackground(b);
    UNLOCK();
    v.drawnBg = -1;
}

static void join_prompt(void) {
    char ch[48] = "#";
    if (!ui_input("Join", "Channel:", ch, sizeof(ch), false) || !ch[0] || !strcmp(ch, "#")) return;
    LOCK();
    ircJoin(ch);
    UNLOCK();
}

// Channel list: Enter switches, the triangle joins one, the square leaves the selected one
static void pick_channel(void) {
    static int sel;
    for (;;) {
        static std::vector<ui_item_t>   items;
        static std::vector<std::string> names, details;
        items.clear();
        names.clear();
        details.clear();
        LOCK();
        int n = ircChanCount();
        sel   = ircActive();
        for (int i = 0; i < n; i++) {
            Chan* c = ircChan(i);
            names.push_back(c->name.c_str());
            char d[48];
            if (c->query) snprintf(d, sizeof(d), c->unread ? "private, %d new" : "private", c->unread);
            else if (!c->in) snprintf(d, sizeof(d), "joining...");
            else if (c->mention) snprintf(d, sizeof(d), "%d new, mentions you", c->unread);
            else if (c->unread) snprintf(d, sizeof(d), "%d new", c->unread);
            else snprintf(d, sizeof(d), "%d people", (int)c->members.size());
            details.push_back(d);
        }
        UNLOCK();
        for (size_t i = 0; i < names.size(); i++) items.push_back({names[i].c_str(), details[i].c_str()});
        const char* hints[6] = {"Back", "Join", "Leave", NULL, NULL, NULL};
        int r = ui_list("Channels", items.data(), (int)items.size(), &sel, hints, "Switch", "No channels: join one.");
        if (r == 'E' && sel >= 0 && sel < (int)items.size()) {
            LOCK();
            ircSetActive(sel);
            UNLOCK();
            return;
        }
        if (r == 1) {
            join_prompt();
            return;
        }
        if (r == 2 && sel >= 0 && sel < (int)items.size()) {
            char q[96];
            snprintf(q, sizeof(q), "Close %s?", names[sel].c_str());
            if (ui_confirm("Leave channel", q)) {
                LOCK();
                ircPart(sel, nullptr);
                UNLOCK();
            }
            continue;
        }
        return;
    }
}

static const char* HELP =
    "/join #chan  /part [reason]  /query nick [text]  /msg nick text  /me action  /nick name  /topic text  "
    "/quote raw  /text  /comic  "
    "- Tab: complete a nick, or /topic with the topic; in an empty line Tab / Shift+Tab or Alt+1..9 switch "
    "channel - Fn+Esc: back to the launcher";

// Text typed in the input box: a message or a command (ccLock held by the caller)
static bool send_line(View& v, const std::string& line) {
    bool        ok = true;
    const char* s  = line.c_str();
    Chan*       c  = ircChan(ircActive());
    if (ircIsLounge()) {  // The Lounge runs the commands; only the view is ours
        std::string l = line;
        for (auto& ch : l) ch = (char)tolower((unsigned char)ch);
        if (l == "/text" || l == "/comic") {
            v.text = l == "/text";
            return true;
        }
        if (l == "/help") {
            ircNote("The Lounge runs the commands: /join /part /query /msg /me /nick /topic ... "
                    "Here: /text, /comic, Tab / Shift+Tab or Alt+1..9 to switch.");
            return true;
        }
        return ircInput(s);
    }
    if (s[0] == '/' && s[1] != '/') {
        size_t      sp  = line.find(' ');
        std::string cmd = line.substr(1, sp == std::string::npos ? std::string::npos : sp - 1);
        std::string arg = sp == std::string::npos ? "" : line.substr(sp + 1);
        for (auto& ch : cmd) ch = (char)tolower((unsigned char)ch);
        if (cmd == "me") {
            ok = ircAction(arg.c_str());
        } else if ((cmd == "join" || cmd == "j") && !arg.empty()) {
            ircJoin(arg.substr(0, arg.find(' ')).c_str());
        } else if (cmd == "part" || cmd == "leave" || cmd == "close") {
            if (c) ircPart(ircActive(), arg.c_str());
        } else if (cmd == "nick" && valid_nick(arg.c_str()) && arg.size() < sizeof(settings.nick)) {
            ircNickChange(arg.c_str());
            strlcpy(settings.nick, arg.c_str(), sizeof(settings.nick));
            settings_save();
        } else if (cmd == "msg" && arg.find(' ') != std::string::npos) {
            std::string to = arg.substr(0, arg.find(' ')), text = arg.substr(arg.find(' ') + 1);
            ok = ircPrivmsg(to.c_str(), text.c_str());
        } else if ((cmd == "query" || cmd == "q") && !arg.empty()) {
            size_t      sp2 = arg.find(' ');
            std::string to  = arg.substr(0, sp2);
            ircQuery(to.c_str());
            if (sp2 != std::string::npos) ok = ircPrivmsg(to.c_str(), arg.substr(sp2 + 1).c_str());
        } else if (cmd == "topic" && c) {
            ok = ircRaw((std::string("TOPIC ") + c->name.c_str() + (arg.empty() ? "" : " :" + arg)).c_str());
        } else if (cmd == "quote" || cmd == "raw") {
            ok = ircRaw(arg.c_str());
        } else if (cmd == "text" || cmd == "comic") {
            v.text = cmd == "text";
        } else {
            ircNote(HELP);
        }
    } else {
        if (s[0] == '/') s++;  // "//text" sends "/text"
        ok = ircSend(s);
    }
    return ok;
}

static void utf8_append(std::string& s, uint32_t cp) {
    if (cp < 0x80) s += (char)cp;
    else if (cp < 0x800) { s += (char)(0xC0 | (cp >> 6)); s += (char)(0x80 | (cp & 63)); }
    else if (cp < 0x10000) { s += (char)(0xE0 | (cp >> 12)); s += (char)(0x80 | ((cp >> 6) & 63)); s += (char)(0x80 | (cp & 63)); }
    else { s += (char)(0xF0 | (cp >> 18)); s += (char)(0x80 | ((cp >> 12) & 63)); s += (char)(0x80 | ((cp >> 6) & 63)); s += (char)(0x80 | (cp & 63)); }
}

static void input_insert(View& v, uint32_t cp) {
    std::string e;
    utf8_append(e, cp);
    if (v.cur > v.input.size()) v.cur = v.input.size();
    v.input.insert(v.cur, e);
    v.cur += e.size();
}
static size_t utf8_prev_at(const std::string& s, size_t i) {
    if (!i) return 0;
    i--;
    while (i > 0 && (s[i] & 0xC0) == 0x80) i--;
    return i;
}
static size_t utf8_next_at(const std::string& s, size_t i) {
    if (i >= s.size()) return s.size();
    i++;
    while (i < s.size() && (s[i] & 0xC0) == 0x80) i++;
    return i;
}
static void input_set(View& v, const std::string& text) {
    v.input = text;
    v.cur   = text.size();
}

static void utf8_pop(std::string& s) {
    while (!s.empty() && (s.back() & 0xC0) == 0x80) s.pop_back();
    if (!s.empty()) s.pop_back();
}

// Tab: complete the nick before the cursor (again: the next one), or "/topic" with the channel's topic.
// Returns false when there is nothing to complete. ccLock held.
static bool tab_complete(View& v, Chan* c, bool back) {
    if (v.tabIdx >= 0 && !v.tabMatches.empty()) {  // Tab again: the next match
        int n    = (int)v.tabMatches.size();
        v.tabIdx = ((v.tabIdx + (back ? -1 : 1)) % n + n) % n;
    } else {
        if (!c) return false;
        std::string low = v.input;
        for (auto& ch : low) ch = (char)tolower((unsigned char)ch);
        while (!low.empty() && low.back() == ' ') low.pop_back();
        if (low == "/topic") {
            if (!c->topic.length()) return false;
            input_set(v, std::string("/topic ") + c->topic.c_str());
            return true;
        }
        if (v.cur > v.input.size()) v.cur = v.input.size();
        size_t start = v.cur;
        while (start > 0 && v.input[start - 1] != ' ') start--;
        std::string word = v.input.substr(start, v.cur - start);
        if (word.empty()) return false;
        v.tabMatches.clear();
        auto add = [&](const char* name) {
            if (!strncasecmp(name, word.c_str(), word.size())) v.tabMatches.push_back(name);
        };
        if (word[0] == '#' || word[0] == '&') {
            for (int i = 0; i < ircChanCount(); i++) add(ircChan(i)->name.c_str());
        } else {
            for (auto& m : c->members)
                if (strcasecmp(m.c_str(), ircNick())) add(m.c_str());
        }
        if (v.tabMatches.empty()) return false;
        std::sort(v.tabMatches.begin(), v.tabMatches.end(),
                  [](const std::string& a, const std::string& b) { return strcasecmp(a.c_str(), b.c_str()) < 0; });
        v.tabStart = start;
        v.tabIdx   = back ? (int)v.tabMatches.size() - 1 : 0;
    }
    // a nick at the start of the line gets ": " (addressing someone), elsewhere a space
    std::string m      = v.tabMatches[v.tabIdx];
    bool        nick   = m[0] != '#' && m[0] != '&';
    std::string suffix = (v.tabStart == 0 && nick) ? ": " : " ";
    v.input.replace(v.tabStart, v.cur - v.tabStart, m + suffix);
    v.cur = v.tabStart + m.size() + suffix.size();
    return true;
}

static void switch_chan(int delta) {
    int n = ircChanCount();
    if (n) ircSetActive(((ircActive() + delta) % n + n) % n);
}

// The Lounge gave a new session token (ccLock held): keep it instead of the password
static int  g_session_server = -1;
static void lounge_token(const char* token) {
    int i = g_session_server;
    if (i < 0 || i >= servers_count) return;
    strlcpy(servers[i].token, token, sizeof(servers[i].token));
    if (token[0]) servers[i].password[0] = 0;
    servers_save();
}

static void comic_session(const server_t& srv, int index) {
    IrcConfig cfg = {};
    strlcpy(cfg.host, srv.host, sizeof(cfg.host));
    cfg.port = (uint16_t)srv.port;
    cfg.tls  = srv.tls;
    strlcpy(cfg.nick, settings.nick, sizeof(cfg.nick));
    strlcpy(cfg.channels, srv.channel, sizeof(cfg.channels));
    strlcpy(cfg.password, srv.password, sizeof(cfg.password));
    strlcpy(cfg.realname, settings.realname, sizeof(cfg.realname));

    View* vp = new View();
    View& v  = *vp;
    v.text   = settings.text_mode;
    for (int i = 0; i < CC_PANELS; i++) {
        v.drawnSeq[i] = 0xFFFFFFFF;
        v.drawnRev[i] = 0;
    }
    for (int i = 0; i < CC_PANELS; i++)
        if (!v.spr[i].createSprite(PW, PH)) {
            ui_message("Comic Chat", "Not enough memory for the panels.");
            delete vp;
            return;
        }
    panelY    = UI_HEADER_H + 6;
    int total = CC_PANELS * v.spr[0].pwidth() + (CC_PANELS - 1) * PANEL_GAP;
    for (int i = 0; i < CC_PANELS; i++) panelX[i] = (GFX_W - total) / 2 + i * (v.spr[0].pwidth() + PANEL_GAP);

    ui_busy("Comic Chat", "Drawing the backdrop...");
    if (!ccLock) ccLock = xSemaphoreCreateRecursiveMutex();
    LOCK();
    comicInit();
    ART_SELF = settings.character;
    renderSetBackground(settings.background < ART_NBGS ? settings.background : ART_BG_DEFAULT);
    UNLOCK();
    ircOnSelfLook = self_look;
    if (srv.kind == SERVER_LOUNGE) {
        LoungeConfig lc = {};
        strlcpy(lc.host, srv.host, sizeof(lc.host));
        lc.port = (uint16_t)srv.port;
        strlcpy(lc.path, srv.path[0] ? srv.path : "/", sizeof(lc.path));
        strlcpy(lc.user, srv.user, sizeof(lc.user));
        strlcpy(lc.password, srv.password, sizeof(lc.password));
        strlcpy(lc.token, srv.token, sizeof(lc.token));
        lc.onToken       = lounge_token;
        g_session_server = index;
        ircStartLounge(lc);
    } else {
        ircStart(cfg);
    }

    const char* (*old_status)(void) = ui_status_text;
    ui_status_text                  = view_status;
    int64_t last_status             = 0;
    for (;;) {
        // keyboard
        ukey_t k;
        int    wait = 40;
        while (ui_get_key(&k, wait)) {
            wait      = 0;
            bool fn   = (k.mods & BSP_INPUT_MODIFIER_FUNCTION) != 0;
            bool alt  = (k.mods & BSP_INPUT_MODIFIER_ALT) != 0;
            int  si   = fn ? -1 : ui_symbol_index(&k);
            v.dirty   = true;
            if (si == 1) {  // menu
                enum { M_BACK, M_JOIN, M_PART, M_VIEW, M_LOOK, M_NICK, M_CHAR, M_BG, M_PEOPLE, M_ROTATE, M_QUIT, M_EXIT };
                static int msel = 0;
                ui_item_t  items[] = {
                    {"Back", NULL},
                    {"Join a channel", NULL},
                    {"Leave this channel", NULL},
                    {v.text ? "Comic view" : "Plain IRC view", NULL},
                    {"Colours and font", themes[settings.text_theme].name},
                    {"Change nick", settings.nick},
                    {"My character", settings.character >= 0 && settings.character < ART_NCHARS ? ART_CHARS[settings.character].name : "automatic"},
                    {"Backdrop", settings.background < ART_NBGS ? ART_BGS[settings.background].name : NULL},
                    {"People in this channel", NULL},
                    {"Rotate automatically", gfx_autorotate() ? "on" : "off"},
                    {"Disconnect", "back to the server list"},
                    {"Quit to launcher", NULL},
                };
                const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
                // the Tanmatsu's picture does not turn with it: no rotation line there
                if (CC_TANMATSU) memmove(&items[M_ROTATE], &items[M_ROTATE + 1], 2 * sizeof(items[0]));
                if (ui_list("Comic Chat", items, CC_TANMATSU ? 11 : 12, &msel, hints, "Select", NULL) == 'E') {
                    int m = CC_TANMATSU && msel >= M_ROTATE ? msel + 1 : msel;
                    if (m == M_JOIN) join_prompt();
                    else if (m == M_PART) {
                        LOCK();
                        if (ircActive() >= 0) ircPart(ircActive(), nullptr);
                        UNLOCK();
                    } else if (m == M_VIEW) {
                        v.text             = !v.text;
                        settings.text_mode = v.text;
                        settings_save();
                    } else if (m == M_LOOK) {
                        screen_appearance();
                    } else if (m == M_NICK) {
                        char n[17];
                        strlcpy(n, settings.nick, sizeof(n));
                        if (ui_input("Nick", "Your nick:", n, sizeof(n), false)) {
                            if (valid_nick(n)) {
                                LOCK();
                                send_line(v, std::string("/nick ") + n);
                                UNLOCK();
                            } else ui_message("Nick", "Letters, digits and -_[]{}\\`^| only, not starting with a digit.");
                        }
                    } else if (m == M_CHAR) {
                        int c = pick_character("My character", settings.character, true);
                        if (c >= -1) set_character(c);
                    } else if (m == M_BG) {
                        set_background(v, pick_background(settings.background));
                    } else if (m == M_PEOPLE) {
                        show_people();
                    } else if (m == M_ROTATE) {
                        gfx_set_autorotate(!gfx_autorotate());
                    } else if (m == M_QUIT) {
                        if (ui_confirm("Disconnect", "Disconnect from the server?")) goto leave;
                    } else if (m == M_EXIT) {
                        if (ui_confirm("Quit", "Disconnect and go back to the launcher?")) {
                            ui_busy("Comic Chat", "Leaving...");
                            ircStop();
                            bsp_device_restart_to_launcher();
                        }
                    }
                }
                continue;
            }
            if (si == 2) {
                pick_channel();
                continue;
            }
            if (si == 3) {
                v.text             = !v.text;
                settings.text_mode = v.text;
                settings_save();
                continue;
            }
            if (si == 4) {
                show_people();
                continue;
            }
            if (si == 0) {
                if (ui_confirm("Disconnect", "Disconnect from the server?")) goto leave;
                continue;
            }
            LOCK();
            Chan* c = ircChan(ircActive());
            if (si == 5) {
                if (c) {
                    c->live     = true;
                    c->textBack = 0;
                }
            }
            bool is_tab = k.type == UK_NAV && k.nav == BSP_INPUT_NAVIGATION_KEY_TAB;
            if (!is_tab && !(k.type == UK_CHAR && k.cp == '\t')) v.tabIdx = -1;  // any other key ends completing
            if (si == 5) {
            } else if (k.type == UK_CHAR && k.cp < 0x20) {
                // Tab and other control characters come as keys too: they are not typed
            } else if (k.type == UK_CHAR) {
                if (alt && k.cp >= '1' && k.cp <= '9') {
                    if ((int)(k.cp - '1') < ircChanCount()) ircSetActive(k.cp - '1');
                } else {
                    if (v.input.size() < 400) input_insert(v, k.cp);
                    v.histPos = -1;
                }
            } else if (k.type == UK_NAV) {
                switch (k.nav) {
                    case BSP_INPUT_NAVIGATION_KEY_TAB: {
                        bool back = (k.mods & BSP_INPUT_MODIFIER_SHIFT) != 0;
                        // Tab completes the nick (or /topic); in an empty line it switches channel
                        if (!tab_complete(v, c, back) && v.input.empty()) switch_chan(back ? -1 : 1);
                        break;
                    }
                    case BSP_INPUT_NAVIGATION_KEY_HOME: v.cur = 0; break;
                    case BSP_INPUT_NAVIGATION_KEY_END: v.cur = v.input.size(); break;
                    case BSP_INPUT_NAVIGATION_KEY_LEFT:
                        if (!v.input.empty()) v.cur = fn ? 0 : utf8_prev_at(v.input, v.cur);  // walk through the text
                        else if (v.text) step_text(c, fn ? -1000 : -1);
                        else step_comic(c, fn ? -1000 : -1);
                        break;
                    case BSP_INPUT_NAVIGATION_KEY_RIGHT:
                        if (!v.input.empty()) v.cur = fn ? v.input.size() : utf8_next_at(v.input, v.cur);
                        else if (fn && c) {
                            c->live     = true;
                            c->textBack = 0;
                        } else if (v.text) step_text(c, +1);
                        else step_comic(c, +1);
                        break;
                    case BSP_INPUT_NAVIGATION_KEY_UP:
                        if (fn) {
                            if (v.text) step_text(c, -1);
                            else step_comic(c, -1);
                        } else if (!v.history.empty()) {
                            v.histPos = v.histPos < 0 ? (int)v.history.size() - 1 : max(0, v.histPos - 1);
                            input_set(v, v.history[v.histPos]);
                        }
                        break;
                    case BSP_INPUT_NAVIGATION_KEY_DOWN:
                        if (fn) {
                            if (v.text) step_text(c, +1);
                            else step_comic(c, +1);
                        } else if (v.histPos >= 0) {
                            v.histPos++;
                            if (v.histPos >= (int)v.history.size()) {
                                v.histPos = -1;
                                v.input.clear();
                                v.cur = 0;
                            } else input_set(v, v.history[v.histPos]);
                        }
                        break;
                    case BSP_INPUT_NAVIGATION_KEY_BACKSPACE:
                        if (v.cur > v.input.size()) v.cur = v.input.size();
                        if (fn) {  // Fn+Backspace: delete the character under the cursor
                            v.input.erase(v.cur, utf8_next_at(v.input, v.cur) - v.cur);
                        } else if (v.cur > 0) {
                            size_t p = utf8_prev_at(v.input, v.cur);
                            v.input.erase(p, v.cur - p);
                            v.cur = p;
                        }
                        break;
                    case BSP_INPUT_NAVIGATION_KEY_ESC:
                        if (fn) {  // Fn+Esc: back to the launcher
                            UNLOCK();
                            ui_busy("Comic Chat", "Leaving...");
                            ircStop();
                            bsp_device_restart_to_launcher();
                        }
                        v.input.clear();
                        v.cur = 0;
                        v.histPos = -1;
                        break;
                    case BSP_INPUT_NAVIGATION_KEY_RETURN:
                        if (!v.input.empty()) {
                            if (send_line(v, v.input)) {
                                v.history.push_back(v.input);
                                if (v.history.size() > 30) v.history.erase(v.history.begin());
                                v.input.clear();
                                v.cur = 0;
                                v.histPos = -1;
                                Chan* a   = ircChan(ircActive());
                                if (a) {
                                    a->live     = true;
                                    a->textBack = 0;
                                }
                            } else {
                                ircNote(c ? "Not connected or not in the channel yet: the message was not sent."
                                          : "No channel: /join #channel first.",
                                        true);
                            }
                        }
                        break;
                    default: break;
                }
            }
            UNLOCK();
        }

        LOCK();
        Chan* c = ircChan(ircActive());
        if (!v.text) {
            int r = right_index(c);
            // the right-hand panel is r, the ones to its left the panels before it
            for (int i = 0; i < CC_PANELS; i++)
                if (render_slot(v, CC_PANELS - 1 - i, r < 0 ? -1 : r - i)) v.dirty = true;
            v.drawnBg = renderBackground();
        }
        uint32_t rev = ircRevision();
        if (rev != v.seenRev) {
            v.seenRev = rev;
            v.dirty   = true;
        }
        int64_t now = esp_timer_get_time();
        static int64_t last_heap;
        if (now - last_heap > 60000000) {  // for the serial log: memory over time
            last_heap = now;
            size_t lines = 0;
            for (int i = 0; i < ircChanCount(); i++) lines += ircChan(i)->log.size();
            printf("heap: internal %u free (min %u), psram %u free; %d tabs, %u log lines\n",
                   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                   (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                   (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), ircChanCount(), (unsigned)lines);
        }
        if (now - last_status > 1000000) {
            last_status   = now;
            std::string st = std::string(net_status()) + "  " + ircStatus().c_str();
            if (st != g_status) {
                g_status = st;
                v.dirty  = true;
            }
        }
        if (v.dirty) {
            draw_view(v);
            v.dirty = false;
        }
        UNLOCK();
    }
leave:
    ui_busy("Comic Chat", "Leaving...");
    ircStop();
    ui_status_text = old_status;
    delete vp;
}

// ---------------------------------------------------------------- servers and settings

// Asks first; true when the server was deleted
static bool delete_server(int index) {
    if (index < 0 || index >= servers_count) return false;
    char text[96];
    snprintf(text, sizeof(text), "Delete '%s'?", servers[index].name[0] ? servers[index].name : servers[index].host);
    if (!ui_confirm("Delete server", text)) return false;
    memmove(&servers[index], &servers[index + 1], (servers_count - index - 1) * sizeof(server_t));
    servers_count--;
    servers_save();
    return true;
}

static void edit_server(int index, bool is_new) {
    server_t s = is_new ? server_t{"", "", 6697, true, "", "", SERVER_IRC, "", "", ""} : servers[index];
    if (is_new) {  // which kind?
        ui_item_t   kinds[] = {{"IRC server", "connect to an IRC network directly"},
                               {"The Lounge", "use your thelounge.chat account: stays online, keeps history"}};
        int         k       = 0;
        const char* h[6]    = {"Back", NULL, NULL, NULL, NULL, NULL};
        if (ui_list("New server", kinds, 2, &k, h, "Choose", NULL) != 'E') return;
        if (k == 1) {
            s.kind = SERVER_LOUNGE;
            s.port = 443;
            strlcpy(s.path, "/", sizeof(s.path));
        }
    }
    enum { F_NAME, F_HOST, F_PORT, F_TLS, F_CHANNELS, F_PASSWORD, F_PATH, F_USER, F_FORGET, F_DELETE };
    static int sel = 0;
    sel            = 0;
    for (;;) {
        bool      lounge = s.kind == SERVER_LOUNGE;
        char      port[8];
        snprintf(port, sizeof(port), "%d", s.port);
        ui_item_t items[12];
        int       field[12], n = 0;
        auto      add = [&](int f, const char* text, const char* detail) {
            field[n] = f;
            items[n++] = {text, detail};
        };
        add(F_NAME, "Name", s.name[0] ? s.name : "-");
        add(F_HOST, lounge ? "Address" : "Server", s.host[0] ? s.host : "-");
        add(F_PORT, "Port", port);
        if (lounge) {
            add(F_PATH, "Path", s.path[0] ? s.path : "/");
            add(F_USER, "User", s.user[0] ? s.user : "-");
            add(F_PASSWORD, "Password", s.token[0] ? "logged in" : s.password[0] ? "set" : "ask when connecting");
            if (s.token[0]) add(F_FORGET, "Log out", "forget the session on this device");
        } else {
            add(F_TLS, "TLS", s.tls ? "on" : "off (plain text)");
            add(F_CHANNELS, "Channels", s.channel[0] ? s.channel : "(ask)");
            add(F_PASSWORD, "Server password", s.password[0] ? "set" : "none");
        }
        if (!is_new) add(F_DELETE, "Delete server", NULL);
        // the cross (F1) and Esc cancel, as everywhere; the last key (F6) saves
        const char* hints[6] = {"Cancel", NULL, NULL, NULL, NULL, "Save"};
        int         r = ui_list(is_new ? (lounge ? "New: The Lounge" : "New server") : "Edit server", items, n, &sel, hints,
                                "Change", NULL);
        if (r == 0 || r == -1) {
            bool changed = is_new ? (s.host[0] || s.name[0]) : memcmp(&s, &servers[index], sizeof(s)) != 0;
            if (!changed || ui_confirm("Server", "Discard the changes?")) return;
            continue;
        }
        if (r == 5) {
            if (!s.host[0] || (lounge && !s.user[0])) {
                ui_message("Server", lounge ? "An address and a user are needed." : "A server address is needed.");
                continue;
            }
            if (!s.name[0]) strlcpy(s.name, lounge ? "The Lounge" : s.host, sizeof(s.name));
            if (is_new) {
                if (servers_count >= MAX_SERVERS) return;
                servers[servers_count++] = s;
            } else {
                servers[index] = s;
            }
            servers_save();
            return;
        }
        if (r != 'E' || sel < 0 || sel >= n) continue;
        switch (field[sel]) {
            case F_NAME: ui_input("Name", "Name in the list:", s.name, sizeof(s.name), false); break;
            case F_HOST:
                if (lounge) {
                    // accept a pasted URL: https://host[:port]/path
                    char url[128];
                    strlcpy(url, s.host, sizeof(url));
                    if (!ui_input("Address", "Host name or URL of The Lounge:", url, sizeof(url), false)) break;
                    char* h = url;
                    if (!strncmp(h, "https://", 8)) { h += 8; s.port = 443; }
                    else if (!strncmp(h, "http://", 7)) { h += 7; s.port = 80; }
                    char* slash = strchr(h, '/');
                    if (slash) {
                        strlcpy(s.path, slash, sizeof(s.path));
                        *slash = 0;
                    }
                    char* colon = strchr(h, ':');
                    if (colon) {
                        s.port = atoi(colon + 1);
                        *colon = 0;
                    }
                    strlcpy(s.host, h, sizeof(s.host));
                } else {
                    ui_input("Server", "Host name:", s.host, sizeof(s.host), false);
                }
                break;
            case F_PORT:
                if (ui_input("Port", lounge ? "Port (443 for https, 80 or 9000 plain):" : "Port (6697 for TLS, 6667 plain):",
                             port, sizeof(port), false) &&
                    atoi(port) > 0 && atoi(port) < 65536)
                    s.port = atoi(port);
                break;
            case F_TLS:
                s.tls = !s.tls;
                if (s.port == 6697 && !s.tls) s.port = 6667;
                else if (s.port == 6667 && s.tls) s.port = 6697;
                break;
            case F_CHANNELS:
                ui_input("Channels", "Channels, comma separated (empty: ask):", s.channel, sizeof(s.channel), false);
                break;
            case F_PATH: ui_input("Path", "Path of The Lounge on the server (usually /):", s.path, sizeof(s.path), false); break;
            case F_USER: ui_input("User", "Your The Lounge user name:", s.user, sizeof(s.user), false); break;
            case F_PASSWORD:
                if (lounge)
                    ui_input("Password",
                             "Password (empty: ask when connecting). After logging in only a session token is kept.",
                             s.password, sizeof(s.password), true);
                else
                    ui_input("Server password", "Password (empty: none):", s.password, sizeof(s.password), true);
                break;
            case F_FORGET: s.token[0] = 0; break;
            case F_DELETE:
                if (delete_server(index)) return;
                break;
        }
    }
}

static void theme_preview(int i) { settings.theme = i; }

static void screen_settings(void) {
    static int sel = 0;
    for (;;) {
        const char* chr = settings.character >= 0 && settings.character < ART_NCHARS ? ART_CHARS[settings.character].name : "automatic";
        const char* bg  = settings.background < ART_NBGS ? ART_BGS[settings.background].name : "-";
        ui_item_t   items[] = {
            {"Nick", settings.nick}, {"Real name", settings.realname}, {"My character", chr},
            {"Backdrop", bg},        {"Menu theme", themes[settings.theme].name},
            {"Start in", settings.text_mode ? "plain IRC view" : "comic view"},
            {"Chat colours and font", themes[settings.text_theme].name},
        };
        const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
        if (ui_list("Settings", items, 7, &sel, hints, "Change", NULL) != 'E') {
            settings_save();
            return;
        }
        if (sel == 0) {
            char n[17];
            strlcpy(n, settings.nick, sizeof(n));
            if (ui_input("Nick", "Your nick:", n, sizeof(n), false)) {
                if (valid_nick(n)) strlcpy(settings.nick, n, sizeof(settings.nick));
                else ui_message("Nick", "Letters, digits and -_[]{}\\`^| only, not starting with a digit.");
            }
        }
        if (sel == 1) ui_input("Real name", "Shown in /whois:", settings.realname, sizeof(settings.realname), false);
        if (sel == 2) {
            int c = pick_character("My character", settings.character, true);
            if (c >= -1) settings.character = c;
        }
        if (sel == 3) {
            int b = pick_background(settings.background);
            if (b >= 0) settings.background = b;
        }
        if (sel == 4) {
            int orig = settings.theme, cur = settings.theme;
            static std::vector<ui_item_t> it;
            it.clear();
            for (int i = 0; i < themes_count; i++) it.push_back({themes[i].name, i == orig ? "current" : nullptr});
            ui_list_on_move = theme_preview;
            settings.theme  = ui_list("Menu theme", it.data(), (int)it.size(), &cur, hints, "Choose", NULL) == 'E' ? cur : orig;
        }
        if (sel == 5) settings.text_mode = !settings.text_mode;
        if (sel == 6) screen_appearance();
        settings_save();
    }
}

static void screen_servers(void) {
    static int sel = 0;
    for (;;) {
        static ui_item_t items[MAX_SERVERS];
        static char      details[MAX_SERVERS][80];
        for (int i = 0; i < servers_count; i++) {
            if (servers[i].kind == SERVER_LOUNGE)
                snprintf(details[i], sizeof(details[i]), "The Lounge  %s@%s", servers[i].user, servers[i].host);
            else
                snprintf(details[i], sizeof(details[i]), "%s%s%s", servers[i].channel, servers[i].channel[0] ? "  " : "",
                         servers[i].host);
            items[i] = {servers[i].name, details[i]};
        }
        const char* hints[6] = {"Quit", "New", servers_count ? "Edit" : NULL, servers_count ? "Delete" : NULL,
                                 "Settings", NULL};
        int         r        = ui_list("Comic Chat", items, servers_count, &sel, hints, "Connect", "No servers: add one with the triangle key.");
        if (r == 'E' && sel < servers_count) {
            server_t s = servers[sel];
            if (s.kind == SERVER_LOUNGE && !s.token[0] && !s.password[0]) {
                // only for this login: once logged in, a session token is kept instead
                if (!ui_input("The Lounge", "Password:", s.password, sizeof(s.password), true) || !s.password[0]) continue;
            }
            if (s.kind == SERVER_IRC && !s.channel[0]) {
                char ch[48] = "#";
                if (!ui_input("Channel", "Which channel?", ch, sizeof(ch), false) || !ch[0] || !strcmp(ch, "#")) continue;
                if (ch[0] != '#' && ch[0] != '&') {
                    memmove(ch + 1, ch, sizeof(ch) - 1);
                    ch[0] = '#';
                }
                strlcpy(s.channel, ch, sizeof(s.channel));
            }
            if (!net_is_connected()) {
                ui_busy("Comic Chat", "Waiting for WiFi...");
                if (!net_wait_connected(20000)) {
                    ui_message("No network", "Not connected to WiFi. Set up WiFi in the launcher settings.");
                    continue;
                }
            }
            comic_session(s, sel);
        }
        if (r == -1 || r == 0) return;
        if (r == 1) edit_server(servers_count, true);
        if (r == 2 && servers_count) edit_server(sel, false);
        if (r == 3 && servers_count) delete_server(sel);
        if (r == 4) screen_settings();
    }
}

static void art_progress(int pct) {
    char t[48];
    snprintf(t, sizeof(t), "Downloading the drawings... %d%%", pct);
    ui_busy("Comic Chat", t);
}

// The drawings: from art.bin next to the app, or downloaded once from the web flasher's site
static void load_art(void) {
    ui_busy("Comic Chat", "Loading the drawings...");
    char err[200] = "";
    bool missing;
    if (artBlobLoad(err, sizeof(err), &missing)) return;
    for (;;) {
        char text[400];
        snprintf(text, sizeof(text),
                 "%s Download them now (2 MB, from sebastius.github.io)? They are kept on the SD card, or "
                 "else in the internal storage.",
                 err);
        if (!ui_confirm("Comic Chat", text)) bsp_device_restart_to_launcher();
        if (!net_is_connected()) {
            ui_busy("Comic Chat", "Waiting for WiFi...");
            if (!net_wait_connected(20000)) {
                strlcpy(err, "Not connected to WiFi (set it up in the launcher).", sizeof(err));
                continue;
            }
        }
        err[0] = 0;
        if (artBlobDownload(art_progress, err, sizeof(err))) return;
    }
}

extern "C" void app_main(void) {
    // The launcher keeps the WiFi networks in NVS: never erase it here.
    esp_err_t res = nvs_flash_init();
    if (res != ESP_OK) ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(res));
    if (!gfx_init()) {
        ESP_LOGE(TAG, "display init failed");
        return;
    }
    ui_input_init();
    ui_status_text = net_status;
    bool stored    = store_init();
    // The art lives in art.bin next to the app (the AppFS bootloader can't map an app this big).
    // Mounting never formats (format_if_mount_failed = false in the BSP).
    bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd");
    ccLock = xSemaphoreCreateRecursiveMutex();
    net_start();
    load_art();
    // Times in the plain IRC view: Dutch time zone, clock from NTP once WiFi is up
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sntp);
    if (stored) selfreg("com.github.sebastius.comicchat");
    if (!stored) ui_message("Storage", "Could not open the internal storage (/int). Settings cannot be saved.");
    screen_servers();
    bsp_device_restart_to_launcher();
}
