// Fahrplan: the schedule of the Chaos Communication Congress on the badge. Star talks, filter by day, room,
// language, time of day and track, and walk through your own talks one by one.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "bsp/device.h"
#include "bsp/storage.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "gfx.h"
#include "net.h"
#include "nvs_flash.h"
#include "sched.h"
#include "selfreg.h"
#include "store.h"
#include "theme.h"
#include "ui.h"

static const char* TAG = "fahrplan";

#define SLUG "com.github.sebastius.fahrplan"

// ---- time ----

static bool clock_valid(void) { return time(NULL) > 1767225600; }  // after 2026-01-01

static void fmt_hm(time_t t, char* out, size_t n) {
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, n, "%H:%M", &tm);
}

static const day_t* find_day(int index) {
    for (int i = 0; i < days_count; i++)
        if (days[i].index == index) return &days[i];
    return NULL;
}

// "Sun 27" for a day of the Fahrplan
static void fmt_day(int index, char* out, size_t n) {
    const day_t* d = find_day(index);
    if (!d) {
        snprintf(out, n, "Day %d", index);
        return;
    }
    struct tm tm;
    time_t    t = d->date + 12 * 3600;
    gmtime_r(&t, &tm);
    strftime(out, n, "%a %d", &tm);
}

static int local_hour(time_t t) {
    struct tm tm;
    localtime_r(&t, &tm);
    return tm.tm_hour;
}

// ---- the list shown ----

enum { VIEW_ALL, VIEW_MINE };
static int  view = VIEW_ALL;
static int* shown;        // >= 0: index in events; < 0: -(index in stars) - 1, a starred talk that left the Fahrplan
static bool* overlaps;    // VIEW_MINE: overlaps another starred talk
static int  shown_count;
static int  shown_cap;

static const char* lang_names[][2] = {{"", "All languages"}, {"en", "English"}, {"de", "German"}};
static const char* time_names[]    = {"Any time",          "Not over yet",       "Morning (before 12:00)",
                                      "Afternoon (12-18)", "Evening (18-24)",    "Night (after midnight)"};
static const char* time_short[]    = {"", "upcoming", "morning", "afternoon", "evening", "night"};

static bool matches(const event_t* e) {
    if (settings.day && e->day != settings.day) return false;
    if (settings.room[0] && strcmp(e->room, settings.room)) return false;
    if (settings.language[0] && !strstr(e->language, settings.language)) return false;
    if (settings.track[0] && strcmp(e->track, settings.track)) return false;
    int h = local_hour(e->start);
    switch (settings.time) {
        case TIME_UPCOMING: return !clock_valid() || e->end > time(NULL);
        case TIME_MORNING: return h >= 6 && h < 12;
        case TIME_AFTERNOON: return h >= 12 && h < 18;
        case TIME_EVENING: return h >= 18;
        case TIME_NIGHT: return h < 6;
        default: return true;
    }
}

static bool filtered(void) {
    return settings.day || settings.room[0] || settings.language[0] || settings.track[0] || settings.time;
}

static void build_list(void) {
    int need = events_count + stars_count + 1;
    if (need > shown_cap) {
        free(shown);
        free(overlaps);
        shown     = heap_caps_malloc(need * sizeof(int), MALLOC_CAP_SPIRAM);
        overlaps  = heap_caps_calloc(need, sizeof(bool), MALLOC_CAP_SPIRAM);
        shown_cap = shown && overlaps ? need : 0;
        if (!shown_cap) {
            shown_count = 0;
            return;
        }
    }
    shown_count = 0;
    memset(overlaps, 0, shown_cap * sizeof(bool));
    if (view == VIEW_ALL) {
        for (int i = 0; i < events_count; i++)
            if (matches(&events[i])) shown[shown_count++] = i;
        return;
    }
    for (int i = 0; i < events_count; i++)
        if (star_find(events[i].guid) >= 0) shown[shown_count++] = i;
    // starred talks overlapping in time
    for (int a = 0; a < shown_count; a++)
        for (int b = a + 1; b < shown_count && events[shown[b]].start < events[shown[a]].end; b++)
            overlaps[a] = overlaps[b] = true;
    for (int s = 0; s < stars_count; s++)
        if (sched_find(stars[s].guid) < 0) shown[shown_count++] = -s - 1;
}

