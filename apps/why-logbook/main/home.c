// The first screen: today, the journal as a calendar, the latest notes. And the lists: files, find.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "doc.h"

void screen_edit_at(const char* path, const char* start_text, const char* query);
int  find_text(const char* hay, int len, int from, const char* needle);

static note_t* notes;
static int     count;

static void rescan(void) {
    free(notes);
    count = store_scan(&notes);
}

static time_t noon(int y, int m, int d) {  // m from 0; out of range values roll over
    struct tm tm = {.tm_year = y - 1900, .tm_mon = m, .tm_mday = d, .tm_hour = 12, .tm_isdst = -1};
    return mktime(&tm);
}
static struct tm local(time_t t) {
    struct tm tm;
    localtime_r(&t, &tm);
    return tm;
}

static void ago(time_t t, char* out, size_t size) {
    struct tm a = local(t), b = local(time(NULL));
    out[0] = 0;
    if (t < 1700000000) return;  // written while the clock was not set
    time_t today = noon(b.tm_year + 1900, b.tm_mon, b.tm_mday), day = noon(a.tm_year + 1900, a.tm_mon, a.tm_mday);
    if (day == today) strftime(out, size, "%H:%M", &a);
    else if (today - day > 0 && today - day < 90000) snprintf(out, size, _("yesterday"));
    else date_text(out, size, a.tm_year == b.tm_year ? "%-d %b" : "%-d %b %Y", &a);
}

static void open_day(time_t day) {
    char      path[PATH_MAX_], start[80];
    struct tm tm = local(day);
    store_day(day, path, sizeof(path));
    date_text(start, sizeof(start), "# %A %-d %B %Y\n\n", &tm);
    screen_edit(path, start);
}

static void new_note(void) {
    char title[100] = "", path[PATH_MAX_], start[140];
    if (!ui_input("new", _("What is it about? Leave it empty for a quick note."), title, sizeof(title), false)) return;
    if (!store_name(title, path, sizeof(path))) return;
    snprintf(start, sizeof(start), title[0] ? "# %s\n\n" : "%s", title);
    screen_edit(path, start);
}

// ---- files ----

static void screen_files(void) {
    static const hints_t hints = {{"Back", "New note", "Rename", NULL, NULL, "Delete"}};
    int                  sel   = 0;
    for (;;) {
        rescan();
        item_t* items = plat_alloc((count + 1) * sizeof(item_t));
        char(*when)[24] = plat_alloc((count + 1) * 24);
        if (!items || !when) {
            free(items), free(when);
            return;
        }
        for (int i = 0; i < count; i++) {
            if (notes[i].journal) snprintf(when[i], 24, "%.10s", notes[i].path + 8);
            else ago(notes[i].mtime, when[i], 24);
            items[i] = (item_t){notes[i].title, when[i]};
        }
        int k = ui_list(":~/files", _("All notes"), items, count, &sel, &hints, _("No notes yet. Triangle makes the first one."));
        free(items);
        free(when);
        if (k == K_CROSS) return;
        if (k == K_TRIANGLE) {
            new_note();
            sel = 0;
        } else if (count && k == K_ENTER) {
            screen_edit(notes[sel].path, NULL);
        } else if (count && k == K_DIAMOND) {
            char q[200];
            snprintf(q, sizeof(q), _("Delete \"%s\"?\n\nIt goes to the folder trash/ on the card."), notes[sel].title);
            if (ui_confirm("delete", q, _("delete")) && !store_trash(notes[sel].path)) ui_toast(_("Could not delete it"));
        } else if (count && k == K_SQUARE) {
            char name[100], path[PATH_MAX_];
            if (notes[sel].journal) {
                ui_toast(_("A day keeps its date"));
                continue;
            }
            snprintf(name, sizeof(name), "%.*s", (int)strlen(notes[sel].path) - 9, notes[sel].path + 6);
            char old[100];
            strcpy(old, name);
            if (ui_input("rename", _("The name of the file:"), name, sizeof(name), false) && strcmp(old, name) && name[0] &&
                store_name(name, path, sizeof(path)) && !store_rename(notes[sel].path, path))
                ui_toast(_("Could not rename it"));
        }
    }
}

// ---- find ----

typedef struct {
    int  note;
    char line[90];
} hit_t;
#define HITS 60

