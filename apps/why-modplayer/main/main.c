// MOD Player: plays tracker music (MOD, S3M, XM, IT) from /sd/mods with libxmp, with a tracker's pattern view, a
// spectrum analyser, an oscilloscope, the sample names and a "matrix" rain, in six mthemes.
//
// Keys: space pause, left/right previous/next track, up/down previous/next pattern, Tab the playlist (Enter plays
// the highlighted track), S shuffle, R repeat (off/all/one), X a random track, V the visualisation, T the theme,
// C the CRT scanlines, O rotate with the badge on/off, Esc back to the launcher. Fn + -/= set the volume.
#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "bsp/device.h"
#include "bsp/storage.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "gfx.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "player.h"
#include "store.h"
#include "ui.h"
#include "vis.h"

static const char* TAG = "modplayer";
settings_t          settings;

#define MUSIC_DIR  "/sd/mods"
#define MAX_TRACKS 512
#define FRAME_US   33333  // 30 pictures a second

// The screen from top to bottom: header, the song, the main view, channels and scope, footer
#if CC_TANMATSU  // 800 x 480
#define SONG_TITLE_Y 32
#define SONG_INFO_Y  68
#define SONG_FILE_Y  -1  // no room
#define SONG_BAR_Y   90
#define VIEW_Y       106
#define VIEW_H       270
#define BOT_Y        382
#define BOT_H        62
#define NEXT_Y       448
#define KEYS_Y       466
#else
#define SONG_TITLE_Y 38
#define SONG_INFO_Y  76
#define SONG_FILE_Y  96
#define SONG_BAR_Y   118
#define VIEW_Y       142
#define VIEW_H       408
#define BOT_Y        562
#define BOT_H        104
#define NEXT_Y       676
#define KEYS_Y       698
#endif

#define F_TINY  (fonts[0])  // Spleen 6x12
#define F_SMALL (fonts[1])  // 8x16
#define F_MID   (fonts[2])  // 12x24
#define F_BIG   (fonts[3])  // 16x32

// ---- mthemes ----

typedef struct {
    const char* name;
    uint32_t    bg, panel, fg, dim, hi, accent, warn;
} mtheme_t;

static const mtheme_t mthemes[] = {
    {"MATRIX", 0x000800, 0x001A08, 0x00E040, 0x006020, 0xCCFFCC, 0x00FF66, 0xFF3030},
    {"AMBER", 0x0C0600, 0x201000, 0xFFB000, 0x7A5000, 0xFFE8B0, 0xFF7A00, 0xFF3030},
    {"C64", 0x352879, 0x40318D, 0x8B7FE0, 0x6C5EB5, 0xFFFFFF, 0x9AD284, 0xFF7777},
    {"AMIGA", 0x0055AA, 0x003D7A, 0xFFFFFF, 0x80AAD5, 0xFFFFFF, 0xFF8800, 0xFF4040},
    {"SYNTHWAVE", 0x12081F, 0x26103A, 0xFF4FD8, 0x6B2D7A, 0xFFE6FF, 0x3FF8FF, 0xFFD000},
    {"PHOSPHOR", 0x080808, 0x161616, 0xD8D8D8, 0x5A5A5A, 0xFFFFFF, 0x8FA8FF, 0xFF5050},
};
#define THEME_COUNT (int)(sizeof(mthemes) / sizeof(mthemes[0]))

static const mtheme_t* T;

static uint32_t mix(uint32_t a, uint32_t b, float t) {
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    int r = ((a >> 16) & 255) + (int)((((b >> 16) & 255) - ((a >> 16) & 255)) * t);
    int g = ((a >> 8) & 255) + (int)((((b >> 8) & 255) - ((a >> 8) & 255)) * t);
    int bl = (a & 255) + (int)(((b & 255) - (a & 255)) * t);
    return (uint32_t)(r << 16 | g << 8 | bl);
}

// ---- settings ----