// selected entry as a guid, to find it back after the list changed
static const char* guid_of(int entry) {
    if (entry >= 0) return events[entry].guid;
    return stars[-entry - 1].guid;
}

static int find_shown(const char* guid) {
    for (int i = 0; i < shown_count; i++)
        if (!strcmp(guid_of(shown[i]), guid)) return i;
    return -1;
}

// first talk that is not over yet
static int find_now(void) {
    if (!clock_valid()) return -1;
    time_t now = time(NULL);
    for (int i = 0; i < shown_count; i++)
        if (shown[i] >= 0 && events[shown[i]].end > now) return i;
    return -1;
}

// ---- stars ----

static void toggle_star(int entry) {
    if (entry < 0) {
        star_remove(stars[-entry - 1].guid);
    } else {
        const event_t* e = &events[entry];
        if (star_find(e->guid) >= 0) star_remove(e->guid);
        else star_add(e->guid, e->start, e->room, e->title);
    }
    stars_save();
}

static bool is_starred(int entry) { return entry < 0 || star_find(events[entry].guid) >= 0; }

// Compare the starred talks with the Fahrplan just read; returns what changed (for a message), "" if nothing.
static void sync_stars(bool report_removed, char* msg, size_t size) {
    msg[0]       = 0;
    bool changed = false;
    for (int s = 0; s < stars_count; s++) {
        star_t* st = &stars[s];
        int     i  = sched_find(st->guid);
        char    line[256];
        if (i < 0) {
            if (report_removed) {
                snprintf(line, sizeof(line), "\xE2\x80\xA2 %s: no longer in the Fahrplan\n", st->title);
                strlcat(msg, line, size);
            }
            continue;
        }
        const event_t* e = &events[i];
        if (st->start && (st->start != e->start || strcmp(st->room, e->room))) {
            char day[16], hm[8];
            fmt_day(e->day, day, sizeof(day));
            fmt_hm(e->start, hm, sizeof(hm));
            snprintf(line, sizeof(line), "\xE2\x80\xA2 %s: now %s %s in %s\n", e->title, day, hm, e->room);
            strlcat(msg, line, size);
        }
        if (st->start != e->start || strcmp(st->room, e->room) || strcmp(st->title, e->title)) {
            star_add(e->guid, e->start, e->room, e->title);  // remember how it is now
            changed = true;
        }
    }
    if (changed) stars_save();
}

// ---- drawing ----

// A five-pointed star; filled, or as an outline
static void draw_star(int cx, int cy, int r, bool filled, uint16_t color) {
    float px[10], py[10];
    for (int i = 0; i < 10; i++) {
        float a  = -M_PI / 2 + i * M_PI / 5;
        float rr = i & 1 ? r * 0.42f : r;
        px[i]    = cx + rr * cosf(a);
        py[i]    = cy + rr * sinf(a);
    }
    if (!filled) {
        for (int i = 0; i < 10; i++) gfx_line(px[i], py[i], px[(i + 1) % 10], py[(i + 1) % 10], 2, color);
        return;
    }
    for (int y = cy - r; y <= cy + r; y++) {
        float xs[10];
        int   n  = 0;
        float fy = y + 0.5f;
        for (int i = 0; i < 10; i++) {
            float x0 = px[i], y0 = py[i], x1 = px[(i + 1) % 10], y1 = py[(i + 1) % 10];
            if ((y0 <= fy && y1 > fy) || (y1 <= fy && y0 > fy)) xs[n++] = x0 + (fy - y0) * (x1 - x0) / (y1 - y0);
        }
        for (int a = 0; a < n; a++)  // sort
            for (int b = a + 1; b < n; b++)
                if (xs[b] < xs[a]) {
                    float t = xs[a];
                    xs[a]   = xs[b];
                    xs[b]   = t;
                }
        for (int a = 0; a + 1 < n; a += 2) gfx_fill((int)(xs[a] + 0.5f), y, (int)(xs[a + 1] + 0.5f) - (int)(xs[a] + 0.5f), 1, color);
    }
}

static uint16_t mix(uint32_t a, uint32_t b, int part) {  // part/255 of b
    int r  = (((a >> 16) & 255) * (255 - part) + ((b >> 16) & 255) * part) / 255;
    int g  = (((a >> 8) & 255) * (255 - part) + ((b >> 8) & 255) * part) / 255;
    int bl = ((a & 255) * (255 - part) + (b & 255) * part) / 255;
    return RGB((uint32_t)(r << 16 | g << 8 | bl));
}

