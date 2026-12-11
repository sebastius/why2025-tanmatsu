// media.ccc.de on the WHY2025 badge: browse the conferences and talks, watch them (H.264 720x576 decoded by FFmpeg
// on the ESP32-P4, the picture converted, scaled and rotated by the PPA), with subtitles, a timeline with seek
// preview, and downloads to the SD card for watching without WiFi.
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "api.h"
#include "bsp/device.h"
#include "bsp/storage.h"
#include "dl.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gfx.h"
#include "http.h"
#include "jpg.h"
#include "net.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "player.h"
#include "cache_tune.h"
#include "store.h"
#include "theme.h"
#include "ui.h"
#include "vtt.h"

static const char* TAG = "mediaccc";

settings_t settings;  // the shared UI's theme index (unused: our own theme below)

#define F_TINY  (fonts[0])  // 6x12
#define F_SMALL (fonts[1])  // 8x16
#define F_MID   (fonts[2])  // 12x24
#define F_BIG   (fonts[3])  // 16x32

// black, white and a terminal green
static const theme_t ccc_theme = {"media.ccc.de", 0x0A0A0A, 0xE6E6E6, 0x5BFF8F, 0x163D25, 0x3DDC84, 0x8A9099,
                                  0x141414, 0xFFFFFF, 0xFF5C5C, {0}};
#define C_BG     0x0A0A0A
#define C_PANEL  0x161616
#define C_FG     0xE6E6E6
#define C_DIM    0x8A9099
#define C_GREEN  0x3DDC84
#define C_BRIGHT 0x5BFF8F
#define C_WARN   0xFF5C5C
#define C_SEL    0x163D25

static bool sd_ok;

// ---- settings (NVS "mediaccc") ----

static const char* const sub_langs[] = {"off", "eng", "deu", "original"};
static struct {
    uint8_t quality;   // quality_t
    uint8_t sub_lang;  // index in sub_langs
    uint8_t refresh;   // display refresh: 0 = 60 Hz, 1 = 40 Hz (more memory bandwidth for the video decoder)
} cfg = {Q_ADAPTIVE, 0, 0};
static const char* const refresh_names[] = {"60 Hz", "40 Hz"};

static void cfg_load(void) {
    nvs_handle_t h;
    if (nvs_open("mediaccc", NVS_READONLY, &h) != ESP_OK) return;
    nvs_get_u8(h, "quality", &cfg.quality);
    nvs_get_u8(h, "sublang", &cfg.sub_lang);
    nvs_get_u8(h, "refresh", &cfg.refresh);
    nvs_close(h);
    if (cfg.quality > Q_FULL) cfg.quality = Q_ADAPTIVE;
    if (cfg.sub_lang > 3) cfg.sub_lang = 0;
    if (cfg.refresh > 1) cfg.refresh = 0;
}