enum { VIS_TRACKER, VIS_SPECTRUM, VIS_SAMPLES, VIS_RAIN, VIS_COUNT };
static const char* const vis_names[VIS_COUNT] = {"TRACKER", "SPECTRUM", "SAMPLES", "RAIN"};
enum { REP_OFF, REP_ALL, REP_ONE };
#if CC_TANMATSU  // the scanlines take every other row of the small letters at 800 x 480: off at first
#define CRT_DEFAULT 0
#define CRT_KEY     "crt_t"  // a key of its own, so an earlier "on" does not come back
#else
#define CRT_DEFAULT 1
#define CRT_KEY     "crt"
#endif

static const char* const rep_names[3] = {"REP OFF", "REP ALL", "REP ONE"};

static struct {
    uint8_t theme, vis, shuffle, repeat, crt;
    char    last[96];
} cfg = {0, VIS_TRACKER, 0, REP_ALL, CRT_DEFAULT, ""};

static void cfg_load(void) {
    nvs_handle_t h;
    if (nvs_open("modplayer", NVS_READONLY, &h) != ESP_OK) return;
    nvs_get_u8(h, "theme", &cfg.theme);
    nvs_get_u8(h, "vis", &cfg.vis);
    nvs_get_u8(h, "shuffle", &cfg.shuffle);
    nvs_get_u8(h, "repeat", &cfg.repeat);
    nvs_get_u8(h, CRT_KEY, &cfg.crt);
    size_t l = sizeof(cfg.last);
    nvs_get_str(h, "last", cfg.last, &l);
    nvs_close(h);
    if (cfg.theme >= THEME_COUNT) cfg.theme = 0;
    if (cfg.vis >= VIS_COUNT) cfg.vis = 0;
    if (cfg.repeat > REP_ONE) cfg.repeat = REP_ALL;
}

static void cfg_save(void) {
    nvs_handle_t h;
    if (nvs_open("modplayer", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "theme", cfg.theme);
    nvs_set_u8(h, "vis", cfg.vis);
    nvs_set_u8(h, "shuffle", cfg.shuffle);
    nvs_set_u8(h, "repeat", cfg.repeat);
    nvs_set_u8(h, CRT_KEY, cfg.crt);
    nvs_set_str(h, "last", cfg.last);
    nvs_commit(h);
    nvs_close(h);
}

// ---- playlist ----

static char* tracks[MAX_TRACKS];  // paths below MUSIC_DIR, sorted
static int   track_count;
static int   order[MAX_TRACKS];   // play order: shuffled or not
static int   current = -1;        // index into tracks
static char  status_line[96];     // errors and messages, for a few seconds
static int64_t status_until;

static bool is_module(const char* name) {
    const char* dot = strrchr(name, '.');
    static const char* const ext[] = {".mod", ".xm", ".s3m", ".it", ".mptm"};
    for (size_t i = 0; dot && i < sizeof(ext) / sizeof(ext[0]); i++) {
        if (strcasecmp(dot, ext[i]) == 0) return true;
    }
    return strncasecmp(name, "mod.", 4) == 0;  // the Amiga's way of naming them
}

static void scan(const char* dir, const char* rel, int depth) {
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) && track_count < MAX_TRACKS) {
        if (e->d_name[0] == '.') continue;
        char path[300], sub[200];
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        snprintf(sub, sizeof(sub), "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        if (e->d_type == DT_DIR) {
            if (depth < 2) scan(path, sub, depth + 1);
        } else if (is_module(e->d_name)) {
            tracks[track_count++] = strdup(sub);
        }
    }
    closedir(d);
}

static int cmp_track(const void* a, const void* b) { return strcasecmp(*(char* const*)a, *(char* const*)b); }

static void make_order(void) {
    for (int i = 0; i < track_count; i++) order[i] = i;
    if (!cfg.shuffle) return;
    for (int i = track_count - 1; i > 0; i--) {
        int j    = esp_random() % (i + 1);
        int t    = order[i];
        order[i] = order[j];
        order[j] = t;
    }
    for (int i = 0; i < track_count; i++) {  // the current track first, so "next" goes on from there
        if (order[i] == current) {
            order[i] = order[0];
            order[0] = current;
        }
    }
}