static char status_buf[64];
static const char* status_text(void) {
    switch (sched_update_state()) {
        case UPD_WAIT_WIFI: return net_status();
        case UPD_BUSY: return "checking for a new Fahrplan...";
        case UPD_FAILED: snprintf(status_buf, sizeof(status_buf), "update failed: %s", sched_update_error()); return status_buf;
        case UPD_NO_WIFI: return "no WiFi: Fahrplan not checked";
        default: break;
    }
    if (clock_valid()) {
        fmt_hm(time(NULL), status_buf, sizeof(status_buf));
        return status_buf;
    }
    return net_status();
}

#define ROW_H   60
#define LIST_TOP  (UI_HEADER_H + 28)
#define LIST_HEIGHT  (GFX_H - UI_FOOTER_H - LIST_TOP - 4)
#define ROWS    (LIST_HEIGHT / ROW_H)

static void draw_row(int y, int entry, bool selected, bool overlap) {
    const theme_t* t     = ui_theme();
    const font_t*  small = ui_small();
    const font_t*  big   = ui_font();
    time_t         now   = time(NULL);
    if (selected) gfx_fill(6, y, GFX_W - 12, ROW_H - 4, RGB(t->selection));
    char info[160], day[16], from[8], to[8];
    if (entry < 0) {  // left the Fahrplan
        const star_t* s = &stars[-entry - 1];
        gfx_fill(6, y, 5, ROW_H - 4, RGB(t->warn));
        gfx_text(20, y + 5, small, "no longer in the Fahrplan", RGB(t->warn), -1, 0);
        gfx_text(20, y + 26, big, s->title, RGB(t->dim), -1, GFX_W - 80);
        draw_star(GFX_W - 32, y + 28, 13, true, RGB(t->warn));
        return;
    }
    const event_t* e    = &events[entry];
    bool           past = clock_valid() && e->end <= now;
    bool           live = clock_valid() && e->start <= now && now < e->end;
    gfx_fill(6, y, 5, ROW_H - 4, past ? mix(t->bg, e->color, 90) : RGB(e->color));
    fmt_day(e->day, day, sizeof(day));
    fmt_hm(e->start, from, sizeof(from));
    fmt_hm(e->end, to, sizeof(to));
    int x = 20;
    if (!settings.day || view == VIEW_MINE) x = gfx_text(x, y + 5, small, day, RGB(t->dim), -1, 0) + 8;
    snprintf(info, sizeof(info), "%s-%s", from, to);
    x = gfx_text(x, y + 5, small, info, past ? RGB(t->dim) : RGB(t->accent), -1, 0) + 12;
    x = gfx_text(x, y + 5, small, e->room, RGB(past ? t->dim : t->fg), -1, 0) + 12;
    if (e->language[0]) {
        strlcpy(info, e->language, sizeof(info));
        for (char* p = info; *p; p++)
            if (*p >= 'a' && *p <= 'z') *p -= 32;
        x = gfx_text(x, y + 5, small, info, RGB(t->dim), -1, 0) + 12;
    }
    if (live) {
        gfx_fill(x - 2, y + 3, gfx_text_width(small, "LIVE") + 8, 20, RGB(t->warn));
        x = gfx_text(x + 2, y + 5, small, "LIVE", RGB(t->bg), -1, 0) + 14;
    }
    if (overlap) gfx_text(x, y + 5, small, "overlap", RGB(t->warn), -1, 0);
    bool star = is_starred(entry);
    gfx_text(20, y + 26, big, e->title, RGB(past ? t->dim : t->fg), -1, GFX_W - 80);
    if (star) draw_star(GFX_W - 32, y + 28, 13, true, RGB(0xFFD23F));
    else if (selected) draw_star(GFX_W - 32, y + 28, 13, false, RGB(t->dim));
}

