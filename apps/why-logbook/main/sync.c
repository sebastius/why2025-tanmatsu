// WiFi: the web page, the badge's own network, and the sync with a server. And the clock, without WiFi.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "qrcodegen.h"

void draw_qr(const char* s, int x, int y, int size) {
    static char     last[300];
    static uint8_t *q, *tmp;
    if (!q) {
        q   = plat_alloc(qrcodegen_BUFFER_LEN_MAX);
        tmp = plat_alloc(qrcodegen_BUFFER_LEN_MAX);
    }
    fill(x, y, size, size, 0xFFFFFF);
    if (!q || !tmp) return;
    if (strcmp(last, s)) {
        last[0] = 0;
        if (!qrcodegen_encodeText(s, tmp, q, qrcodegen_Ecc_LOW, 1, 40, qrcodegen_Mask_AUTO, true)) return;
        snprintf(last, sizeof(last), "%s", s);
    }
    int n = qrcodegen_getSize(q), k = size / (n + 8), o = (size - k * n) / 2;
    for (int j = 0; j < n; j++)
        for (int i = 0; i < n; i++)
            if (qrcodegen_getModule(q, i, j)) fill(x + o + i * k, y + o + j * k, k, k, 0x000000);
}

// ---- the clock ----

bool screen_clock(void) {
    static const hints_t hints = {{"Back", NULL, NULL, NULL, "Try WiFi"}};
    // The day after the last entry is a good guess
    struct tm tm = {.tm_year = 127, .tm_mon = 0, .tm_mday = 1, .tm_hour = 12, .tm_isdst = -1};
    char      last[11] = "";
    note_t*   notes;
    int       n = store_scan(&notes), f = 0;
    for (int i = 0; i < n; i++)
        if (notes[i].journal && strcmp(notes[i].path + 8, last) > 0) snprintf(last, sizeof(last), "%.10s", notes[i].path + 8);
    free(notes);
    int y, m, d;
    if (sscanf(last, "%d-%d-%d", &y, &m, &d) == 3 && y >= 2026 && y < 2100) tm.tm_year = y - 1900, tm.tm_mon = m - 1, tm.tm_mday = d + 1;
    bool asked = false;
    for (;;) {
        if (asked && clock_ok()) return true;  // the time came in over WiFi
        tm.tm_isdst = -1;
        mktime(&tm);
        ui_frame(":~/clock", _("Clock"), NULL, &hints);
        int top = BAR_H + (ON_TANMATSU ? 30 : 100);
        text(60, top, UIB(30), _("What day is it?"), -1, T.h1);
        text_wrap(60, top + 50, GFX_W - 120, UI(18), _("The badge has been without power, and there is no WiFi to ask."), T.fg, 28);
        char      s[5][16];
        const int w[5] = {80, 190, 110, 90, 90};
        snprintf(s[0], 16, "%d", tm.tm_mday);
        snprintf(s[1], 16, "%s", month_name(tm.tm_mon));
        snprintf(s[2], 16, "%d", tm.tm_year + 1900);
        snprintf(s[3], 16, "%02d", tm.tm_hour);
        snprintf(s[4], 16, "%02d", tm.tm_min);
        for (int i = 0, x = 60; i < 5; x += w[i++] + 8) {
            panel(x, top + 130, w[i], 70, i == f);
            text(x + (w[i] - text_w(UIB(26), s[i], -1)) / 2, top + 148, UIB(26), s[i], -1, i == f ? T.active_fg : T.fg);
        }
        net_state_t ns = net_state();
        const char* t  = _("Left, Right: choose.  Up, Down: change.  Enter: done.");
        if (asked) t = ns == NET_CONNECTED ? _("Connected: asking for the time...") : ns == NET_FAILED || ns == NET_NO_RADIO ? _("No WiFi here.") : _("Looking for WiFi...");
        text_wrap(60, top + 224, GFX_W - 120, UI(18), t, T.dim, 28);
        ui_show();
        key_ev_t k;
        if (!ui_key(&k, 500)) continue;
        if (ui_back(&k)) return false;
        int by = k.code == K_UP ? 1 : k.code == K_DOWN ? -1 : 0;
        if (k.code == K_LEFT) f = (f + 4) % 5;
        if (k.code == K_RIGHT || k.code == K_TAB) f = (f + 1) % 5;
        if (k.code == K_CLOUD) asked = true, net_start();
        if (f == 0) tm.tm_mday += by;
        if (f == 1) tm.tm_mon += by, tm.tm_mday = tm.tm_mday > 28 ? 28 : tm.tm_mday;
        if (f == 2) tm.tm_year += by;
        if (f == 3) tm.tm_hour = (tm.tm_hour + by + 24) % 24;
        if (f == 4) tm.tm_min = (tm.tm_min + by + 60) % 60;
        if (k.code == K_ENTER) {
            tm.tm_sec = 0;
            if (plat_set_time(mktime(&tm)) && clock_ok()) return true;
            ui_toast(_("That was before this badge had a logbook"));
        }
    }
}

// ---- the server's address ----

void dav_forget(void);