static int search(const char* q, hit_t* hits) {
    int n = 0;
    for (int i = 0; i < count && n < HITS; i++) {
        char* s;
        int   len;
        if (!store_read(notes[i].path, &s, &len)) continue;
        int at = find_text(s, len, 0, q);
        if (at >= 0 || find_text(notes[i].path, strlen(notes[i].path), 0, q) >= 0) {
            hits[n].note = i;
            int a        = at < 0 ? 0 : at;
            while (a > 0 && s[a - 1] != '\n' && at - a < 24) a--;
            while (a > 0 && ((uint8_t)s[a] & 0xC0) == 0x80) a--;
            int k = strcspn(s + a, "\n");
            if (k > 89) k = 89;
            while (k && ((uint8_t)s[a + k] & 0xC0) == 0x80) k--;
            snprintf(hits[n].line, sizeof(hits[n].line), "%.*s", k, s + a);
            n++;
        }
        free(s);
    }
    return n;
}

static void screen_find(void) {
    static char          q[64];
    static const hints_t hints = {{"Back"}};
    hit_t*               hits  = plat_alloc(HITS * sizeof(hit_t));
    int                  n = 0, sel = 0;
    bool                 stale = true;
    int64_t              typed = 0;
    if (!hits) return;
    rescan();
    for (;;) {
        if (stale && plat_ms() - typed > 250) {  // reading every note takes a moment: not at each key
            n     = q[0] ? search(q, hits) : 0;
            sel   = 0;
            stale = false;
        }
        char status[40] = "";
        if (q[0] && !stale) snprintf(status, sizeof(status), n == HITS ? _("%d or more") : _("%d found"), n);
        ui_frame(":~/find", _("Find"), status, &hints);
        panel(20, BAR_H + 16, GFX_W - 40, 46, true);
        int x = text(36, BAR_H + 27, UI(18), q, -1, T.active_fg);
        fill(x + 1, BAR_H + 26, 2, 26, T.h2);
        const int row = 58, top = BAR_H + 76, rows = (GFX_H - BAR_H - top - 4) / row;
        int       scroll = sel >= rows ? sel - rows + 1 : 0;
        for (int i = scroll; i < n && i < scroll + rows; i++) {
            int  y  = top + (i - scroll) * row;
            bool on = i == sel;
            if (on) {
                fill(12, y, GFX_W - 24, row - 4, T.active_bg);
                brackets(12, y, GFX_W - 24, row - 4, T.primary);
            }
            text_fit(28, y + 5, GFX_W - 56, UI(18), notes[hits[i].note].title, on ? T.active_fg : T.fg);
            text_fit(28, y + 30, GFX_W - 56, UI(14), hits[i].line, T.dim);
        }
        ui_show();
        key_ev_t k;
        if (!ui_key(&k, stale ? 100 : 1000)) continue;
        if (ui_back(&k)) break;
        if (k.code == K_UP && sel) sel--;
        else if (k.code == K_DOWN && sel < n - 1) sel++;
        else if (k.code == K_ENTER && !stale && n) {
            screen_edit_at(notes[hits[sel].note].path, NULL, q);
            rescan();
            stale = true;
        } else if (ui_edit_key(&k, q, sizeof(q))) {
            stale = true;
            typed = plat_ms();
        }
    }
    free(hits);
}

// ---- home ----

static struct {
    int    focus;   // 0 today, 1 calendar, 2 notes
    time_t day;     // selected in the calendar
    int    note;
} h;

// Which days of a month have an entry; bit 1 = day 1
static uint32_t written(int y, int m) {
    uint32_t bits = 0;
    for (int i = 0; i < count; i++) {
        int yy, mm, dd;
        if (notes[i].journal && sscanf(notes[i].path + 8, "%4d-%2d-%2d.", &yy, &mm, &dd) == 3 && yy == y &&
            mm == m + 1 && dd >= 1 && dd <= 31)
            bits |= 1u << dd;
    }
    return bits;
}