static void filter_summary(char* out, size_t n) {
    char part[96];
    out[0] = 0;
    if (view == VIEW_MINE) {
        int ov = 0;
        for (int i = 0; i < shown_count; i++) ov += overlaps[i];
        snprintf(out, n, "My talks: %d", shown_count);
        if (ov) {
            snprintf(part, sizeof(part), ", %d overlapping", ov);
            strlcat(out, part, n);
        }
        return;
    }
    if (!filtered()) {
        snprintf(out, n, "All talks: %d", shown_count);
        return;
    }
    snprintf(out, n, "%d of %d:", shown_count, events_count);
    if (settings.day) {
        fmt_day(settings.day, part, sizeof(part));
        strlcat(out, " ", n);
        strlcat(out, part, n);
    }
    if (settings.room[0]) {
        strlcat(out, " ", n);
        strlcat(out, settings.room, n);
    }
    if (settings.language[0]) {
        strlcat(out, " ", n);
        strlcat(out, settings.language, n);
    }
    if (settings.time) {
        strlcat(out, " ", n);
        strlcat(out, time_short[settings.time], n);
    }
    if (settings.track[0]) {
        strlcat(out, " ", n);
        strlcat(out, settings.track, n);
    }
}

// ---- detail ----

typedef struct {
    const char*   s;
    int           len;
    const font_t* f;
    uint32_t      color;
    int           gap;  // extra space above
} line_t;

static line_t* lines;
static int     lines_count, lines_cap;

static void add_line(const char* s, int len, const font_t* f, uint32_t color, int gap) {
    if (lines_count == lines_cap) {
        int     cap = lines_cap ? lines_cap * 2 : 128;
        line_t* n   = heap_caps_realloc(lines, cap * sizeof(line_t), MALLOC_CAP_SPIRAM);
        if (!n) return;
        lines     = n;
        lines_cap = cap;
    }
    lines[lines_count++] = (line_t){s, len, f, color, gap};
}

// Wrap text at spaces into lines of at most `cols` characters
static void wrap(const char* text, const font_t* f, uint32_t color, int width, int gap) {
    int         cols = width / f->w;
    const char* p    = text;
    bool        first = true;
    while (*p) {
        const char *q = p, *brk = NULL;
        int         n = 0;
        while (*q && *q != '\n' && n < cols) {
            if (*q == ' ') brk = q;
            utf8_next(&q);
            n++;
        }
        const char* end = q;
        if (*q && *q != '\n' && brk && brk > p) end = brk;
        add_line(p, end - p, f, color, first ? gap : 0);
        first = false;
        p     = end;
        if (*p == ' ') p++;
        else if (*p == '\n') {
            p++;
            if (*p == '\n') {  // paragraph
                add_line("", 0, f, color, 0);
                while (*p == '\n') p++;
            }
        }
    }
}

static char detail_info[3][200];

static void layout_detail(int entry) {
    const theme_t* t = ui_theme();
    int            w = GFX_W - 60;
    lines_count      = 0;
    if (entry < 0) {
        const star_t* s = &stars[-entry - 1];
        wrap(s->title, ui_font(), t->fg, w - 40, 0);
        char day[16] = "", hm[8] = "";
        fmt_hm(s->start, hm, sizeof(hm));
        struct tm tm;
        localtime_r(&s->start, &tm);
        strftime(day, sizeof(day), "%a %d", &tm);
        snprintf(detail_info[0], sizeof(detail_info[0]), "was: %s %s in %s", day, hm, s->room);
        wrap(detail_info[0], ui_small(), t->dim, w, 10);
        wrap("This talk is no longer in the Fahrplan. Remove the star to forget it.", ui_font(), t->warn, w, 16);
        return;
    }
    const event_t* e = &events[entry];
    wrap(e->title, ui_font(), t->fg, w - 40, 0);
    if (e->subtitle[0]) wrap(e->subtitle, ui_small(), t->dim, w, 4);
    char day[16], from[8], to[8];
    fmt_day(e->day, day, sizeof(day));
    fmt_hm(e->start, from, sizeof(from));
    fmt_hm(e->end, to, sizeof(to));
    const room_t* r = sched_room(e->room);
    snprintf(detail_info[0], sizeof(detail_info[0]), "%s  %s-%s  (%d min)  %s%s%s%s", day, from, to,
             (int)((e->end - e->start) / 60), e->room, r && r->hall[0] ? " (" : "", r ? r->hall : "",
             r && r->hall[0] ? ")" : "");
    wrap(detail_info[0], ui_small(), t->accent, w, 12);
    snprintf(detail_info[1], sizeof(detail_info[1]), "%s%s%s%s%s", e->language[0] ? "Language: " : "", e->language,
             e->track[0] ? "   Track: " : "", e->track, "");
    if (e->type[0] && strcmp(e->type, "Talk")) {
        strlcat(detail_info[1], "   ", sizeof(detail_info[1]));
        strlcat(detail_info[1], e->type, sizeof(detail_info[1]));
    }
    wrap(detail_info[1], ui_small(), t->dim, w, 2);
    if (e->persons[0]) {
        snprintf(detail_info[2], sizeof(detail_info[2]), "By %s", e->persons);
        wrap(detail_info[2], ui_small(), t->fg, w, 2);
    }
    if (e->abstract[0]) wrap(e->abstract, ui_font(), t->fg, w, 18);
    if (e->description[0] && strcmp(e->description, e->abstract)) wrap(e->description, ui_font(), t->fg, w, 18);
}