static void screen_server(void) {
    static const hints_t hints = {{"Back"}};
    int                  sel   = 0;
    settings_t           old   = settings;
    for (;;) {
        item_t items[] = {
            {_("Folder"), settings.dav_url[0] ? settings.dav_url : _("not set")},
            {_("User"), settings.dav_user[0] ? settings.dav_user : _("none")},
            {_("Password"), settings.dav_pass[0] ? _("set") : _("none")},
            {_("Sync by itself"), settings.dav_auto ? _("on opening and closing") : _("off")},
            {_("Compare everything again"), _("keeps all notes")},
        };
        // A long address: its end says more
        static char shown[48];
        size_t      n = strlen(settings.dav_url);
        if (n > 40) snprintf(shown, sizeof(shown), "\xE2\x80\xA6%s", settings.dav_url + n - 38), items[0].detail = shown;
        if (ui_list(":~/server", _("Your own server (WebDAV)"), items, 5, &sel, &hints, NULL) != K_ENTER) break;
        if (sel == 0) {
            char url[200];
            snprintf(url, sizeof(url), "%s", settings.dav_url[0] ? settings.dav_url : "https://");
            if (ui_input("server", _("The folder for the notes, for example https://cloud.example.org/remote.php/dav/files/me/Logbook\n"
                                   "With http:// the password can be read along on the way."), url, sizeof(url), false)) {
                bool good = !strncmp(url, "http://", 7) || !strncmp(url, "https://", 8);
                if (good && !strchr(strstr(url, "://") + 3, '@') && strlen(url) > 9 && !strchr(url, ' ')) strcpy(settings.dav_url, url);
                else if (strlen(url) <= 8) settings.dav_url[0] = 0;
                else ui_toast(_("Not an address"));
            }
        } else if (sel == 1) {
            ui_input("server", _("Your user name there:"), settings.dav_user, sizeof(settings.dav_user), false);
        } else if (sel == 2) {
            ui_input("server", _("An app password is best: you can take it back. It is stored in the badge, not on the card."),
                     settings.dav_pass, sizeof(settings.dav_pass), true);
        } else if (sel == 3) {
            settings.dav_auto = !settings.dav_auto;
        } else if (ui_confirm("server", _("Forget what was the same after the last sync? The next one compares all texts, and brings "
                                        "back on both sides what is missing on one."), _("compare again"))) {
            dav_forget();
        }
    }
    if (memcmp(&old, &settings, sizeof(old))) settings_save();
}

// ---- notes kept twice ----

static void screen_conflicts(void) {
    static const hints_t hints = {{"Back"}};
    for (int sel = 0;;) {
        note_t* notes;
        int     n = store_scan(&notes), k = 0;
        item_t* items = plat_alloc((n + 1) * sizeof(item_t));
        int*    which = plat_alloc((n + 1) * sizeof(int));
        for (int i = 0; items && which && i < n; i++)
            if (strstr(notes[i].path, " (conflict")) which[k] = i, items[k++] = (item_t){strchr(notes[i].path, '/') + 1, NULL};
        char path[PATH_MAX_] = "";
        if (items && which &&
            ui_list(":~/conflicts", _("Changed on both sides"), items, k, &sel, &hints,
                    _("None. When a note changes both here and on the server, both versions are kept, and they are listed "
                    "here.")) == K_ENTER)
            strcpy(path, notes[which[sel]].path);
        free(items), free(which), free(notes);
        if (!path[0]) return;
        screen_edit(path, NULL);
    }
}

static int line_(int x, int y, int w, const char* a, const char* b, rgb_t c) {
    const int row = ON_TANMATSU ? 30 : 42;
    fill(x, y, w, 1, T.rule);
    int l = text(x, y + row / 2 - 12, UI(ON_TANMATSU ? 16 : 18), a, -1, T.fg), r = text_w(UI(ON_TANMATSU ? 16 : 18), b, -1);
    if (r > w - (l - x) - 16) r = w - (l - x) - 16;
    text_fit(x + w - r, y + row / 2 - 12, r, UI(ON_TANMATSU ? 16 : 18), b, c);
    return y + row;
}