static void calendar(int x, int y, int w, int ht) {
    struct tm sel = local(h.day), now = local(time(NULL));
    bool      big = ht > 380;
    int       cw = (w - 32) / 7, rh = (ht - 72) / 6, fs = big ? 18 : 15;
    char      s[32];
    panel(x, y, w, ht, h.focus == 1);
    text(x + 16, y + 14, UI(18), _("Journal"), -1, T.h2);
    date_text(s, sizeof(s), "%B %Y", &sel);
    text_right(x + w - 16, y + 18, UI(14), s, T.dim);
    for (int i = 0; i < 7; i++) text(x + 16 + i * cw + (cw - text_w(UI(14), day_short(i), -1)) / 2, y + 46, UI(14), day_short(i), -1, T.dim);
    struct tm first = local(noon(sel.tm_year + 1900, sel.tm_mon, 1));
    int       col   = (first.tm_wday + 6) % 7, last = local(noon(sel.tm_year + 1900, sel.tm_mon + 1, 0)).tm_mday;
    uint32_t  has   = written(sel.tm_year + 1900, sel.tm_mon);
    for (int d = 1, row = 0; d <= last; d++) {
        int  cx = x + 16 + col * cw, cy = y + 68 + row * rh;
        bool today = clock_ok() && d == now.tm_mday && sel.tm_mon == now.tm_mon && sel.tm_year == now.tm_year;
        bool on    = h.focus == 1 && d == sel.tm_mday;
        bool entry = has & 1u << d;
        if (on) fill(cx + 1, cy, cw - 2, rh - 2, T.primary);
        else if (today) rect(cx + 1, cy, cw - 2, rh - 2, T.primary);
        rgb_t c = on ? T.bg : entry || today ? T.fg : T.dim;
        if (on && contrast(c, T.primary) < 4.5f) c = contrast(0, T.primary) > 4.5f ? 0x000000 : 0xFFFFFF;
        snprintf(s, sizeof(s), "%d", d);
        text(cx + (cw - text_w(UI(fs), s, -1)) / 2, cy + (rh - font_height(UI(fs))) / 2 - 4, UI(fs), s, -1, c);
        if (entry) fill(cx + cw / 2 - 2, cy + rh - 10, 5, 4, on ? c : T.secondary);
        if (++col == 7) col = 0, row++;
    }
}

static char head[300], head_path[PATH_MAX_];
static int  head_words;
static void today_card(int x, int y, int w, int ht) {
    char      s[120], path[PATH_MAX_] = "";
    time_t    now = time(NULL);
    struct tm tm  = local(now);
    bool      on  = h.focus == 0;
    panel(x, y, w, ht, on);
    int pad = ht > 130 ? 24 : 14;
    if (!clock_ok()) {
        text(x + 20, y + pad, UIB(30), _("What day is it?"), -1, T.h1);
        text(x + 20, y + pad + 46, UI(18), _("The badge has been without power."), -1, T.fg);
        text_right(x + w - 20, y + ht - 42, UI(18), _("Enter: set the date"), on ? T.active_fg : T.fg);
        return;
    }
    store_day(now, path, sizeof(path));
    if (strcmp(path, head_path)) {
        char* t;
        int   len;
        strcpy(head_path, path);
        head[0]    = 0;
        head_words = 0;
        if (store_read(path, &t, &len)) {
            head_words = words_in(t, len);
            // The first line that is not a heading
            for (char* l = t; *l;) {
                int n = strcspn(l, "\n");
                if (n && *l != '#') {
                    if (n > 200) n = 200;
                    while (n && ((uint8_t)l[n] & 0xC0) == 0x80) n--;
                    int o = 0;
                    for (int i = 0; i < n; i++)
                        if (!strchr("*`~", l[i])) head[o++] = l[i];
                    head[o] = 0;
                    break;
                }
                l += n + (l[n] == '\n');
            }
            free(t);
        }
    }
    date_text(s, sizeof(s), "%A %-d %B", &tm);
    text_fit(x + 20, y + pad, w - 40, UIB(ON_TANMATSU ? 26 : 32), s, T.h1);
    text_fit(x + 20, y + pad + 46, w - 40, UI(18), head_words ? head : _("Nothing written yet"), on ? T.active_fg : T.fg);
    if (head_words) {
        snprintf(s, sizeof(s), _("%d words"), head_words);
        text(x + 20, y + pad + 74, UI(14), s, -1, T.dim);
    }
    text_right(x + w - 20, y + ht - 38, UI(18), head_words ? _("Enter: keep writing") : _("Enter: start writing"), on ? T.active_fg : T.dim);
}

static int recent(int nth) {  // index of the nth note that is not a day of the journal
    for (int i = 0; i < count; i++)
        if (!notes[i].journal && nth-- == 0) return i;
    return -1;
}

static void latest(int x, int y, int w, int ht, int* shown) {
    const int row = ON_TANMATSU ? 41 : 52, rows = (ht - 50) / row;
    panel(x, y, w, ht, h.focus == 2);
    text(x + 16, y + 14, UI(18), _("Notes"), -1, T.h2);
    text_right(x + w - 16, y + 18, UI(14), _("latest first"), T.dim);
    *shown = 0;
    for (int i = 0; i < rows; i++) {
        int n = recent(i);
        if (n < 0) break;
        (*shown)++;
        int  ry = y + 46 + i * row;
        bool on = h.focus == 2 && i == h.note;
        char when[24];
        fill(x + 16, ry, w - 32, 1, T.rule);
        if (on) fill(x + 8, ry + 2, 4, row - 4, T.primary);
        ago(notes[n].mtime, when, sizeof(when));
        int r = text_right(x + w - 16, ry + row / 2 - 9, UI(14), when, T.dim);
        text_fit(x + 18, ry + row / 2 - 12, r - x - 30, UI(18), notes[n].title, on ? T.active_fg : T.fg);
    }
    if (!*shown) text_wrap(x + 16, y + 60, w - 32, UI(16), _("Triangle makes the first one."), T.dim, 24);
}