static int detail_pos, detail_total;
static const char* detail_status(void) {
    snprintf(status_buf, sizeof(status_buf), "%d of %d   \xE2\x86\x90 \xE2\x86\x92", detail_pos + 1, detail_total);
    return status_buf;
}

static int line_h(const line_t* l) { return l->gap + l->f->h + 4; }

// Show talk shown[*pos]; Left/Right walk through the list. Returns when going back.
static void screen_detail(int* pos) {
    int  scroll   = 0;  // first line shown
    int  laid_out = -1;
    const char* (*old_status)(void) = ui_status_text;
    ui_status_text                  = detail_status;
    for (;;) {
        if (*pos >= shown_count) *pos = shown_count - 1;
        if (*pos < 0) break;
        int entry = shown[*pos];
        if (laid_out != *pos) {
            layout_detail(entry);
            laid_out = *pos;
            scroll   = 0;
        }
        detail_pos   = *pos;
        detail_total = shown_count;
        const theme_t* t     = ui_theme();
        bool           star  = is_starred(entry);
        const char*    hints[6] = {"Back", star ? "Unstar" : "Star", NULL, NULL, NULL, NULL};
        ui_frame(view == VIEW_MINE ? "My talks" : sched_title, hints, NULL);
        int top = UI_HEADER_H + 14, bottom = GFX_H - UI_FOOTER_H - 8;
        // how far one can scroll: the last line at the bottom
        int total = 0;
        for (int i = 0; i < lines_count; i++) total += line_h(&lines[i]);
        int max_scroll = 0, h = total;
        while (max_scroll < lines_count && h > bottom - top) h -= line_h(&lines[max_scroll++]);
        if (scroll > max_scroll) scroll = max_scroll;
        uint32_t color = entry >= 0 ? events[entry].color : t->warn;
        gfx_fill(12, top, 5, bottom - top, RGB(color));
        int y = top;
        for (int i = scroll; i < lines_count; i++) {
            const line_t* l = &lines[i];
            if (y + line_h(l) > bottom) break;
            y += l->gap;
            char buf[512];
            int  n = l->len < (int)sizeof(buf) - 1 ? l->len : (int)sizeof(buf) - 1;
            memcpy(buf, l->s, n);
            buf[n] = 0;
            gfx_text(32, y, l->f, buf, RGB(l->color), -1, 0);
            y += l->f->h + 4;
        }
        if (scroll == 0) {
            if (star) draw_star(GFX_W - 36, top + 14, 16, true, RGB(entry >= 0 ? 0xFFD23F : t->warn));
            else draw_star(GFX_W - 36, top + 14, 16, false, RGB(t->dim));
        }
        if (max_scroll > 0) {  // scrollbar
            int track = bottom - top, bh = track * (lines_count - max_scroll) / lines_count;
            if (bh < 20) bh = 20;
            int by = top + (track - bh) * scroll / max_scroll;
            gfx_fill(GFX_W - 6, by, 3, bh, RGB(t->dim));
        }
        gfx_present();
        ukey_t k;
        if (!ui_get_key(&k, 1000)) continue;
        if (ui_is_back(&k)) break;
        int si = ui_symbol_index(&k);
        if (si == 1 || ui_is_enter(&k) || (k.type == UK_CHAR && (k.cp == ' ' || k.cp == 's'))) {
            int was_entry = entry;
            toggle_star(entry);
            if (view == VIEW_MINE) {  // the list changes: stay on the talk after it, or go back when empty
                build_list();
                if (!shown_count) break;
                if (was_entry < 0 || find_shown(guid_of(was_entry)) < 0) laid_out = -1;
            }
            continue;
        }
        if (k.type != UK_NAV) continue;
        switch (k.nav) {
            case BSP_INPUT_NAVIGATION_KEY_UP: if (scroll > 0) scroll--; break;
            case BSP_INPUT_NAVIGATION_KEY_DOWN: if (scroll < max_scroll) scroll++; break;
            case BSP_INPUT_NAVIGATION_KEY_LEFT: if (*pos > 0) (*pos)--; break;
            case BSP_INPUT_NAVIGATION_KEY_RIGHT: if (*pos < shown_count - 1) (*pos)++; break;
            default: break;
        }
    }
    ui_status_text = old_status;
}

