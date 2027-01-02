// How it looks: each change shows at once, in the example and on the screen itself
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "md.h"

static const char example[] =
    "## Today\n- [x] Pick up *lanyard*\n- [ ] Solder **workshop**, 14:00\n- [ ] See the [map](map.md)\n";

enum { R_LANG, R_THEME, R_ACCENT, R_PATTERN, R_STRENGTH, R_READ, R_SOURCE, R_SIZE, R_SPACING, R_SMOOTH, R_NUMBERS, R_SPLIT,
       R_RATIO, R_BRIGHT, R_KEYS, ROWS };
static const char* const labels[ROWS] = {"Language / Taal", "Theme", "Accent colour", "Background", "Background strength", "Reading font",
                                         "Source font", "Text size", "Line spacing", "Text smoothing", "Line numbers",
                                         "Split", "Split ratio", "Brightness", "Keyboard light"};

static void value(int r, char* s, size_t n) {
    switch (r) {
        case R_LANG: snprintf(s, n, "%s", lang_names[settings.lang]); break;
        case R_THEME: snprintf(s, n, "%s", _(theme_names[settings.theme < theme_count ? settings.theme : 0])); break;
        case R_ACCENT: snprintf(s, n, "%s", _(accent_names[settings.accent < accent_count ? settings.accent : 0])); break;
        case R_PATTERN: snprintf(s, n, "%s", _(pattern_names[settings.pattern < pattern_count ? settings.pattern : 0])); break;
        case R_STRENGTH: snprintf(s, n, "%d%%", settings.strength); break;
        case R_READ: snprintf(s, n, "%s", fonts_name(fonts_find(settings.read_font))); break;
        case R_SOURCE: snprintf(s, n, "%s", fonts_name(fonts_find(settings.source_font))); break;
        case R_SIZE: snprintf(s, n, "%d px", settings.size); break;
        case R_SPACING: snprintf(s, n, "%d%%", settings.spacing); break;
        case R_SMOOTH: snprintf(s, n, "%s", settings.smooth ? _("On") : _("Off: sharp pixels")); break;
        case R_NUMBERS: snprintf(s, n, "%s", settings.numbers ? _("On") : _("Off")); break;
        case R_SPLIT: snprintf(s, n, "%s", settings.beside ? _("Side by side") : _("Above and below")); break;
        case R_RATIO: snprintf(s, n, "%d / %d", settings.split, 100 - settings.split); break;
        case R_BRIGHT:
        case R_KEYS: {
            int b = plat_brightness_get(r == R_KEYS);
            if (b >= 0) snprintf(s, n, "%d%%", b);
            else snprintf(s, n, "%s", b == -2 ? _("Enter: start the radio first") : _("Not with this radio firmware"));
            break;
        }
    }
}