static void cfg_save(void) {
    nvs_handle_t h;
    if (nvs_open("mediaccc", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "quality", cfg.quality);
    nvs_set_u8(h, "sublang", cfg.sub_lang);
    nvs_set_u8(h, "refresh", cfg.refresh);
    nvs_commit(h);
    nvs_close(h);
}

// Where a talk was left: NVS key "p" + 14 characters of its guid
static void pos_key(const char* guid, char* key) {
    int k = 0;
    key[k++] = 'p';
    for (const char* g = guid; *g && k < 15; g++)
        if (isalnum((unsigned char)*g)) key[k++] = *g;
    key[k] = 0;
}

static int pos_load(const char* guid) {
    nvs_handle_t h;
    int32_t      v = 0;
    char         key[16];
    pos_key(guid, key);
    if (nvs_open("mediaccc", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i32(h, key, &v);
        nvs_close(h);
    }
    return v;
}

static void pos_save(const char* guid, int seconds) {
    nvs_handle_t h;
    char         key[16];
    pos_key(guid, key);
    if (nvs_open("mediaccc", NVS_READWRITE, &h) != ESP_OK) return;
    if (seconds > 0) nvs_set_i32(h, key, seconds);
    else nvs_erase_key(h, key);
    nvs_commit(h);
    nvs_close(h);
}

// ---- small drawing helpers ----

static const char* status_text(void) {
    static char s[64];
    int         pct, kbps;
    const char* t = dl_current(&pct, &kbps);
    if (t) snprintf(s, sizeof(s), "dl %d%%  %s", pct, net_status());
    else snprintf(s, sizeof(s), "%s", net_status());
    return s;
}

static void fmt_time(char* out, size_t len, int s) {
    if (s < 0) s = 0;
    if (s >= 3600) snprintf(out, len, "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, len, "%d:%02d", s / 60, s % 60);
}

// Text cut to max_w pixels with "..."
static void text_fit(int x, int y, const font_t* f, const char* s, uint32_t color, int max_w) {
    if (gfx_text_width(f, s) <= max_w) {
        gfx_text(x, y, f, s, RGB(color), -1, max_w);
        return;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", s);
    int n = strlen(buf);
    while (n > 0) {
        do n--;
        while (n > 0 && (buf[n] & 0xC0) == 0x80);  // whole UTF-8 characters
        buf[n] = 0;
        char tmp[260];
        snprintf(tmp, sizeof(tmp), "%s...", buf);
        if (gfx_text_width(f, tmp) <= max_w) {
            gfx_text(x, y, f, tmp, RGB(color), -1, max_w);
            return;
        }
    }
}

// Word-wrapped text; returns the number of lines in all (the first `skip` lines are skipped, at most max_lines drawn)
static int wrap(int x, int y, int w, const font_t* f, const char* text, uint32_t color, int skip, int max_lines,
                bool center) {
    int         line = 0, drawn = 0;
    const char* p    = text;
    char        buf[512];
    while (*p) {
        // one line: as many words as fit
        int         len = 0, last_space = -1;
        const char* q   = p;
        while (*q && *q != '\n') {
            const char* c = q;
            utf8_next(&q);
            int k = q - c;
            if (len + k >= (int)sizeof(buf) - 1) break;
            memcpy(buf + len, c, k);
            buf[len + k] = 0;
            if (gfx_text_width(f, buf) > w) {
                q = c;
                break;
            }
            if (*c == ' ') last_space = len;
            len += k;
        }
        if (*q && *q != '\n' && last_space > 0) {  // break at the last space
            len = last_space;
            q   = p + len + 1;
        }
        buf[len] = 0;
        if (line >= skip && drawn < max_lines) {
            int lx = center ? x + (w - gfx_text_width(f, buf)) / 2 : x;
            gfx_text(lx, y + drawn * (f->h + 4), f, buf, RGB(color), -1, w);
            drawn++;
        }
        line++;
        if (*q == '\n') q++;
        if (q == p) break;
        p = q;
    }
    return line;
}

static void header(const char* title) {
    gfx_fill(0, 0, GFX_W, GFX_H, RGB(C_BG));
    gfx_fill(0, 0, GFX_W, UI_HEADER_H, RGB(0x141414));
    gfx_fill(0, UI_HEADER_H - 2, GFX_W, 2, RGB(C_GREEN));
    const char* s  = status_text();
    int         sw = gfx_text_width(F_SMALL, s);
    int         x  = 12;
    x += gfx_text(x, 8, F_MID, "media", RGB(C_FG), -1, 0);
    x += gfx_text(x, 8, F_MID, ".ccc.de", RGB(C_GREEN), -1, 0);
    if (title && title[0]) {
        x += gfx_text(x, 8, F_MID, " > ", RGB(C_DIM), -1, 0);
        text_fit(x, 8, F_MID, title, C_FG, GFX_W - 24 - sw - x);
    }
    gfx_text(GFX_W - 12 - sw, 12, F_SMALL, s, RGB(C_DIM), -1, 0);
}

static void footer(const char* text) {
    int y = GFX_H - 32;
    gfx_fill(0, y, GFX_W, 32, RGB(0x141414));
    gfx_fill(0, y, GFX_W, 1, RGB(0x2A2A2A));
    text_fit(12, y + 8, F_SMALL, text, C_DIM, GFX_W - 24);
}

static void busy(const char* what) {
    header(NULL);
    int w = gfx_text_width(F_MID, what);
    gfx_text((GFX_W - w) / 2, GFX_H / 2 - 12, F_MID, what, RGB(C_GREEN), -1, 0);
    gfx_text((GFX_W - w) / 2 + w + 4, GFX_H / 2 - 12, F_MID, "_", RGB(C_BRIGHT), -1, 0);
    gfx_present();
}

static void message(const char* title, const char* text) {
    header(title);
    wrap(40, 200, GFX_W - 80, F_MID, text, C_FG, 0, 12, true);
    footer("any key: back");
    gfx_present();
    ukey_t k;
    while (!ui_get_key(&k, 60000)) {}
}

// Copy (part of) a picture into the canvas, scaled (nearest) to w x h
static void blit(const picture_t* p, int sx, int sy, int sw, int sh, int x, int y, int w, int h) {
    for (int j = 0; j < h; j++) {
        int yy = y + j;
        if (yy < 0 || yy >= GFX_H) continue;
        const uint16_t* row = p->px + (size_t)(sy + j * sh / h) * p->stride + sx;
        uint16_t*       d   = gfx_canvas + yy * GFX_W;
        for (int i = 0; i < w; i++) {
            int xx = x + i;
            if (xx >= 0 && xx < GFX_W) d[xx] = row[i * sw / w];
        }
    }
}

static char* read_file(const char* path, size_t max, size_t* len) {
    *len    = 0;
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* data = n > 0 && (size_t)n <= max ? heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM) : NULL;
    if (data && fread(data, 1, n, f) == (size_t)n) {
        data[n] = 0;
        *len    = n;
    } else {
        free(data);
        data = NULL;
    }
    fclose(f);
    return data;
}

// A file from the SD card (path, when set and there) or else from the web (url)
static char* get_data(const char* url, const char* path, size_t max, size_t* len) {
    char* data = path ? read_file(path, max, len) : NULL;
    if (!data && url && url[0] && net_is_connected()) {
        if (http_get(url, &data, len, max) != 200) {
            free(data);
            data = NULL;
            *len = 0;
        }
    }
    return data;
}

static bool load_picture(const char* url, const char* path, picture_t* out) {
    size_t len;
    char*  data = get_data(url, path, 4 << 20, &len);
    bool   ok   = data && jpg_decode((uint8_t*)data, len, out);
    free(data);
    return ok;
}

// ---- lists of talks ----

static char list_title[96];

static void draw_events(const event_t* ev, int n, int sel, int top, int rows) {
    header(list_title);
    const int row_h = 58, y0 = UI_HEADER_H + 4;
    for (int r = 0; r < rows && top + r < n; r++) {
        const event_t* e = &ev[top + r];
        int            y = y0 + r * row_h;
        bool           s = top + r == sel;
        if (s) {
            gfx_fill(0, y, GFX_W, row_h - 2, RGB(C_SEL));
            gfx_fill(0, y, 4, row_h - 2, RGB(C_BRIGHT));
        }
        int        pct, right = GFX_W - 12;
        dl_state_t ds        = dl_state(e->guid, &pct);
        char       badge[24] = "";
        if (ds == DL_DONE) snprintf(badge, sizeof(badge), "[offline]");
        else if (ds == DL_ACTIVE) snprintf(badge, sizeof(badge), "[dl %d%%]", pct);
        else if (ds == DL_QUEUED) snprintf(badge, sizeof(badge), "[queued]");
        else if (ds == DL_PARTIAL) snprintf(badge, sizeof(badge), "[partial]");
        if (badge[0]) {
            right -= gfx_text_width(F_SMALL, badge);
            gfx_text(right, y + 8, F_SMALL, badge, RGB(C_GREEN), -1, 0);
            right -= 8;
        }
        text_fit(14, y + 4, F_MID, e->title, s ? 0xFFFFFF : C_FG, right - 14);
        char meta[256], dur[16];
        fmt_time(dur, sizeof(dur), e->duration);
        snprintf(meta, sizeof(meta), "%s  %s  %s  %s%s%s", e->date, dur, e->lang, e->conf, e->persons[0] ? "  / " : "",
                 e->persons);
        text_fit(14, y + 32, F_SMALL, meta, s ? C_GREEN : C_DIM, GFX_W - 28);
    }
    if (n == 0) gfx_text(40, 200, F_MID, "nothing here", RGB(C_DIM), -1, 0);
    char pos[32];
    snprintf(pos, sizeof(pos), "%d/%d", n ? sel + 1 : 0, n);
    footer("Enter: open   left/right: page   D: download   Esc: back");
    gfx_text(GFX_W - 12 - gfx_text_width(F_SMALL, pos), GFX_H - 24, F_SMALL, pos, RGB(C_DIM), -1, 0);
    gfx_present();
}

static void show_event(event_t* e, const recs_t* known);

static void events_screen(const char* title, event_t* ev, int n) {
    snprintf(list_title, sizeof(list_title), "%s", title);
    const int rows = (GFX_H - UI_HEADER_H - 4 - 32) / 58;
    int       sel = 0, top = 0;
    for (;;) {
        if (sel < top) top = sel;
        if (sel >= top + rows) top = sel - rows + 1;
        draw_events(ev, n, sel, top, rows);
        ukey_t k;
        if (!ui_get_key(&k, 2000)) continue;  // redraw now and then: download progress
        if (ui_is_back(&k)) return;
        if (n == 0) continue;
        if (k.type == UK_NAV) {
            switch (k.nav) {
                case BSP_INPUT_NAVIGATION_KEY_UP: sel = sel > 0 ? sel - 1 : n - 1; break;
                case BSP_INPUT_NAVIGATION_KEY_DOWN: sel = sel < n - 1 ? sel + 1 : 0; break;
                case BSP_INPUT_NAVIGATION_KEY_LEFT:
                case BSP_INPUT_NAVIGATION_KEY_PGUP: sel = sel > rows ? sel - rows : 0; break;
                case BSP_INPUT_NAVIGATION_KEY_RIGHT:
                case BSP_INPUT_NAVIGATION_KEY_PGDN: sel = sel + rows < n ? sel + rows : n - 1; break;
                default: break;
            }
        }
        if (ui_is_enter(&k)) show_event(&ev[sel], NULL);
        if (k.type == UK_CHAR && (k.ascii == 'd' || k.ascii == 'D') && sd_ok) {
            dl_state_t ds = dl_state(ev[sel].guid, NULL);
            if (ds == DL_NONE || ds == DL_PARTIAL) {
                busy("looking up the recording");
                recs_t r;
                if (api_recordings(ev[sel].url, &r)) dl_add(&ev[sel], &r);
            }
        }
    }
}

static void fetch_events(const char* title, const char* url, bool by_date) {
    busy("loading");
    event_t* ev;
    int      n = api_events(url, &ev, by_date);
    if (n < 0) {
        message(title, net_is_connected() ? "Could not load the list." : "No WiFi. Downloaded talks are under Downloads.");
        return;
    }
    events_screen(title, ev, n);
    api_free_events(ev, n);
}

// ---- the player ----

typedef struct {
    event_t*  e;
    recs_t    r;
    bool      local;     // the video is on the SD card
    char      dir[80];   // its download folder, "" when none
    picture_t timeline;  // the strip under the video
    vtt_t     thumbs;    // tile index of the sprites
    char      thumbs_base[256];
    vtt_t     subs;
    int       sub_i;  // index in r.subs, -1 off
    // the seek preview: sprites fetched by a task
    picture_t sprite[2];
    char      sprite_name[2][96];
    uint16_t* tile;  // up to 160x90, DMA-capable, for the PPA
    int       tile_w, tile_h;
} play_t;

static SemaphoreHandle_t sprite_mx;
static char              sprite_want[96];
static volatile bool     sprite_busy;

// Fetch and decode the sprite named in sprite_want, in the background: the UI stays responsive
static void sprite_task(void* arg) {
    play_t* p = arg;
    char    name[96];
    xSemaphoreTake(sprite_mx, portMAX_DELAY);
    snprintf(name, sizeof(name), "%s", sprite_want);
    xSemaphoreGive(sprite_mx);
    picture_t pic;
    char      url[400], path[200];
    snprintf(url, sizeof(url), "%s%s", p->thumbs_base, name);
    snprintf(path, sizeof(path), "%s/%s", p->dir, name);
    bool ok = load_picture(url, p->dir[0] ? path : NULL, &pic);
    xSemaphoreTake(sprite_mx, portMAX_DELAY);
    if (ok) {
        picture_free(&p->sprite[1]);
        p->sprite[1] = p->sprite[0];
        snprintf(p->sprite_name[1], sizeof(p->sprite_name[1]), "%s", p->sprite_name[0]);
        p->sprite[0] = pic;
        snprintf(p->sprite_name[0], sizeof(p->sprite_name[0]), "%s", name);
    }
    sprite_busy = false;
    xSemaphoreGive(sprite_mx);
    vTaskDelete(NULL);
}

// The thumbnail tile at time t into p->tile; false when it is not (yet) there
static bool tile_at(play_t* p, double t) {
    if (!p->thumbs.n || !p->tile) return false;
    char file[96];
    int  x, y, w, h;
    if (!vtt_tile_at(&p->thumbs, (int32_t)(t * 1000), file, sizeof(file), &x, &y, &w, &h)) return false;
    char*       slash = strrchr(file, '/');
    const char* name  = slash ? slash + 1 : file;
    xSemaphoreTake(sprite_mx, portMAX_DELAY);
    picture_t* s = NULL;
    for (int i = 0; i < 2; i++)
        if (p->sprite[i].px && strcmp(p->sprite_name[i], name) == 0) s = &p->sprite[i];
    if (!s && !sprite_busy) {
        snprintf(sprite_want, sizeof(sprite_want), "%s", name);
        sprite_busy = true;
        if (xTaskCreatePinnedToCore(sprite_task, "sprite", 6144, p, 4, NULL, 0) != pdPASS) sprite_busy = false;
    }
    bool ok = false;
    if (s && x + w <= s->w && y + h <= s->h && w <= 160 && h <= 90) {
        for (int j = 0; j < h; j++) memcpy(p->tile + j * w, s->px + (size_t)(y + j) * s->stride + x, w * 2);
        p->tile_w = w, p->tile_h = h;
        esp_cache_msync(p->tile, 160 * 90 * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        ok = true;
    }
    xSemaphoreGive(sprite_mx);
    return ok;
}

static void load_subs(play_t* p, int i) {
    vtt_free(&p->subs);
    p->sub_i = -1;
    if (i < 0 || i >= p->r.nsubs) return;
    char path[200];
    snprintf(path, sizeof(path), "%s/sub-%s.vtt", p->dir, p->r.subs[i].lang);
    size_t len;
    char*  text = get_data(p->r.subs[i].url, p->dir[0] ? path : NULL, 2 << 20, &len);
    if (text && vtt_parse(text, &p->subs)) p->sub_i = i;
    free(text);
}

static int pick_subs(const play_t* p) {
    if (cfg.sub_lang == 0) return -1;
    for (int i = 0; i < p->r.nsubs; i++) {
        const char* l = p->r.subs[i].lang;
        if (cfg.sub_lang == 3 ? strcmp(l, p->e->lang) == 0 : strcmp(l, sub_langs[cfg.sub_lang]) == 0) return i;
    }
    return -1;
}

#define VID_Y 40
#define VID_H 396  // 720x576 PAL is 16:9, 720 x 405; the PPA scales in 1/16 steps: 576 * 11/16 = 396

static const char* const quality_names[] = {"adaptive", "steady", "full"};

static void draw_player(play_t* p, double t, double seek_target, bool seeking, const char* note) {
    double dur = player_duration() > 0 ? player_duration() : p->e->duration;
    // the header: the title
    const char* s = status_text();
    gfx_fill(0, 0, GFX_W, VID_Y, RGB(0x141414));
    text_fit(12, 8, F_MID, p->e->title, C_FG, GFX_W - 36 - gfx_text_width(F_SMALL, s));
    gfx_text(GFX_W - 12 - gfx_text_width(F_SMALL, s), 12, F_SMALL, s, RGB(C_DIM), -1, 0);
    int y = VID_Y + VID_H;
    gfx_fill(0, y, GFX_W, GFX_H - y, RGB(C_BG));
    // subtitles, or a note
    const char* sub = p->sub_i >= 0 ? vtt_at(&p->subs, (int32_t)(t * 1000)) : NULL;
    if (note && note[0]) wrap(16, y + 6, GFX_W - 32, F_MID, note, C_GREEN, 0, 2, true);
    else if (sub) wrap(16, y + 6, GFX_W - 32, F_MID, sub, 0xFFFFFF, 0, 2, true);
    // the timeline strip, the buffered part and the position
    int sy = y + 66, sh = 54;
    if (p->timeline.px) blit(&p->timeline, 0, 0, p->timeline.w, p->timeline.h, 0, sy, GFX_W, sh);
    else gfx_fill(0, sy, GFX_W, sh, RGB(C_PANEL));
    float  fps;
    int    dropped, kbps;
    double buffered;
    player_stats(&fps, &dropped, &kbps, &buffered);
    int bar_y = sy + sh + 2;
    gfx_fill(0, bar_y, GFX_W, 6, RGB(0x222222));
    if (dur > 0) {
        int px = (int)(t / dur * GFX_W), bx = p->local ? GFX_W : (int)((t + buffered) / dur * GFX_W);
        if (px > GFX_W) px = GFX_W;
        if (bx > GFX_W) bx = GFX_W;
        gfx_fill(0, bar_y, bx, 6, RGB(0x1E5E3A));
        gfx_fill(0, bar_y, px, 6, RGB(C_GREEN));
        gfx_fill(px > 0 ? px - 1 : 0, sy - 4, 3, sh + 12, RGB(0xFFFFFF));
        if (seeking) {
            int qx = (int)(seek_target / dur * GFX_W);
            gfx_fill(qx > 1 ? qx - 2 : 0, sy - 8, 5, sh + 16, RGB(C_BRIGHT));
        }
    }
    // time and state
    int  ty = bar_y + 14;
    char a[16], b[16], line[96];
    fmt_time(a, sizeof(a), (int)(seeking ? seek_target : t));
    fmt_time(b, sizeof(b), (int)dur);
    snprintf(line, sizeof(line), "%s / %s", a, b);
    gfx_text(12, ty, F_MID, line, RGB(seeking ? C_BRIGHT : C_FG), -1, 0);
    pstate_t    ps = player_state();
    const char* st = ps == PS_OPENING ? "opening"
                     : ps == PS_ENDED ? "ended"
                     : ps == PS_ERROR ? "error"
                     : seeking        ? "seeking"
                     : player_paused() ? "paused"
                     : player_buffering() ? "buffering"
                                          : "playing";
    char info[128];
    if (player_has_video())
        snprintf(info, sizeof(info), "%s  %.1f fps  %s%s", st, fps, quality_names[cfg.quality], p->local ? "  offline" : "");
    else snprintf(info, sizeof(info), "%s  audio + slides%s", st, p->local ? "  offline" : "");
    if (!p->local && kbps)
        snprintf(info + strlen(info), sizeof(info) - strlen(info), "  %d kbit/s", kbps);
    gfx_text(GFX_W - 12 - gfx_text_width(F_SMALL, info), ty + 6, F_SMALL, info, RGB(C_DIM), -1, 0);
    // subtitles / audio
    char opts[128];
    snprintf(opts, sizeof(opts), "subs: %s   audio track %d/%d (%s)", p->sub_i >= 0 ? p->r.subs[p->sub_i].lang : "off",
             player_audio_tracks() ? player_audio_track() + 1 : 0, player_audio_tracks(), p->r.video.lang);
    gfx_text(12, ty + 32, F_SMALL, opts, RGB(C_DIM), -1, 0);
    footer("Spc pause  </> 10s  up/dn 1min  [ ] 5min  0-9 jump  S subs  A audio  Q mode  D dl  Esc");
}

static void play(event_t* e, const recs_t* r_in, bool want_video) {
    play_t* p = heap_caps_calloc(1, sizeof(play_t), MALLOC_CAP_SPIRAM);
    if (!p) return;
    p->e     = e;
    p->r     = *r_in;
    p->sub_i = -1;
    if (!sprite_mx) sprite_mx = xSemaphoreCreateMutex();
    p->tile = heap_caps_aligned_calloc(128, 160 * 90, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    char path[200] = "";
    if (sd_ok && dl_state(e->guid, NULL) != DL_NONE) dl_dir(e->guid, p->dir, sizeof(p->dir));
    if (p->dir[0]) {
        snprintf(path, sizeof(path), "%s/video.mp4", p->dir);
        struct stat st;
        p->local = stat(path, &st) == 0;
    }
    busy("opening");
    // the timeline strip, the thumbnail index, the subtitles
    char tp[200];
    snprintf(tp, sizeof(tp), "%s/timeline.jpg", p->dir);
    load_picture(e->timeline_url, p->dir[0] ? tp : NULL, &p->timeline);
    snprintf(tp, sizeof(tp), "%s/thumbs.vtt", p->dir);
    size_t len;
    char*  text = get_data(e->thumbs_url, p->dir[0] ? tp : NULL, 1 << 20, &len);
    if (text) vtt_parse(text, &p->thumbs);
    free(text);
    snprintf(p->thumbs_base, sizeof(p->thumbs_base), "%s", e->thumbs_url);
    char* slash = strrchr(p->thumbs_base, '/');
    if (slash) slash[1] = 0;
    load_subs(p, pick_subs(p));
    // start where it was left
    int resume = pos_load(e->guid);
    if (e->duration && resume > e->duration - 30) resume = 0;
    player_set_quality(cfg.quality);
    bool video = want_video && !p->r.hd_only;
    header(e->title);
    gfx_video_rect(0, VID_Y, GFX_W, VID_H);
    bool ok = p->local ? player_start(path, false, video, resume) : player_start(p->r.video.url, true, video, resume);
    if (!ok) {
        gfx_video_rect(0, 0, 0, 0);
        char m[160];
        snprintf(m, sizeof(m), "Cannot play this talk: %s", player_error());
        message(e->title, m);
    } else {
        double  seek_target = 0;
        bool    seeking = false, was_paused = false;
        int64_t seek_t = 0, drawn = 0;
        int     last_tile = -1;
        char    note[96]  = "";
        int64_t note_until = 0;
        if (p->r.hd_only || !want_video) {
            snprintf(note, sizeof(note), "%s", p->r.hd_only ? "only HD video here: audio with the slides" : "audio with the slides");
            note_until = esp_timer_get_time() + 5000000;
        } else if (resume > 0) {
            char a[16];
            fmt_time(a, sizeof(a), resume);
            snprintf(note, sizeof(note), "resuming at %s  (Home: back to the start)", a);
            note_until = esp_timer_get_time() + 5000000;
        }
        for (;;) {
            int64_t now = esp_timer_get_time();
            double  t   = player_time();
            // the picture without video, and while seeking: the thumbnail tile
            if (seeking || !player_has_video()) {
                double tt  = seeking ? seek_target : t;
                int    key = (int)(tt * 2);
                if (key != last_tile && tile_at(p, tt)) {
                    last_tile = key;
                    gfx_video_frame(p->tile, p->tile_w, p->tile_h, false);
                }
            }
            if (now - drawn > 500000) {
                draw_player(p, t, seek_target, seeking, now < note_until ? note : NULL);
                gfx_present();
                drawn = now;
            }
            if (player_state() == PS_ERROR) {
                char m[160];
                snprintf(m, sizeof(m), "Playback stopped: %s", player_error());
                player_stop();
                gfx_video_rect(0, 0, 0, 0);
                message(e->title, m);
                break;
            }
            // a seek: once the keys have been still for a moment
            if (seeking && now - seek_t > 700000) {
                seeking = false;
                player_seek(seek_target);
                if (!was_paused) player_pause(false);
                last_tile = -1;
                drawn     = 0;
            }
            ukey_t k;
            if (!ui_get_key(&k, seeking ? 50 : 100)) continue;
            double step = 0;
            if (ui_is_back(&k)) break;
            double dur = player_duration() > 0 ? player_duration() : e->duration;
            if (k.type == UK_NAV) {
                switch (k.nav) {
                    case BSP_INPUT_NAVIGATION_KEY_LEFT: step = -10; break;
                    case BSP_INPUT_NAVIGATION_KEY_RIGHT: step = 10; break;
                    case BSP_INPUT_NAVIGATION_KEY_UP: step = 60; break;
                    case BSP_INPUT_NAVIGATION_KEY_DOWN: step = -60; break;
                    case BSP_INPUT_NAVIGATION_KEY_PGUP: step = 300; break;
                    case BSP_INPUT_NAVIGATION_KEY_PGDN: step = -300; break;
                    case BSP_INPUT_NAVIGATION_KEY_HOME: step = -1e7; break;
                    case BSP_INPUT_NAVIGATION_KEY_END: step = 1e7; break;
                    case BSP_INPUT_NAVIGATION_KEY_RETURN: player_pause(!player_paused()); break;
                    default: break;
                }
                if (k.mods & BSP_INPUT_MODIFIER_SHIFT) step *= 5;
            } else if (k.type == UK_CHAR) {
                char c = tolower((unsigned char)k.ascii);
                if (c == ' ' || c == 'p') player_pause(!player_paused());
                else if (c == '[') step = -300;
                else if (c == ']') step = 300;
                else if (c == ',') step = -10;
                else if (c == '.') step = 10;
                else if (c >= '0' && c <= '9') step = dur * (c - '0') / 10.0 - (seeking ? seek_target : t);
                else if (c == 's') {
                    int next = p->r.nsubs ? (p->sub_i + 2) % (p->r.nsubs + 1) - 1 : -1;  // off, 0, 1, ..., off
                    load_subs(p, next);
                    if (next >= 0 && p->sub_i < 0) snprintf(note, sizeof(note), "subtitles not available");
                    else if (!p->r.nsubs) snprintf(note, sizeof(note), "this talk has no subtitles");
                    else snprintf(note, sizeof(note), "subtitles: %s", p->sub_i >= 0 ? p->r.subs[p->sub_i].lang : "off");
                    note_until = esp_timer_get_time() + 2500000;
                } else if (c == 'a') {
                    if (player_audio_tracks() > 1) {
                        player_next_audio_track();
                        snprintf(note, sizeof(note), "audio track %d of %d",
                                 (player_audio_track() + 1) % player_audio_tracks() + 1, player_audio_tracks());
                    } else {
                        snprintf(note, sizeof(note), "only one audio track");
                    }
                    note_until = esp_timer_get_time() + 2500000;
                } else if (c == 'q') {
                    cfg.quality = (cfg.quality + 1) % 3;
                    player_set_quality(cfg.quality);
                    cfg_save();
                    snprintf(note, sizeof(note), "video mode: %s%s", quality_names[cfg.quality],
                             cfg.quality == Q_FULL ? " (may not keep up)" : cfg.quality == Q_STEADY ? " (P-frames only)" : "");
                    note_until = esp_timer_get_time() + 2500000;
                } else if (c == 'd' && !p->local) {
                    if (sd_ok && dl_add(e, &p->r)) snprintf(note, sizeof(note), "downloading to the SD card");
                    else snprintf(note, sizeof(note), sd_ok ? "already downloading" : "no SD card");
                    note_until = esp_timer_get_time() + 2500000;
                }
            }
            if (step != 0) {
                if (!seeking) {
                    seek_target = t;
                    was_paused  = player_paused();
                    player_pause(true);
                    seeking = true;
                }
                seek_target += step;
                if (seek_target < 0) seek_target = 0;
                if (dur > 0 && seek_target > dur - 2) seek_target = dur - 2;
                seek_t    = esp_timer_get_time();
                last_tile = -1;
            }
            drawn = 0;
        }
        double t = player_time(), dur = player_duration();
        pos_save(e->guid, player_state() == PS_ENDED || (dur > 0 && t > dur - 30) ? 0 : (int)t);
        player_stop();
        gfx_video_rect(0, 0, 0, 0);
    }
    while (sprite_busy) vTaskDelay(pdMS_TO_TICKS(50));
    picture_free(&p->timeline);
    picture_free(&p->sprite[0]);
    picture_free(&p->sprite[1]);
    vtt_free(&p->thumbs);
    vtt_free(&p->subs);
    free(p->tile);
    free(p);
}

// ---- one talk ----

// recordings of a downloaded talk without a connection: what its meta.json knows
static bool offline_recs(const event_t* e, recs_t* r) {
    char dir[80], path[200];
    dl_dir(e->guid, dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/meta.json", dir);
    size_t len;
    char*  json = read_file(path, 256 << 10, &len);
    if (!json) return false;
    event_t* tmp = heap_caps_calloc(1, sizeof(event_t), MALLOC_CAP_SPIRAM);
    bool     ok  = tmp && api_event_from_json(json, tmp, r);
    if (tmp) api_free_events(tmp, 1);
    free(json);
    return ok;
}

static void show_event(event_t* e, const recs_t* known) {
    recs_t    r;
    bool      have_r = false;
    picture_t thumb  = {0};
    if (known) {
        r      = *known;
        have_r = true;
    }
    busy("loading");
    if (net_is_connected()) {
        recs_t fresh;
        if (api_recordings(e->url, &fresh)) r = fresh, have_r = true;
        load_picture(e->thumb_url, NULL, &thumb);
    }
    if (!have_r && sd_ok) have_r = offline_recs(e, &r);
    int scroll = 0;
    for (;;) {
        header(e->conf);
        int y = UI_HEADER_H + 10, x = 16, w = GFX_W - 32;
        if (thumb.px) {
            int tw = 256, th = thumb.h * tw / (thumb.w ? thumb.w : 1);
            if (th > 144) th = 144;
            blit(&thumb, 0, 0, thumb.w, thumb.h, GFX_W - 16 - tw, y, tw, th);
            w = GFX_W - 32 - tw - 16;
        }
        int lines = wrap(x, y, w, F_MID, e->title, 0xFFFFFF, 0, 3, false);
        y += (lines < 3 ? lines : 3) * 28 + 4;
        if (e->subtitle[0]) {
            int l = wrap(x, y, w, F_SMALL, e->subtitle, C_DIM, 0, 2, false);
            y += (l < 2 ? l : 2) * 20;
        }
        if (e->persons[0]) {
            text_fit(x, y, F_SMALL, e->persons, C_GREEN, w);
            y += 20;
        }
        char meta[160], dur[16];
        fmt_time(dur, sizeof(dur), e->duration);
        snprintf(meta, sizeof(meta), "%s  %s  %s  %d views", e->date, dur, e->lang, e->views);
        text_fit(x, y, F_SMALL, meta, C_DIM, w);
        y += 24;
        if (y < UI_HEADER_H + 170) y = UI_HEADER_H + 170;
        // the recording
        int        pct;
        dl_state_t ds = dl_state(e->guid, &pct);
        char       st[200];
        if (!have_r) snprintf(st, sizeof(st), net_is_connected() ? "no recording found" : "offline");
        else if (r.hd_only) snprintf(st, sizeof(st), "only HD video: plays as audio with slides");
        else snprintf(st, sizeof(st), "720x576, %d MB, audio %s, %d subtitle(s)", r.video.size_mb, r.video.lang, r.nsubs);
        if (ds == DL_DONE) strcat(st, "  [on the SD card]");
        else if (ds == DL_ACTIVE) snprintf(st + strlen(st), sizeof(st) - strlen(st), "  [downloading %d%%]", pct);
        else if (ds == DL_QUEUED) strcat(st, "  [queued]");
        else if (ds == DL_PARTIAL) strcat(st, "  [partly downloaded]");
        gfx_fill(0, y, GFX_W, 28, RGB(C_PANEL));
        text_fit(16, y + 6, F_SMALL, st, ds == DL_DONE ? C_GREEN : C_FG, GFX_W - 32);
        y += 36;
        int resume = pos_load(e->guid);
        if (resume > 0) {
            char a[16], m[64];
            fmt_time(a, sizeof(a), resume);
            snprintf(m, sizeof(m), "left at %s", a);
            gfx_text(16, y, F_SMALL, m, RGB(C_BRIGHT), -1, 0);
            y += 22;
        }
        // the description, scrollable
        int avail = (GFX_H - 32 - 8 - y) / 20;
        int total = wrap(16, y, GFX_W - 32, F_SMALL, e->desc, C_FG, scroll, avail, false);
        footer(ds == DL_DONE || ds == DL_PARTIAL || ds == DL_QUEUED || ds == DL_ACTIVE
                   ? "Enter: play  V: audio+slides  X: delete download  up/dn: scroll  Esc: back"
                   : "Enter: play  V: audio+slides  D: download  up/dn: scroll  Esc: back");
        gfx_present();
        ukey_t k;
        if (!ui_get_key(&k, 2000)) continue;
        if (ui_is_back(&k)) break;
        if (k.type == UK_NAV && k.nav == BSP_INPUT_NAVIGATION_KEY_DOWN && scroll + avail < total) scroll += 3;
        if (k.type == UK_NAV && k.nav == BSP_INPUT_NAVIGATION_KEY_UP) scroll = scroll > 3 ? scroll - 3 : 0;
        char c = k.type == UK_CHAR ? tolower((unsigned char)k.ascii) : 0;
        if ((ui_is_enter(&k) || c == 'v') && have_r) play(e, &r, c != 'v');
        if (c == 'd' && have_r && sd_ok && (ds == DL_NONE || ds == DL_PARTIAL)) dl_add(e, &r);
        if (c == 'x' && ds != DL_NONE) {
            header(e->title);
            wrap(40, 240, GFX_W - 80, F_MID, "Delete this talk from the SD card?\nEnter: yes   Esc: no", C_FG, 0, 4, true);
            gfx_present();
            ukey_t k2;
            while (!ui_get_key(&k2, 60000)) {}
            if (ui_is_enter(&k2)) dl_delete(e->guid);
        }
    }
    picture_free(&thumb);
}

// ---- menus ----

static void conferences_screen(void) {
    busy("loading conferences");
    conf_t* c;
    int     n = api_conferences(&c);
    if (n < 0) {
        message("Conferences", net_is_connected() ? "Could not load the conferences." : "No WiFi.");
        return;
    }
    ui_item_t* items = heap_caps_calloc(n ? n : 1, sizeof(ui_item_t), MALLOC_CAP_SPIRAM);
    for (int i = 0; items && i < n; i++) items[i] = (ui_item_t){c[i].title, c[i].date};
    int sel = 0;
    while (items) {
        int r = ui_list("Conferences", items, n, &sel, NULL, "talks", "none");
        if (r != 'E' || !n) break;
        fetch_events(c[sel].title, c[sel].url, false);
    }
    free(items);
    api_free_conferences(c, n);
}

static void search_screen(void) {
    static char q[64];
    if (!ui_input("Search", "Search talks (title, speaker, conference):", q, sizeof(q), false) || !q[0]) return;
    char url[256], enc[200];
    int  k = 0;
    for (const char* s = q; *s && k < (int)sizeof(enc) - 4; s++) {
        unsigned char ch = *s;
        if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.') enc[k++] = ch;
        else k += snprintf(enc + k, sizeof(enc) - k, "%%%02X", ch);
    }
    enc[k] = 0;
    snprintf(url, sizeof(url), API_BASE "events/search?q=%s", enc);
    char title[96];
    snprintf(title, sizeof(title), "\"%s\"", q);
    fetch_events(title, url, false);
}

static void downloads_screen(void) {
    if (!sd_ok) {
        message("Downloads", "No SD card.");
        return;
    }
    static int sel;
    for (;;) {
        dl_item_t* items;
        int        n      = dl_list(&items);
        ui_item_t* li     = heap_caps_calloc(n ? n : 1, sizeof(ui_item_t), MALLOC_CAP_SPIRAM);
        char(*detail)[32] = heap_caps_calloc(n ? n : 1, 32, MALLOC_CAP_SPIRAM);
        if (!li || !detail) {
            free(li);
            free(detail);
            free(items);
            return;
        }
        for (int i = 0; i < n; i++) {
            int        pct;
            dl_state_t st = dl_state(items[i].guid, &pct);
            if (st == DL_DONE) snprintf(detail[i], 32, "offline");
            else if (st == DL_ACTIVE) snprintf(detail[i], 32, "%d%%", pct);
            else if (st == DL_QUEUED) snprintf(detail[i], 32, "queued");
            else snprintf(detail[i], 32, "partial");
            li[i] = (ui_item_t){items[i].title, detail[i]};
        }
        if (sel >= n) sel = n ? n - 1 : 0;
        int r = ui_list("Downloads", li, n, &sel, NULL, "open", "Nothing downloaded yet: D on a talk downloads it.");
        if (r == 'E' && n) {
            char path[200];
            snprintf(path, sizeof(path), DL_ROOT "/%s/meta.json", items[sel].guid);
            size_t   len;
            char*    json = read_file(path, 256 << 10, &len);
            event_t* e    = heap_caps_calloc(1, sizeof(event_t), MALLOC_CAP_SPIRAM);
            recs_t   rr;
            if (json && e && api_event_from_json(json, e, &rr)) {
                show_event(e, &rr);
                api_free_events(e, 1);
            } else {
                free(e);
            }
            free(json);
        }
        free(li);
        free(detail);
        free(items);
        if (r != 'E' || !n) return;
    }
}

static void settings_screen(void) {
    int sel = 0;
    for (;;) {
        ui_item_t items[] = {{"Video mode", quality_names[cfg.quality]},
                             {"Subtitles by default", sub_langs[cfg.sub_lang]},
                             {"Display refresh (after restart)", refresh_names[cfg.refresh]},
                             {"Rotate with the badge", gfx_autorotate() ? "on" : "off"}};
        int       r       = ui_list("Settings", items, 4, &sel, NULL, "change", NULL);
        if (r != 'E') return;
        if (sel == 0) cfg.quality = (cfg.quality + 1) % 3;
        if (sel == 1) cfg.sub_lang = (cfg.sub_lang + 1) % 4;
        if (sel == 2) cfg.refresh = !cfg.refresh;
        if (sel == 3) gfx_set_autorotate(!gfx_autorotate());
        cfg_save();
    }
}

#ifdef MEDIACCC_AUTOTEST
// A test without keys (built with -DMEDIACCC_AUTOTEST): play the newest talk, seek, log what happens
static bool autotest_seeks = true;
#ifndef AUTOTEST_PROF_CORE
#define AUTOTEST_PROF_CORE -1
#define AUTOTEST_PROF_PHASE 2
#endif
static int autotest_prof_core = AUTOTEST_PROF_CORE;
void       prof_start(int core);
void       prof_stop(const char* name);
extern volatile int autotest_phase;
// CPU time per task since the previous call (needs CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS)
static void task_load(void) {
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    static struct { TaskHandle_t h; configRUN_TIME_COUNTER_TYPE t; } prev[40];
    static int                        nprev;
    static configRUN_TIME_COUNTER_TYPE prev_total;
    TaskStatus_t                      st[40];
    configRUN_TIME_COUNTER_TYPE       total;
    int                               n = uxTaskGetSystemState(st, 40, &total);
    configRUN_TIME_COUNTER_TYPE       dt = total - prev_total;
    char                              line[400];
    int                               o = 0;
    for (int i = 0; i < n && dt; i++) {
        configRUN_TIME_COUNTER_TYPE before = 0;
        for (int j = 0; j < nprev; j++)
            if (prev[j].h == st[i].xHandle) before = prev[j].t;
        unsigned pct = (unsigned)((st[i].ulRunTimeCounter - before) * 100 / dt);
        if (pct && o < (int)sizeof(line) - 40)
            o += snprintf(line + o, sizeof(line) - o, " %s/%d:%u", st[i].pcTaskName,
                          st[i].xCoreID == tskNO_AFFINITY ? -1 : (int)st[i].xCoreID, pct);
    }
    for (int i = 0; i < n; i++) prev[i].h = st[i].xHandle, prev[i].t = st[i].ulRunTimeCounter;
    nprev = n, prev_total = total;
    ESP_LOGI(TAG, "load (%% of one core):%s", o ? line : " -");
#endif
}

static void autotest_task(void* arg) {
    for (int i = 0; i < 70; i++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        float  fps;
        int    dropped, kbps;
        double buf;
        player_stats(&fps, &dropped, &kbps, &buf);
        ESP_LOGI(TAG, "autotest t=%.1f state %d fps %.1f dropped %d kbps %d buffered %.0f s, free PSRAM %u internal %u",
                 player_time(), player_state(), fps, dropped, kbps, buf,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        if (i % 5 == 4) task_load();
        ESP_LOGI(TAG, "mem: internal %u (largest %u), DMA %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
        static int prof_i = -1;  // 8 s of samples, from 3 s into phase 1
        if (autotest_prof_core >= 0 && autotest_phase == AUTOTEST_PROF_PHASE && prof_i < 0) prof_i = i + 3;
        if (autotest_prof_core >= 0 && i == prof_i) prof_start(autotest_prof_core);
        if (autotest_prof_core >= 0 && prof_i >= 0 && i == prof_i + 8) prof_stop("player");
        if (i == 15 && autotest_seeks) {
            ESP_LOGI(TAG, "autotest: seek +120 s");
            player_seek(player_time() + 120);
        }
        if (i == 25 && autotest_seeks) {
            ESP_LOGI(TAG, "autotest: seek -60 s");
            player_seek(player_time() - 60);
        }
    }
    ESP_LOGI(TAG, "autotest done");
    vTaskDelete(NULL);
}

void         bench_run(const char* path);
volatile int autotest_phase;
// #define AUTOTEST_BENCH
#ifndef AUTOTEST_VIDEO
#define AUTOTEST_VIDEO true
#endif
// Three phases of 15 s from the start of src: with the player screen drawn, without it, and without the picture
static void autotest_phases(const char* src, bool is_url) {
    static event_t e;
    recs_t         r = {0};
    snprintf(e.guid, sizeof(e.guid), "autotest");
    e.title = e.subtitle = e.persons = e.desc = e.conf = e.date = e.lang = e.url = e.thumb_url = e.timeline_url =
        e.thumbs_url = e.slug = "";
    e.title    = is_url ? "stream test" : "local test clip";
    e.duration = 55;
    autotest_seeks = false;
    xTaskCreatePinnedToCore(autotest_task, "autotest", 4096, NULL, 2, NULL, 0);
    busy("opening");
    gfx_video_rect(0, VID_Y, GFX_W, VID_H);
    player_set_quality(Q_ADAPTIVE);
    ESP_LOGI(TAG, "autotest source: %s", src);
    if (!player_start(src, is_url, AUTOTEST_VIDEO, 0)) ESP_LOGE(TAG, "autotest: %s", player_error());
    play_t* p = heap_caps_calloc(1, sizeof(play_t), MALLOC_CAP_SPIRAM);
    p->e = &e, p->r = r, p->sub_i = -1, p->local = !is_url;
    for (int i = 0; i < 450; i++) {
        autotest_phase = i / 150;
        if (i % 150 == 0) {
            player_set_quality(autotest_phase == 1 ? Q_STEADY : Q_ADAPTIVE);
            ESP_LOGI(TAG, "autotest phase %d: video mode %s", autotest_phase, autotest_phase == 1 ? "steady" : "adaptive");
            player_seek(0);
        }
        if (i % 5 == 0) {
            draw_player(p, player_time(), 0, false, NULL);
            gfx_present();
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    player_stop();
    gfx_video_rect(0, 0, 0, 0);
    free(p);
}

static void autotest(void) {
    struct stat st;
#ifndef MEDIACCC_AUTOTEST_STREAM
    if (stat(DL_ROOT "/test.mp4", &st) == 0) {
#ifdef AUTOTEST_BENCH
        bench_run(DL_ROOT "/test.mp4");  // the decoder alone
#endif
        autotest_phases(DL_ROOT "/test.mp4", false);
        return;
    }
#endif
    net_wait_connected(120000);
    event_t* ev;
    int      n = api_events(API_BASE "events/recent", &ev, false);
    ESP_LOGI(TAG, "autotest: %d recent talks", n);
    if (n <= 0) return;
    recs_t r;
    if (!api_recordings(ev[0].url, &r)) return;
    ESP_LOGI(TAG, "autotest: %s, %s, %d subs, video %s", ev[0].title, r.video.url, r.nsubs, r.video.lang);
    autotest_phases(r.video.url, true);
    (void)st;
}
#endif

// The app runs in its own task: on the ESP32-P4 before v3 the main task's stack has to come from the small part of
// the internal RAM that is free before the scheduler starts (the rest is the ROM's startup stack until then), and
// the H.264 decoder's hottest code lives in that part too. This task's stack comes from the rest.
static void app_task(void* arg);

void app_main(void) {
    if (xTaskCreatePinnedToCore(app_task, "app", 32768, NULL, uxTaskPriorityGet(NULL), NULL, 0) != pdPASS)
        ESP_LOGE(TAG, "no memory for the app task");
}

static void app_task(void* arg) {
    nvs_flash_init();  // the launcher keeps the WiFi networks in NVS: never erase it
    cfg_load();
    if (!gfx_init(cfg.refresh ? 40 : 0)) {
        bsp_device_restart_to_launcher();
        vTaskDelete(NULL);
    }
    ui_input_init();
    ui_theme_override = &ccc_theme;
    ui_status_text    = status_text;
    api_init();
    struct stat st;
    sd_ok = bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd") == ESP_OK && stat("/sd", &st) == 0;
    gfx_selftest();
    dl_init();
    net_start();
    busy("connecting");
    net_wait_connected(8000);
    ESP_LOGI(TAG, "free: internal %u, PSRAM %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
#ifdef MEDIACCC_AUTOTEST
    autotest();
#endif
    int sel = 0;
    for (;;) {
        ui_item_t items[] = {
            {"Recent talks", NULL}, {"Popular", NULL},          {"Conferences", NULL},
            {"Search", NULL},       {"Downloads", "offline"},   {"Settings", NULL},
        };
        int r = ui_list("media.ccc.de", items, 6, &sel, NULL, "open", NULL);
        if (r == -1) {
            if (dl_count_active()) {
                header("Quit");
                wrap(40, 240, GFX_W - 80, F_MID,
                     "A download is still running. Quit anyway? It goes on where it stopped when you download the talk "
                     "again.\nEnter: quit   Esc: stay",
                     C_FG, 0, 6, true);
                gfx_present();
                ukey_t k;
                while (!ui_get_key(&k, 60000)) {}
                if (!ui_is_enter(&k)) continue;
            }
            bsp_device_restart_to_launcher();
            vTaskDelete(NULL);
        }
        if (r != 'E') continue;
        switch (sel) {
            case 0: fetch_events("Recent", API_BASE "events/recent", false); break;
            case 1: fetch_events("Popular", API_BASE "events/popular", false); break;
            case 2: conferences_screen(); break;
            case 3: search_screen(); break;
            case 4: downloads_screen(); break;
            case 5: settings_screen(); break;
        }
    }
}

#ifdef MEDIACCC_AUTOTEST
// Autotest only: the internal heap just before the main task is made
#include "esp_private/startup_internal.h"
ESP_SYSTEM_INIT_FN(mediaccc_heap_report, SECONDARY, BIT(0), 999) {
    heap_caps_print_heap_info(MALLOC_CAP_INTERNAL);
    return ESP_OK;
}
#endif