// ---- filters ----

static int choose(const char* title, const char* const* names, int count, int current) {
    ui_item_t* items = heap_caps_calloc(count, sizeof(ui_item_t), MALLOC_CAP_SPIRAM);
    if (!items) return -1;
    for (int i = 0; i < count; i++) items[i] = (ui_item_t){names[i], i == current ? "selected" : NULL};
    int sel = current < 0 ? 0 : current;
    const char* const hints[6] = {"Back"};
    int r   = ui_list(title, items, count, &sel, hints, "Choose", NULL);
    free(items);
    return r == 'E' ? sel : -1;
}

static int theme_before;
static void preview_theme(int i) { settings.theme = i; }

static void screen_filters(void) {
    int sel = 0;
    for (;;) {
        char day[48], room[80], lang[48], tm[64], track[96], colours[48];
        char d[16];
        if (settings.day) fmt_day(settings.day, d, sizeof(d));
        snprintf(day, sizeof(day), "Day: %s", settings.day ? d : "all");
        snprintf(room, sizeof(room), "Room: %s", settings.room[0] ? settings.room : "all");
        snprintf(lang, sizeof(lang), "Language: %s", settings.language[0] ? settings.language : "all");
        snprintf(tm, sizeof(tm), "Time: %s", settings.time ? time_names[settings.time] : "any");
        snprintf(track, sizeof(track), "Track: %s", settings.track[0] ? settings.track : "all");
        snprintf(colours, sizeof(colours), "Colours: %s", themes[settings.theme].name);
        char about[64];
        snprintf(about, sizeof(about), "About this Fahrplan");
        char rotate[48];
        snprintf(rotate, sizeof(rotate), "Rotate automatically: %s", gfx_autorotate() ? "on" : "off");
        ui_item_t items[] = {{day, NULL},   {room, NULL},    {lang, NULL},          {tm, NULL},
                             {track, NULL}, {"Clear all filters", NULL}, {colours, NULL}, {rotate, NULL}, {about, NULL}};
        const char* const hints[6] = {"Back"};
        // the Tanmatsu's picture does not turn with it: no rotation line there
        if (CC_TANMATSU) items[7] = items[8];
        int r = ui_list("Filter", items, CC_TANMATSU ? 8 : 9, &sel, hints, "Change", NULL);
        if (r != 'E') return;
        switch (CC_TANMATSU && sel >= 7 ? sel + 1 : sel) {
            case 0: {
                const char* names[17];
                char        buf[16][32];
                names[0] = "All days";
                for (int i = 0; i < days_count && i < 16; i++) {
                    fmt_day(days[i].index, d, sizeof(d));
                    snprintf(buf[i], sizeof(buf[i]), "Day %d: %s", days[i].index, d);
                    names[i + 1] = buf[i];
                }
                int cur = 0;
                for (int i = 0; i < days_count; i++)
                    if (days[i].index == settings.day) cur = i + 1;
                int c = choose("Day", names, days_count + 1, cur);
                if (c >= 0) settings.day = c ? days[c - 1].index : 0;
                break;
            }
            case 1: {
                const char* names[33];
                char        buf[32][80];
                names[0] = "All rooms";
                int cur  = 0;
                for (int i = 0; i < rooms_count; i++) {
                    snprintf(buf[i], sizeof(buf[i]), "%s%s%s%s", rooms[i].name, rooms[i].hall[0] ? " (" : "",
                             rooms[i].hall, rooms[i].hall[0] ? ")" : "");
                    names[i + 1] = buf[i];
                    if (!strcmp(rooms[i].name, settings.room)) cur = i + 1;
                }
                int c = choose("Room", names, rooms_count + 1, cur);
                if (c >= 0) strlcpy(settings.room, c ? rooms[c - 1].name : "", sizeof(settings.room));
                break;
            }
            case 2: {
                const char* names[3] = {lang_names[0][1], lang_names[1][1], lang_names[2][1]};
                int         cur      = 0;
                for (int i = 1; i < 3; i++)
                    if (!strcmp(settings.language, lang_names[i][0])) cur = i;
                int c = choose("Language", names, 3, cur);
                if (c >= 0) strlcpy(settings.language, lang_names[c][0], sizeof(settings.language));
                break;
            }
            case 3: {
                int c = choose("Time of day", time_names, TIME_COUNT, settings.time);
                if (c >= 0) settings.time = c;
                break;
            }
            case 4: {
                const char* names[33];
                names[0] = "All tracks";
                int cur  = 0;
                for (int i = 0; i < tracks_count; i++) {
                    names[i + 1] = tracks[i].name;
                    if (!strcmp(tracks[i].name, settings.track)) cur = i + 1;
                }
                int c = choose("Track", names, tracks_count + 1, cur);
                if (c >= 0) strlcpy(settings.track, c ? tracks[c - 1].name : "", sizeof(settings.track));
                break;
            }
            case 5:
                settings.day = settings.time = 0;
                settings.room[0] = settings.language[0] = settings.track[0] = 0;
                break;
            case 6: {
                const char* names[32];
                for (int i = 0; i < themes_count && i < 32; i++) names[i] = themes[i].name;
                theme_before    = settings.theme;
                ui_list_on_move = preview_theme;
                int c           = choose("Colours", names, themes_count, settings.theme);
                settings.theme  = c >= 0 ? c : theme_before;
                break;
            }
            case 7: gfx_set_autorotate(!gfx_autorotate()); break;
            case 8: {
                char text[512];
                snprintf(text, sizeof(text),
                         "%s\n\n%d events in %d rooms over %d days.\n\nVersion: %s\n\nFrom %s\nKept in %s\n\n"
                         "Your stars are kept in " STORE_DIR " and stay when the Fahrplan changes.",
                         sched_title, events_count, rooms_count, days_count, sched_version[0] ? sched_version : "-",
                         SCHED_URL, sched_dir());
                ui_message("About", text);
                break;
            }
        }
        settings_save();
    }
}