void screen_home(void) {
    static const hints_t hints = {{"Exit", "New note", "Find", "Files", "Sync", "Settings"}};
    bool                 had_clock = clock_ok();
    int                  shown     = 0;
    h.day                          = time(NULL);
    rescan();
    int changes = dav.received + dav.removed;
    for (;;) {
        if (dav.received + dav.removed != changes) {
            changes      = dav.received + dav.removed;
            head_path[0] = 0;
            rescan();
        }
        if (clock_ok() != had_clock) {
            had_clock = clock_ok();
            h.day     = time(NULL);
        }
        char status[130];
        if (dav.running) snprintf(status, sizeof(status), _("Syncing..."));
        else if (dav.failed) snprintf(status, sizeof(status), _("Sync failed"));
        else snprintf(status, sizeof(status), count == 1 ? _("1 note") : _("%d notes"), count);
        ui_frame(plat_on_sd() ? ":~/logbook" : ":~/logbook (no card)", "Logbook", status, &hints);
#if ON_TANMATSU
        today_card(20, 62, 400, 130);
        latest(20, 206, 400, 214, &shown);
        calendar(436, 62, 344, 358);
#else
        today_card(20, 66, 680, 140);
        calendar(20, 226, 340, 428);
        latest(380, 226, 320, 428, &shown);
#endif
        ui_show();
        key_ev_t k;
        if (!ui_key(&k, 1000)) continue;
        struct tm d = local(h.day);
        int       step = 0;
        switch (k.code) {
            case K_ESC: case K_CROSS: return;
            case K_TRIANGLE: new_note(); break;
            case K_SQUARE: screen_find(); break;
            case K_CIRCLE: screen_files(); break;
            case K_CLOUD: screen_sync(); break;
            case K_DIAMOND: screen_look(); break;
            case K_ENTER:
                if (h.focus == 0) {
                    if (!clock_ok() && !screen_clock()) break;
                    open_day(time(NULL));
                } else if (h.focus == 1) {
                    open_day(h.day);
                } else if (recent(h.note) >= 0) {
                    screen_edit(notes[recent(h.note)].path, NULL);
                }
                break;
            case K_TAB: h.focus = (h.focus + (k.mods & MOD_SHIFT ? 2 : 1)) % 3; continue;
            case K_UP:
                if (h.focus == 2) {
                    if (h.note) h.note--;
                    else h.focus = 0;
                } else if (h.focus == 1) {
                    if (d.tm_mday > 7) step = -7;
                    else if (!ON_TANMATSU) h.focus = 0;
                }
                break;
            case K_DOWN:
                if (h.focus == 0) h.focus = ON_TANMATSU ? 2 : 1;
                else if (h.focus == 1) step = 7;
                else if (h.note < shown - 1) h.note++;
                break;
            case K_LEFT:
                if (h.focus == 2 && !ON_TANMATSU) h.focus = 1;
                else if (h.focus == 1) {
                    if (ON_TANMATSU && d.tm_wday == 1) h.focus = 0;
                    else step = -1;
                }
                break;
            case K_RIGHT:
                if (h.focus == 1) {
                    if (!ON_TANMATSU && d.tm_wday == 0) h.focus = 2;
                    else step = 1;
                } else if (ON_TANMATSU) h.focus = 1;
                break;
            case K_PGUP: case K_PGDN: {
                int m = d.tm_mon + (k.code == K_PGUP ? -1 : 1);
                int last = local(noon(d.tm_year + 1900, m + 1, 0)).tm_mday;
                h.day    = noon(d.tm_year + 1900, m, d.tm_mday < last ? d.tm_mday : last);
                h.focus  = 1;
                continue;
            }
            case K_CHAR:
                if (k.cp == '/' ) screen_find();
                break;
            default: break;
        }
        if (step) {
            h.day = noon(d.tm_year + 1900, d.tm_mon, d.tm_mday + step);
        } else if (k.code == K_ENTER || k.code >= K_CROSS || k.code == K_CHAR) {
            head_path[0] = 0;
            rescan();
        }
    }
}