void screen_sync(void) {
    bool own = false, was_running = true;
    int  waiting = 0;
    net_start();
    web_start();
    for (;;) {
        if (was_running && !dav.running) waiting = dav_configured() ? dav_waiting() : 0;
        was_running        = dav.running;
        net_state_t ns     = net_state();
        bool        online = ns == NET_CONNECTED || ns == NET_OWN;
        hints_t     hints  = {{_("Back"), own ? _("Stop own WiFi") : _("Own WiFi"), "Server", _("Conflicts"), dav_configured() ? "Sync now" : NULL}};
        ui_frame(":~/sync", "Sync", online ? _("Connected") : ns == NET_CONNECTING || ns == NET_STARTING ? _("Connecting...") : _("No WiFi"), &hints);
#if ON_TANMATSU
        const int x1 = 20, y1 = 60, w1 = 400, h1 = 360, x2 = 436, y2 = 60, w2 = 344, h2 = 360, qr = 170;
#else
        const int x1 = 20, y1 = 66, w1 = 680, h1 = 272, x2 = 20, y2 = 358, w2 = 680, h2 = 296, qr = 190;
#endif
        char s[200], a[80];
        panel(x1, y1, w1, h1, false);
        text(x1 + 20, y1 + 14, UI(18), own ? _("On the badge's own WiFi") : _("In your browser"), -1, T.h2);
        int tx = x1 + 20 + qr + 20, ty = y1 + 50, tw = w1 - qr - 60;
        if (online) {
            snprintf(a, sizeof(a), "http://%s", net_address());
            snprintf(s, sizeof(s), "%s/#%s", a, web_code());
            static int page;  // own WiFi: first the network, then the address
            if (own && plat_ms() / 8000 % 2 == 0) {
                snprintf(s, sizeof(s), "WIFI:T:WPA;S:%s;P:%s;;", net_own_ssid(), net_own_password());
                page = 0;
            } else page = 1;
            draw_qr(s, x1 + 20, y1 + 48, qr);
            if (own) {
                text_fit(x1 + 20, y1 + 54 + qr, qr, UI(14), page ? _("2. opens the page") : _("1. joins the WiFi"), T.dim);
                snprintf(s, sizeof(s), _("WiFi  %s"), net_own_ssid());
                ty = text_wrap(tx, ty, tw, UI(18), s, T.fg, 26);
                snprintf(s, sizeof(s), _("Password  %s"), net_own_password());
                ty = text_wrap(tx, ty, tw, UI(18), s, T.fg, 26) + 4;
            } else ty = text_wrap(tx, ty, tw, UI(18), _("On the same WiFi, open"), T.fg, 28);
            text_fit(tx, ty, tw, UIB(ON_TANMATSU ? 17 : 24), a, T.h1);
            ty += 38;
            int x = text(tx, ty + 4, UI(18), "Code ", -1, T.fg);
            text(x, ty - 2, UIB(26), web_code(), -1, T.h2);
            if (!own) text_wrap(tx, ty + 42, tw, UI(ON_TANMATSU ? 14 : 16), _("Read, edit, upload, download. Only while this screen is open."), T.dim, 23);
        } else {
            const char* why = ns == NET_NO_RADIO ? _("The radio does not answer.")
                              : ns == NET_FAILED ? _("None of the networks saved in the launcher is here.\n\nTriangle: the badge makes its own WiFi, for a phone or laptop.")
                                                 : _("Connecting to a network saved in the launcher...\n\nNo WiFi around? Triangle: the badge makes its own.");
            text_wrap(x1 + 20, y1 + 60, w1 - 40, UI(18), why, T.fg, 28);
        }
        panel(x2, y2, w2, h2, false);
        text(x2 + 20, y2 + 14, UI(18), _("Your own server"), -1, T.h2);
        text_right(x2 + w2 - 20, y2 + 18, UI(14), "WebDAV", T.dim);
        int ly = y2 + 46;
        if (!dav_configured()) {
            text_wrap(x2 + 20, ly + 10, w2 - 40, UI(ON_TANMATSU ? 16 : 18),
                      _("Keep the notes the same on the badge and in a folder of Nextcloud, a NAS or another WebDAV server.\n\nSquare: set it up."),
                      T.fg, ON_TANMATSU ? 25 : 28);
        } else {
            const char* host = strstr(settings.dav_url, "://") ? strstr(settings.dav_url, "://") + 3 : settings.dav_url;
            ly = line_(x2 + 20, ly, w2 - 40, _("Folder"), host, T.fg);
            if (dav.last > 1767225600) {
                struct tm tm;
                localtime_r(&dav.last, &tm);
                date_text(s, sizeof(s), "%-d %b %H:%M", &tm);
            } else strcpy(s, _("never"));
            ly = line_(x2 + 20, ly, w2 - 40, _("Last sync"), dav.running ? _("now...") : s, T.fg);
            snprintf(s, sizeof(s), waiting == 1 ? _("1 note") : _("%d notes"), waiting);
            ly = line_(x2 + 20, ly, w2 - 40, _("Waiting to send"), s, T.fg);
            if (dav.conflicts) {
                snprintf(s, sizeof(s), _("%d, both kept"), dav.conflicts);
                ly = line_(x2 + 20, ly, w2 - 40, _("Changed on both sides"), s, T.h2);
            }
            ly = line_(x2 + 20, ly, w2 - 40, _("By itself"), settings.dav_auto ? _("opening, closing") : _("off"), T.fg);
            if (dav.failed) text_wrap(x2 + 20, ly + 6, w2 - 40, UI(16), dav.message, T.link, 22);
        }
        ui_show();
        key_ev_t k;
        if (!ui_key(&k, 500)) continue;
        if (ui_back(&k)) break;
        if (k.code == K_TRIANGLE) {
            if (own) net_own_stop(), own = false, net_start();
            else if (net_own_start()) own = true;
            else ui_toast(_("Could not make a network"));
        }
        if (k.code == K_SQUARE) screen_server(), was_running = true;
        if (k.code == K_CIRCLE) screen_conflicts(), was_running = true;
        if (k.code == K_CLOUD && dav_configured() && !own) dav_sync_start();
    }
    web_stop();
    if (own) net_own_stop();
}