// ---- main list ----

static void load_new(bool report) {
    char* msg = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM);
    if (!msg) return;
    if (sched_load()) {
        sync_stars(report, msg, 2048);
        if (msg[0]) ui_message("Your talks changed", msg);
    }
    free(msg);
}

static void screen_list(void) {
    int  sel[2]    = {0, 0};
    int  scroll    = 0;
    bool jumped    = false;  // to the current talk, once, when the clock is known
    char keep[40]  = "";     // guid of the selected talk, to find it back when the list changes
    build_list();
    for (;;) {
        if (sched_update_take_new()) {
            if (shown_count && sel[view] < shown_count) strlcpy(keep, guid_of(shown[sel[view]]), sizeof(keep));
            load_new(true);
            build_list();
            int i = keep[0] ? find_shown(keep) : -1;
            if (i >= 0) sel[view] = i;
        }
        if (!jumped && view == VIEW_ALL && clock_valid() && shown_count) {
            jumped = true;
            int i  = find_now();
            if (i >= 0 && events_count && time(NULL) >= events[0].start) sel[view] = i;
        }
        int* s = &sel[view];
        if (*s >= shown_count) *s = shown_count - 1;
        if (*s < 0) *s = 0;
        if (*s < scroll) scroll = *s;
        if (*s >= scroll + ROWS) scroll = *s - ROWS + 1;
        if (scroll > 0 && scroll > shown_count - ROWS) scroll = shown_count > ROWS ? shown_count - ROWS : 0;

        const theme_t* t        = ui_theme();
        const char*    hints[6] = {view == VIEW_MINE ? "All talks" : "Quit",
                                   shown_count && shown[*s] >= 0 && is_starred(shown[*s]) ? "Unstar" : "Star",
                                   view == VIEW_ALL ? "Filter" : NULL,
                                   view == VIEW_MINE ? NULL : "My talks",
                                   "Update",
                                   "Now"};
        ui_frame(view == VIEW_MINE ? "My talks" : (sched_title[0] ? sched_title : "Fahrplan"), hints, NULL);
        char summary[200];
        filter_summary(summary, sizeof(summary));
        gfx_text(16, UI_HEADER_H + 6, ui_small(), summary, RGB(filtered() && view == VIEW_ALL ? t->accent : t->dim), -1,
                 GFX_W - 32);
        if (!shown_count) {
            const char* text =
                !events_count ? "No Fahrplan yet. It is downloaded as soon as there is WiFi (networks are set up "
                                "in the launcher)."
                : view == VIEW_MINE ? "No starred talks yet.\n\nPress Star (or the space bar) on a talk to add it here."
                                    : "No talks match the filter.";
            ui_wrap_text(24, LIST_TOP + 20, GFX_W - 48, ui_font(), text, RGB(t->dim));
        }
        for (int r = 0; r < ROWS && scroll + r < shown_count; r++)
            draw_row(LIST_TOP + r * ROW_H, shown[scroll + r], scroll + r == *s, overlaps[scroll + r]);
        if (shown_count > ROWS) {
            int bh = LIST_HEIGHT * ROWS / shown_count;
            int by = LIST_TOP + (LIST_HEIGHT - bh) * scroll / (shown_count - ROWS);
            gfx_fill(GFX_W - 6, by, 3, bh, RGB(t->dim));
        }
        gfx_present();

        ukey_t k;
        if (!ui_get_key(&k, 1000)) continue;
        int  si = ui_symbol_index(&k);
        char c  = k.type == UK_CHAR ? (char)k.cp : 0;
        if (k.type == UK_NAV && k.nav == BSP_INPUT_NAVIGATION_KEY_ESC) si = 0;
        if (si == 0 || c == 'q') {
            if (view == VIEW_MINE) {
                view = VIEW_ALL;
                build_list();
                continue;
            }
            return;
        }
        if ((si == 1 || c == ' ' || c == 's') && shown_count) {
            toggle_star(shown[*s]);
            if (view == VIEW_MINE) build_list();
            continue;
        }
        if ((si == 2 || c == 'f') && view == VIEW_ALL) {
            if (shown_count) strlcpy(keep, guid_of(shown[*s]), sizeof(keep));
            screen_filters();
            build_list();
            int i = keep[0] ? find_shown(keep) : -1;
            *s    = i >= 0 ? i : 0;
            continue;
        }
        if (si == 3 || c == 'm' || c == '\t') {
            if (shown_count) strlcpy(keep, guid_of(shown[*s]), sizeof(keep));
            view = view == VIEW_MINE ? VIEW_ALL : VIEW_MINE;
            build_list();
            int i = keep[0] ? find_shown(keep) : -1;
            if (i >= 0) sel[view] = i;
            continue;
        }
        if (si == 4 || c == 'u') {
            sched_update_request();
            continue;
        }
        if (si == 5 || c == 'n') {
            int i = find_now();
            if (i >= 0) *s = i;
            continue;
        }
        if (ui_is_enter(&k) && shown_count) {
            screen_detail(s);
            build_list();
            continue;
        }
        if (k.type != UK_NAV || !shown_count) continue;
        switch (k.nav) {
            case BSP_INPUT_NAVIGATION_KEY_UP: *s = *s > 0 ? *s - 1 : shown_count - 1; break;
            case BSP_INPUT_NAVIGATION_KEY_DOWN: *s = *s < shown_count - 1 ? *s + 1 : 0; break;
            case BSP_INPUT_NAVIGATION_KEY_LEFT: *s -= ROWS; break;
            case BSP_INPUT_NAVIGATION_KEY_RIGHT: *s += ROWS; break;
            default: break;
        }
    }
}

void app_main(void) {
    // The launcher keeps the WiFi networks in NVS: never erase it here.
    esp_err_t res = nvs_flash_init();
    if (res != ESP_OK) ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(res));
    if (!gfx_init()) {
        ESP_LOGE(TAG, "display init failed");
        return;
    }
    ui_input_init();
    ui_status_text = status_text;
    bool stored    = store_init();
    // Mounting never formats (format_if_mount_failed = false in the BSP).
    bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd");
    sched_init();
    // Times as in Hamburg; the clock from NTP once WiFi is up
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
    net_start();  // also starts the clock (NTP) once connected
    if (stored) selfreg(SLUG);
    if (!stored) ui_message("Storage", "Could not open the internal storage (/int). Stars cannot be saved.");
    ui_busy(sched_title[0] ? sched_title : "Fahrplan", "Reading the Fahrplan...");
    load_new(false);
    sched_update_start();
    screen_list();
    bsp_device_restart_to_launcher();
}