static int around(int v, int by, int n) { return (v + by + n) % n; }
static int within(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void change(int r, int by) {
    switch (r) {
        case R_LANG: settings.lang = !settings.lang; break;
        case R_THEME: settings.theme = around(settings.theme, by, theme_count); break;
        case R_ACCENT: settings.accent = around(settings.accent, by, accent_count); break;
        case R_PATTERN: settings.pattern = around(settings.pattern, by, pattern_count); break;
        case R_STRENGTH: settings.strength = within(settings.strength + 10 * by, 0, 100); break;
        case R_READ:
            snprintf(settings.read_font, sizeof(settings.read_font), "%s",
                     fonts_name(around(fonts_find(settings.read_font), by, fonts_count())));
            break;
        case R_SOURCE:
            snprintf(settings.source_font, sizeof(settings.source_font), "%s",
                     fonts_name(around(fonts_find(settings.source_font), by, fonts_count())));
            break;
        case R_SIZE: settings.size = within(settings.size + by, 12, 40); break;
        case R_SPACING: settings.spacing = within(settings.spacing + 10 * by, 80, 160); break;
        case R_SMOOTH: settings.smooth = !settings.smooth; break;
        case R_NUMBERS: settings.numbers = !settings.numbers; break;
        case R_SPLIT: settings.beside = !settings.beside; break;
        case R_RATIO: settings.split = within(settings.split + 5 * by, 20, 80); break;
        case R_BRIGHT:
        case R_KEYS: {  // the keyboard may go dark, the display not
            int b = plat_brightness_get(r == R_KEYS);
            if (b >= 0) plat_brightness_set(r == R_KEYS, within((b + 2) / 5 * 5 + 5 * by, r == R_KEYS ? 0 : 5, 100));
            break;
        }
    }
}

void screen_look(void) {
    static int           sel = R_THEME;
    static const hints_t hints = {{"Back", "Reset"}};
    md_t                 m     = {0};
    settings_t           old   = settings;
    for (;;) {
#if ON_TANMATSU
        const int px = 428, py = 62, pw = 352, ph = 356, lx = 12, lw = 404, top = 56, row = 24, vx = 200, fs = 16;
#else
        const int px = 20, py = 62, pw = 680, ph = 172, lx = 20, lw = 680, top = 244, row = 28, vx = 236, fs = 18;
#endif
        ui_frame(":~/settings", _("Settings"), NULL, &hints);
        fill(px, py, pw, ph, T.bar);
        rect(px, py, pw, ph, T.rule);
        md_layout(&m, example, sizeof(example) - 1, pw - 40, settings.size, settings.spacing);
        clip_set(px + 1, py + 1, pw - 2, ph - 2);
        md_draw(&m, px + 20, py + 12, ph, 0, -1, -1);
#if ON_TANMATSU
        font_t sf = {FAM_SOURCE, 0, settings.size * 9 / 10};
        text(px + 20, py + 24 + m.height, sf, "- [ ] The source", -1, T.fg);
#endif
        clip_none();
        for (int i = 0; i < ROWS; i++) {
            int  y  = top + i * row, ty = y + (row - font_height(UI(fs))) / 2;
            bool on = i == sel;
            char v[64];
            if (on) {
                fill(lx, y, lw, row, T.active_bg);
                brackets(lx, y, lw, row, T.primary);
            }
            text(lx + 16, ty, UI(fs), _(labels[i]), -1, on ? T.active_fg : T.fg);
            value(i, v, sizeof(v));
            int x = lx + vx;
            if (on) text(x - 16, ty, UI(fs), "<", -1, T.h1);
            x = text_fit(x, ty, lw - vx - 30, UI(fs), v, T.h1);
            if (on) text(x + 8, ty, UI(fs), ">", -1, T.h1);
        }
        ui_show();
        key_ev_t k;
        if (!ui_key(&k, 1000)) continue;
        if (ui_back(&k)) break;
        int by = 0;
        if (k.code == K_UP) sel = around(sel, -1, ROWS);
        else if (k.code == K_DOWN || k.code == K_TAB) sel = around(sel, 1, ROWS);
        else if (k.code == K_LEFT) by = -1;
        else if (k.code == K_RIGHT || k.code == K_ENTER) by = 1;
        else if (k.code == K_TRIANGLE && ui_confirm("settings", _("Back to how it was at first? Your notes and the sync stay as they are."), _("reset"))) {
            settings_reset_look();
            settings_apply();
        }
        if (by && sel >= R_BRIGHT && plat_brightness_get(sel == R_KEYS) == -2) {
            ui_toast(_("Starting the radio..."));
            ui_frame(":~/settings", _("Settings"), NULL, &hints);
            ui_show();
            plat_brightness_prepare();
        } else if (by) {
            change(sel, by);
            if ((sel >= R_THEME && sel <= R_STRENGTH) || sel == R_READ || sel == R_SOURCE || sel == R_SMOOTH) settings_apply();
        }
    }
    free(m.text), free(m.runs), free(m.shapes), free(m.blocks), free(m.focus);
    if (memcmp(&old, &settings, sizeof(old))) settings_save();
}