static int order_index(int track) {
    for (int i = 0; i < track_count; i++) {
        if (order[i] == track) return i;
    }
    return 0;
}

static void set_status(const char* text) {
    snprintf(status_line, sizeof(status_line), "%s", text);
    status_until = esp_timer_get_time() + 4000000;
}

static const char* base_name(const char* path) {
    const char* s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static bool play(int track) {
    if (track < 0 || track >= track_count) return false;
    char path[320], err[64];
    snprintf(path, sizeof(path), MUSIC_DIR "/%s", tracks[track]);
    current = track;
    if (!player_load(path, err, sizeof(err))) {
        char msg[96];
        snprintf(msg, sizeof(msg), "%s: %s", base_name(tracks[track]), err);
        set_status(msg);
        return false;
    }
    player_set_paused(false);
    snprintf(cfg.last, sizeof(cfg.last), "%s", tracks[track]);
    cfg_save();
    return true;
}

// Play the next (dir 1) or previous (-1) track in the play order; skip tracks that do not load.
static void step(int dir) {
    if (!track_count) return;
    int i = order_index(current < 0 ? order[0] : current);
    for (int tries = 0; tries < track_count; tries++) {
        i = (i + dir + track_count) % track_count;
        if (play(order[i])) return;
    }
}

// ---- drawing helpers ----

static void text(int x, int y, const font_t* f, const char* s, uint32_t color) {
    gfx_text(x, y, f, s, RGB(color), -1, 0);
}

static void textf(int x, int y, const font_t* f, uint32_t color, const char* fmt, ...) {
    char    buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    gfx_text(x, y, f, buf, RGB(color), -1, GFX_W - x);
}

static void hline(int x, int y, int w, uint32_t c) { gfx_fill(x, y, w, 1, RGB(c)); }

// The panel's background comes from the hardware fills at the start of draw()
static void box(int x, int y, int w, int h, const char* title) {
    gfx_rect(x, y, w, h, 1, RGB(T->dim));
    if (title) {
        int tw = gfx_text_width(F_TINY, title) + 8;
        gfx_fill(x + 10, y - 6, tw, 12, RGB(T->bg));
        text(x + 14, y - 6, F_TINY, title, T->accent);
    }
}

static void fmt_time(char* out, size_t len, int ms) {
    if (ms < 0) ms = 0;
    snprintf(out, len, "%02d:%02d", ms / 60000, ms / 1000 % 60);
}

static const char* const note_names[12] = {"C-", "C#", "D-", "D#", "E-", "F-", "F#", "G-", "G#", "A-", "A#", "B-"};

static void note_text(char* out, uint8_t note) {
    if (note == 0) {
        strcpy(out, "---");
    } else if (note == XMP_KEY_OFF || note == XMP_KEY_CUT || note == XMP_KEY_FADE) {
        strcpy(out, note == XMP_KEY_OFF ? "===" : note == XMP_KEY_CUT ? "^^^" : "~~~");
    } else {
        int n = note - 1;
        snprintf(out, 4, "%s%d", note_names[n % 12], n / 12 % 10);
    }
}

// ---- the views ----

static struct xmp_frame_info fi;
static int16_t               scope[SCOPE_FRAMES];
static float                 bands[48], peaks[48];
static float                 vu[XMP_MAX_CHANNELS];
static int                   last_row = -1, last_pos = -1;

static void update_vu(int chn) {
    for (int c = 0; c < chn && c < XMP_MAX_CHANNELS; c++) {
        struct xmp_channel_info* ci = &fi.channel_info[c];
        float                    v  = ci->volume / 64.0f;
        bool                     hit = ci->event.note && ci->event.note < 0x80 && (fi.row != last_row || fi.pos != last_pos);
        if (hit && v > vu[c]) vu[c] = v;
        vu[c] = vu[c] * 0.88f;
        if (!player_paused() && ci->period && v > vu[c] * 0.6f && vu[c] < v * 0.35f) vu[c] = v * 0.35f;
    }
    last_row = fi.row;
    last_pos = fi.pos;
}

static void draw_scope(int x, int y, int w, int h) {
    box(x, y, w, h, "SCOPE");
    int mid = y + h / 2, prev = mid;
    for (int i = 0; i < w - 4; i++) {
        int s  = scope[i * SCOPE_FRAMES / (w - 4)];
        int yy = mid - s * (h / 2 - 4) / 32768;
        int a = prev < yy ? prev : yy, b = prev < yy ? yy : prev;
        gfx_fill(x + 2 + i, a, 1, b - a + 1, RGB(T->fg));
        prev = yy;
    }
    hline(x + 2, mid, w - 4, mix(T->panel, T->dim, 0.5f));
}

static void draw_vu(int x, int y, int w, int h, int chn) {
    box(x, y, w, h, "CHANNELS");
    if (chn <= 0) return;
    int shown = chn > 32 ? 32 : chn;
    int bw    = (w - 8) / shown;
    for (int c = 0; c < shown; c++) {
        int bh = (int)(vu[c] * (h - 22));
        int bx = x + 4 + c * bw;
        for (int yy = 0; yy < bh; yy += 3) {
            float t = (float)yy / (h - 22);
            gfx_fill(bx + 1, y + h - 16 - yy - 2, bw - 3, 2, RGB(t > 0.8f ? T->warn : mix(T->dim, T->hi, t * 1.2f)));
        }
        if (bw >= 14) textf(bx + (bw - 12) / 2, y + h - 14, F_TINY, T->dim, "%02d", c + 1);
    }
}

static void draw_tracker(int x, int y, int w, int h, struct xmp_module* m) {
    box(x, y, w, h, "PATTERN");
    if (!m || fi.pattern < 0 || fi.pattern >= m->pat || !m->xxp[fi.pattern]) return;
    struct xmp_pattern* p     = m->xxp[fi.pattern];
    int                 rows  = h / 16 - 1;
    int                 chn   = m->chn;
    // the widest layout that fits: note+instrument+effect (11 chars), note+instrument (7), note (4)
    int cols = (w - 8) / 8 - 4, cw = 11;
    if (chn * cw > cols) cw = 7;
    if (chn * cw > cols) cw = 4;
    int shown = cols / cw < chn ? cols / cw : chn;
    int top   = y + 8;
    int mid   = rows / 2;
    gfx_fill(x + 2, top + mid * 16, w - 4, 16, RGB(mix(T->panel, T->accent, 0.25f)));
    for (int r = 0; r < rows; r++) {
        int row = fi.row - mid + r;
        if (row < 0 || row >= p->rows) continue;
        bool     cur = row == fi.row;
        char     line[128];
        int      n = snprintf(line, sizeof(line), "%02X ", row);
        for (int c = 0; c < shown && n < (int)sizeof(line) - 12; c++) {
            int                trk = p->index[c];
            struct xmp_event*  e   = trk < m->trk && m->xxt[trk] && row < m->xxt[trk]->rows ? &m->xxt[trk]->event[row] : NULL;
            char               nt[4] = "---";
            if (e) note_text(nt, e->note);
            if (cw == 11) {
                char ins[3] = "..", fx[4] = "...";
                if (e && e->ins) snprintf(ins, 3, "%02X", e->ins % 256);
                if (e && (e->fxt || e->fxp)) snprintf(fx, 4, "%X%02X", e->fxt & 15, e->fxp);
                n += snprintf(line + n, sizeof(line) - n, "%s %s %s|", nt, ins, fx);
            } else if (cw == 7) {
                char ins[3] = "..";
                if (e && e->ins) snprintf(ins, 3, "%02X", e->ins % 256);
                n += snprintf(line + n, sizeof(line) - n, "%s %s|", nt, ins);
            } else {
                n += snprintf(line + n, sizeof(line) - n, "%s|", nt);
            }
        }
        float    dist  = fabsf((float)(r - mid)) / mid;
        uint32_t color = cur ? T->hi : mix(T->fg, T->dim, dist);
        gfx_text(x + 6, top + r * 16, F_SMALL, line, RGB(color), -1, w - 10);
    }
}

static void draw_spectrum(int x, int y, int w, int h) {
    box(x, y, w, h, "SPECTRUM");
    int nb = 48, bw = (w - 8) / nb;
    for (int b = 0; b < nb; b++) {
        float v = player_paused() ? 0 : bands[b];
        peaks[b] = v > peaks[b] ? v : peaks[b] - 0.01f;
        if (peaks[b] < 0) peaks[b] = 0;
        int bh = (int)(v * (h - 16));
        int bx = x + 4 + b * bw;
        for (int yy = 0; yy < bh; yy += 6) {
            float t = (float)yy / (h - 16);
            gfx_fill(bx + 1, y + h - 8 - yy - 4, bw - 3, 4, RGB(mix(T->dim, T->hi, t)));
        }
        gfx_fill(bx + 1, y + h - 8 - (int)(peaks[b] * (h - 16)) - 2, bw - 3, 2, RGB(T->accent));
    }
}

static void draw_samples(int x, int y, int w, int h, struct xmp_module* m) {
    box(x, y, w, h, "SAMPLES");
    if (!m) return;
    static float glow[256];
    for (int c = 0; c < m->chn && c < XMP_MAX_CHANNELS; c++) {
        int ins = fi.channel_info[c].instrument;
        if (ins < 256 && fi.channel_info[c].volume && vu[c] > 0.2f) glow[ins] = 1;
    }
    int rows = (h - 12) / 14, colw = (w - 12) / 2;
    for (int i = 0; i < m->ins && i < rows * 2; i++) {
        int   cx = x + 8 + (i / rows) * colw, cy = y + 8 + (i % rows) * 14;
        float g  = i < 256 ? glow[i] : 0;
        if (g > 0.05f) gfx_fill(cx - 2, cy, colw - 6, 13, RGB(mix(T->panel, T->accent, g * 0.6f)));
        textf(cx, cy, F_TINY, g > 0.3f ? T->hi : T->fg, "%02X %s", i + 1, m->xxi[i].name);
        if (i < 256) glow[i] *= 0.85f;
    }
}

static void draw_rain(int x, int y, int w, int h, const char* title) {
    box(x, y, w, h, "RAIN");
    enum { COLS_MAX = 64 };
    static float drop[COLS_MAX], speed[COLS_MAX];
    static uint8_t glyphs[COLS_MAX][40];
    static bool    init;
    int            cols = (w - 8) / 12, rows = (h - 8) / 16;
    if (!init) {
        for (int c = 0; c < COLS_MAX; c++) {
            drop[c]  = -(float)(esp_random() % 40);
            speed[c] = 0.2f + (esp_random() % 100) / 120.0f;
            for (int r = 0; r < 40; r++) glyphs[c][r] = 33 + esp_random() % 94;
        }
        init = true;
    }
    float lvl = player_level();
    for (int c = 0; c < cols && c < COLS_MAX; c++) {
        drop[c] += speed[c] * (0.3f + lvl * 2.5f);
        if (drop[c] - 14 > rows) {
            drop[c]  = -(float)(esp_random() % 10);
            speed[c] = 0.2f + (esp_random() % 100) / 120.0f;
        }
        if (esp_random() % 6 == 0) glyphs[c][esp_random() % 40] = 33 + esp_random() % 94;
        for (int k = 0; k < 14; k++) {
            int r = (int)drop[c] - k;
            if (r < 0 || r >= rows || r >= 40) continue;
            uint32_t color = k == 0 ? T->hi : mix(T->fg, T->panel, k / 14.0f);
            gfx_glyph(x + 4 + c * 12, y + 4 + r * 16, F_SMALL, glyphs[c][r], RGB(color), -1, 0);
        }
    }
    // the title through the rain, a little glitchy on loud moments
    if (title && title[0]) {
        int tw = gfx_text_width(F_BIG, title);
        int tx = x + (w - tw) / 2 + (lvl > 0.7f ? (int)(esp_random() % 7) - 3 : 0);
        gfx_fill(tx - 10, y + h / 2 - 22, tw + 20, 44, RGB(T->bg));
        gfx_text(tx, y + h / 2 - 16, F_BIG, title, RGB(T->hi), -1, w - 20);
    }
}

// ---- the playlist ----

static bool show_list;
static int  list_sel, list_top;

static void draw_list(int x, int y, int w, int h) {
    box(x, y, w, h, "PLAYLIST  [ENTER] PLAY  [TAB] CLOSE");
    int rows = (h - 16) / 18;
    if (list_sel < list_top) list_top = list_sel;
    if (list_sel >= list_top + rows) list_top = list_sel - rows + 1;
    for (int r = 0; r < rows; r++) {
        int i = list_top + r;
        if (i >= track_count) break;
        int yy = y + 8 + r * 18;
        if (i == list_sel) gfx_fill(x + 2, yy - 1, w - 4, 18, RGB(mix(T->panel, T->accent, 0.35f)));
        textf(x + 8, yy, F_SMALL, i == current ? T->accent : i == list_sel ? T->hi : T->fg, "%s %03d  %s",
              i == current ? (player_paused() ? "||" : "|>") : "  ", i + 1, tracks[i]);
    }
    if (!track_count) text(x + 8, y + 12, F_SMALL, "Put .mod .xm .s3m .it files in /sd/mods", T->warn);
}

// ---- the screen ----

static void draw(void) {
    gfx_hw_begin();
    gfx_hw_fill(0, 0, GFX_W, GFX_H, T->bg);
    gfx_hw_fill(0, 0, GFX_W, 28, T->panel);
    gfx_hw_fill(8, VIEW_Y, GFX_W - 16, VIEW_H, T->panel);      // the main view
    gfx_hw_fill(8, BOT_Y, 352, BOT_H, T->panel);              // channels
    gfx_hw_fill(368, BOT_Y, GFX_W - 376, BOT_H, T->panel);    // scope
    gfx_hw_done();
    // Only this task loads and frees modules, so the patterns stay put while it draws them.
    struct xmp_module* m = player_module();

    // header
    textf(10, 6, F_SMALL, T->accent, "MODPLAYER://%s", mthemes[cfg.theme].name);
    textf(GFX_W - 10 - 21 * 8, 6, F_SMALL, T->dim, "%-8s %s %s", vis_names[cfg.vis], cfg.shuffle ? "SHUF" : "    ",
          rep_names[cfg.repeat]);  // 21 characters of 8 px, against the right edge
    hline(0, 28, GFX_W, T->dim);

    // the song
    const char* title = m && m->name[0] ? m->name : current >= 0 ? base_name(tracks[current]) : "NO SIGNAL";
    char        blink = (esp_timer_get_time() / 500000) % 2 ? '_' : ' ';
    textf(12, SONG_TITLE_Y, F_BIG, T->hi, "%s%c", title, blink);
    if (m) {
        char t1[8], t2[8];
        fmt_time(t1, sizeof(t1), fi.time);
        fmt_time(t2, sizeof(t2), fi.total_time);
        textf(12, SONG_INFO_Y, F_SMALL, T->fg, "%.24s  %dCH  POS %02X/%02X  PAT %02X  ROW %02X/%02X  BPM %3d  SPD %d", m->type,
              m->chn, fi.pos, m->len, fi.pattern, fi.row, fi.num_rows, fi.bpm, fi.speed);
        if (SONG_FILE_Y >= 0) textf(12, SONG_FILE_Y, F_SMALL, T->dim, "%s", current >= 0 ? tracks[current] : "");
        // the time bar
        int bx = 12, by = SONG_BAR_Y, bw = GFX_W - 24 - 120;
        gfx_fill(bx, by, bw, 10, RGB(T->panel));
        gfx_rect(bx, by, bw, 10, 1, RGB(T->dim));
        if (fi.total_time > 0) gfx_fill(bx + 2, by + 2, (bw - 4) * fi.time / fi.total_time, 6, RGB(T->accent));
        textf(GFX_W - 126, SONG_BAR_Y - 5, F_SMALL, T->fg, "%s/%s", t1, t2);
        if (player_paused()) textf(GFX_W - 126, SONG_INFO_Y, F_SMALL, T->warn, "** PAUSE **");
    } else {
        textf(12, SONG_INFO_Y, F_SMALL, T->dim, "%d tracks in %s", track_count, MUSIC_DIR);
    }

    // the main view
    int vy = VIEW_Y, vh = VIEW_H;
    if (show_list) {
        draw_list(8, vy, GFX_W - 16, vh);
    } else {
        switch (cfg.vis) {
            case VIS_TRACKER: draw_tracker(8, vy, GFX_W - 16, vh, m); break;
            case VIS_SPECTRUM: draw_spectrum(8, vy, GFX_W - 16, vh); break;
            case VIS_SAMPLES: draw_samples(8, vy, GFX_W - 16, vh, m); break;
            default: draw_rain(8, vy, GFX_W - 16, vh, m ? title : NULL); break;
        }
    }
    // channels and scope
    draw_vu(8, BOT_Y, 352, BOT_H, m ? m->chn : 0);
    draw_scope(368, BOT_Y, GFX_W - 376, BOT_H);

    // footer: a message, or the next track and the keys
    bool msg = esp_timer_get_time() < status_until;
    if (msg) {
        textf(10, NEXT_Y, F_SMALL, T->warn, "!! %s", status_line);
    } else if (track_count) {
        int next = order[(order_index(current < 0 ? 0 : current) + 1) % track_count];
        textf(10, NEXT_Y, F_SMALL, T->dim, "NEXT> %s", tracks[next]);
    }
    text(10, KEYS_Y, F_TINY,
         CC_TANMATSU ? "SPC pause  </> track  ^/v pattern  TAB list  S shuffle  R repeat  X random  V view  T theme  C crt  ESC quit"
                     : "SPC pause  </> track  ^/v pattern  TAB list  S shuffle  R repeat  X random  V view  T theme  C crt  O rotate  ESC quit",
         T->dim);
    gfx_scanlines(cfg.crt);  // done by the PPA in gfx_present
    gfx_present();
}

// ---- main ----

void app_main(void) {
    nvs_flash_init();  // the launcher keeps the WiFi networks in NVS: never erase it
    if (!gfx_init()) return;
    ui_input_init();
    cfg_load();
    T = &mthemes[cfg.theme];
    struct stat st;
    if (bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd") != ESP_OK || stat("/sd", &st) != 0) {
        ui_message("MOD Player", "No SD card.");
        bsp_device_restart_to_launcher();
        return;
    }
    scan(MUSIC_DIR, "", 0);
    qsort(tracks, track_count, sizeof(tracks[0]), cmp_track);
    ESP_LOGI(TAG, "%d tracks", track_count);
    if (!player_init()) {
        ui_message("MOD Player", "No audio.");
        bsp_device_restart_to_launcher();
        return;
    }
    int start = 0;
    for (int i = 0; i < track_count; i++) {
        if (strcmp(tracks[i], cfg.last) == 0) start = i;
    }
    current = track_count ? start : -1;
    make_order();
    if (track_count && !play(start)) step(1);

    int64_t next_frame = esp_timer_get_time();
    for (;;) {
        // keys
        ukey_t k;
        while (ui_get_key(&k, 0)) {
            if (k.type == UK_CHAR) {
                switch (tolower((int)k.cp)) {
                    case ' ':
                    case 'p':
                        if (player_loaded()) player_set_paused(!player_paused());
                        else if (current >= 0) play(current);
                        break;
                    case 's':
                        cfg.shuffle = !cfg.shuffle;
                        make_order();
                        set_status(cfg.shuffle ? "shuffle on" : "shuffle off");
                        break;
                    case 'r':
                        cfg.repeat = (cfg.repeat + 1) % 3;
                        set_status(rep_names[cfg.repeat]);
                        break;
                    case 'x':
                        if (track_count) play(esp_random() % track_count);
                        break;
                    case 'v': cfg.vis = (cfg.vis + 1) % VIS_COUNT; break;
                    case 't':
                        cfg.theme = (cfg.theme + 1) % THEME_COUNT;
                        T         = &mthemes[cfg.theme];
                        break;
                    case 'c': cfg.crt = !cfg.crt; break;
                    case 'o':  // rotation: not on the Tanmatsu, whose picture does not turn with it
                        if (CC_TANMATSU) break;
                        gfx_set_autorotate(!gfx_autorotate());
                        set_status(gfx_autorotate() ? "rotate with the badge" : "rotation fixed");
                        break;
                    case 'l':
                        show_list = !show_list;
                        list_sel  = current < 0 ? 0 : current;
                        break;
                    default: continue;
                }
                cfg_save();
            } else if (k.type == UK_NAV) {
                switch (k.nav) {
                    case BSP_INPUT_NAVIGATION_KEY_ESC:
                        if (show_list) {
                            show_list = false;
                            break;
                        }
                        player_set_paused(true);
                        bsp_device_restart_to_launcher();
                        return;
                    case BSP_INPUT_NAVIGATION_KEY_TAB:
                        show_list = !show_list;
                        list_sel  = current < 0 ? 0 : current;
                        break;
                    case BSP_INPUT_NAVIGATION_KEY_RIGHT: step(1); break;
                    case BSP_INPUT_NAVIGATION_KEY_LEFT:
                        if (fi.time > 3000 && player_loaded()) player_restart();
                        else step(-1);
                        break;
                    case BSP_INPUT_NAVIGATION_KEY_UP:
                        if (show_list) list_sel = list_sel > 0 ? list_sel - 1 : track_count ? track_count - 1 : 0;
                        else player_seek_position(-1);
                        break;
                    case BSP_INPUT_NAVIGATION_KEY_DOWN:
                        if (show_list) list_sel = track_count ? (list_sel + 1) % track_count : 0;
                        else player_seek_position(1);
                        break;
                    case BSP_INPUT_NAVIGATION_KEY_PGUP: list_sel = list_sel > 15 ? list_sel - 15 : 0; break;
                    case BSP_INPUT_NAVIGATION_KEY_PGDN:
                        list_sel = list_sel + 15 < track_count ? list_sel + 15 : track_count ? track_count - 1 : 0;
                        break;
                    case BSP_INPUT_NAVIGATION_KEY_RETURN:
                        if (show_list && track_count) {
                            play(list_sel);
                            show_list = false;
                        }
                        break;
                    default: break;
                }
            }
        }

        // the end of a track
        if (player_take_finished()) {
            if (cfg.repeat == REP_ONE) {
                play(current);
            } else if (cfg.repeat == REP_ALL || order_index(current) + 1 < track_count) {
                step(1);
            } else {
                set_status("end of the playlist");
            }
        }

        // analysis and the picture
        player_frame(&fi);
        player_scope(scope);
        vis_spectrum(scope, bands, 48);
        struct xmp_module* m = player_module();
        update_vu(m ? m->chn : 0);
        draw();

        next_frame += FRAME_US;
        int64_t wait = next_frame - esp_timer_get_time();
        if (wait > 0) {
            vTaskDelay(pdMS_TO_TICKS(wait / 1000) ? pdMS_TO_TICKS(wait / 1000) : 1);
        } else {
            next_frame = esp_timer_get_time();
        }
    }
}
