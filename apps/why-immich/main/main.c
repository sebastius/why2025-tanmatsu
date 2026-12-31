// Immich on the WHY2025 badge: browse the photos on your own Immich server (the timeline, albums, people,
// favourites, "on this day" and smart search) and look at them full screen, or as a slide show.
//
// Thumbnails (WebP by default, 250 pixels) come in a grid; the full-screen picture is Immich's preview (JPEG, about
// 1440 pixels), decoded by the P4's JPEG engine and scaled down onto the screen. Videos show their preview picture.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "bsp/device.h"
#include "bsp/input.h"
#include "bsp/storage.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gfx.h"
#include "immich.h"
#include "net.h"
#include "nvs_flash.h"
#include "pic.h"
#include "store.h"
#include "theme.h"
#include "ui.h"

static const char* TAG = "app";

settings_t settings;  // the shared UI's theme index (unused: our own theme below)

#define F_TINY  (fonts[0])  // 6x12
#define F_SMALL (fonts[1])  // 8x16
#define F_MID   (fonts[2])  // 12x24
extern const font_t* const fonts[];

// Immich's dark look: near black, its light blue as the accent
static const theme_t im_theme = {"Immich", 0x111214, 0xE6E6E6, 0xADCBFA, 0x26344F, 0xADCBFA, 0x8A9099,
                                 0x1B1C1F, 0xFFFFFF, 0xFF6B6B, {0}};
#define C_BG     0x111214
#define C_PANEL  0x1B1C1F
#define C_CELL   0x24262A
#define C_FG     0xE6E6E6
#define C_DIM    0x8A9099
#define C_ACCENT 0xADCBFA
#define C_WARN   0xFF6B6B

#define HEADER_H 40
#define FOOTER_H 32

// ---- drawing helpers ----

static const char* status_text(void) { return net_status(); }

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
        while (n > 0 && (buf[n] & 0xC0) == 0x80);
        buf[n] = 0;
        char tmp[260];
        snprintf(tmp, sizeof(tmp), "%s...", buf);
        if (gfx_text_width(f, tmp) <= max_w) {
            gfx_text(x, y, f, tmp, RGB(color), -1, max_w);
            return;
        }
    }
}

static void text_center(int cx, int y, const font_t* f, const char* s, uint32_t color, int max_w) {
    int w = gfx_text_width(f, s);
    if (w > max_w) w = max_w;
    text_fit(cx - w / 2, y, f, s, color, max_w);
}

static void header(const char* title) {
    gfx_fill(0, 0, GFX_W, GFX_H, RGB(C_BG));
    gfx_fill(0, 0, GFX_W, HEADER_H, RGB(C_PANEL));
    gfx_fill(0, HEADER_H - 2, GFX_W, 2, RGB(C_ACCENT));
    const char* s  = status_text();
    int         sw = gfx_text_width(F_SMALL, s);
    int         x  = 12;
    x += gfx_text(x, 8, F_MID, "immich", RGB(C_ACCENT), -1, 0);
    if (title && title[0]) {
        x += gfx_text(x, 8, F_MID, " > ", RGB(C_DIM), -1, 0);
        text_fit(x, 8, F_MID, title, C_FG, GFX_W - 24 - sw - x);
    }
    gfx_text(GFX_W - 12 - sw, 12, F_SMALL, s, RGB(C_DIM), -1, 0);
}

static void footer(const char* text) {
    int y = GFX_H - FOOTER_H;
    gfx_fill(0, y, GFX_W, FOOTER_H, RGB(C_PANEL));
    text_fit(12, y + 8, F_SMALL, text, C_DIM, GFX_W - 24);
}

static void busy(const char* title, const char* what) {
    header(title);
    text_center(GFX_W / 2, GFX_H / 2 - 12, F_MID, what, C_ACCENT, GFX_W - 40);
    gfx_present();
}

// ---- lists of things (photos, albums, people), loaded a page at a time ----

typedef enum { SRC_TIMELINE, SRC_FAVOURITES, SRC_ALBUM, SRC_PERSON, SRC_SEARCH, SRC_MEMORIES, SRC_ALBUMS, SRC_PEOPLE } src_t;

typedef struct {
    char      id[40];
    char      thumb[96];  // the API path of its thumbnail
    char      label[64];  // albums and people: the name
    char      sub[40];    // albums: the number of photos; photos: the date
    uint8_t   video;
    uint8_t   failed;     // the thumbnail did not load
    uint16_t* px;         // the thumbnail, cell sized (NULL: not loaded)
} item_t;

typedef struct {
    src_t   src;
    char    arg[160];  // album or person id, or the search text
    item_t* v;
    int     n, cap;
    int     page;   // the next page to ask for (1 = the first)
    bool    more;   // there are more pages
    int     error;  // the HTTP status of a failed load (0: none)
    int     cell_w, cell_h;  // the size of the cached thumbnails
} list_t;

static item_t* list_add(list_t* L) {
    if (L->n == L->cap) {
        int     ncap = L->cap ? L->cap * 2 : 128;
        item_t* nv   = heap_caps_realloc(L->v, ncap * sizeof(item_t), MALLOC_CAP_SPIRAM);
        if (!nv) return NULL;
        L->v   = nv;
        L->cap = ncap;
    }
    item_t* it = &L->v[L->n++];
    memset(it, 0, sizeof(*it));
    return it;
}

static void list_free(list_t* L) {
    for (int i = 0; i < L->n; i++) free(L->v[i].px);
    free(L->v);
    L->v = NULL;
    L->n = L->cap = 0;
}

static const char* const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                     "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

// "2019-07-14T15:32:10.000Z" -> "14 Jul 2019 15:32"
static void fmt_date(const char* iso, char* out, size_t len, bool with_time) {
    int y, mo, d, h = 0, mi = 0;
    if (!iso || sscanf(iso, "%d-%d-%dT%d:%d", &y, &mo, &d, &h, &mi) < 3 || mo < 1 || mo > 12) {
        snprintf(out, len, "%s", iso ? iso : "");
        return;
    }
    if (with_time) snprintf(out, len, "%d %s %d %02d:%02d", d, months[mo - 1], y, h, mi);
    else snprintf(out, len, "%d %s %d", d, months[mo - 1], y);
}

static const char* jstr(const cJSON* o, const char* key) {
    const cJSON* v = cJSON_GetObjectItem(o, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static void add_asset(list_t* L, const cJSON* a) {
    const char* id = jstr(a, "id");
    if (!id) return;
    item_t* it = list_add(L);
    if (!it) return;
    snprintf(it->id, sizeof(it->id), "%s", id);
    snprintf(it->thumb, sizeof(it->thumb), "/assets/%s/thumbnail?size=thumbnail", id);
    const char* t = jstr(a, "type");
    it->video     = t && strcmp(t, "VIDEO") == 0;
    const char* d = jstr(a, "localDateTime");
    if (!d) d = jstr(a, "fileCreatedAt");
    fmt_date(d, it->sub, sizeof(it->sub), true);
}

// Load the next page. false when it failed (L->error) or there was nothing more.
static bool list_more(list_t* L) {
    if (!L->more) return false;
    int    st = 0;
    cJSON* r  = NULL;
    int    before = L->n;
    char   path[256];
    switch (L->src) {
        case SRC_TIMELINE:
        case SRC_FAVOURITES:
        case SRC_ALBUM:
        case SRC_PERSON:
        case SRC_SEARCH: {
            cJSON* b = cJSON_CreateObject();
            cJSON_AddNumberToObject(b, "page", L->page);
            cJSON_AddNumberToObject(b, "size", 120);
            if (L->src == SRC_SEARCH) {
                cJSON_AddStringToObject(b, "query", L->arg);
            } else {
                cJSON_AddStringToObject(b, "order", "desc");
                if (L->src == SRC_TIMELINE) cJSON_AddStringToObject(b, "visibility", "timeline");
                if (L->src == SRC_FAVOURITES) cJSON_AddTrueToObject(b, "isFavorite");
                if (L->src == SRC_ALBUM || L->src == SRC_PERSON) {
                    cJSON* ids = cJSON_AddArrayToObject(b, L->src == SRC_ALBUM ? "albumIds" : "personIds");
                    cJSON_AddItemToArray(ids, cJSON_CreateString(L->arg));
                }
            }
            r = im_json("POST", L->src == SRC_SEARCH ? "/search/smart" : "/search/metadata", b, &st);
            cJSON_Delete(b);
            const cJSON* assets = cJSON_GetObjectItem(r, "assets");
            const cJSON* items  = cJSON_GetObjectItem(assets, "items");
            const cJSON* a;
            cJSON_ArrayForEach(a, items) add_asset(L, a);
            const cJSON* next = cJSON_GetObjectItem(assets, "nextPage");
            L->more           = r && (cJSON_IsString(next) || cJSON_IsNumber(next)) && cJSON_GetArraySize(items) > 0;
            break;
        }
        case SRC_MEMORIES: {
            // "on this day": today's memories, each a year with its photos
            time_t    now = time(NULL);
            struct tm tm;
            localtime_r(&now, &tm);
            if (tm.tm_year + 1900 >= 2025)
                snprintf(path, sizeof(path), "/memories?for=%04d-%02d-%02dT12:00:00.000Z", tm.tm_year + 1900,
                         tm.tm_mon + 1, tm.tm_mday);
            else snprintf(path, sizeof(path), "/memories");
            r = im_json("GET", path, NULL, &st);
            const cJSON* m;
            cJSON_ArrayForEach(m, r) {
                const cJSON* a;
                cJSON_ArrayForEach(a, cJSON_GetObjectItem(m, "assets")) add_asset(L, a);
            }
            L->more = false;
            break;
        }
        case SRC_ALBUMS: {
            r = im_json("GET", "/albums", NULL, &st);
            const cJSON* a;
            cJSON_ArrayForEach(a, r) {
                const char* id = jstr(a, "id");
                if (!id) continue;
                item_t* it = list_add(L);
                if (!it) break;
                snprintf(it->id, sizeof(it->id), "%s", id);
                const char* cover = jstr(a, "albumThumbnailAssetId");
                if (cover) snprintf(it->thumb, sizeof(it->thumb), "/assets/%s/thumbnail?size=thumbnail", cover);
                const char* name = jstr(a, "albumName");
                snprintf(it->label, sizeof(it->label), "%s", name && name[0] ? name : "(no name)");
                const cJSON* c = cJSON_GetObjectItem(a, "assetCount");
                snprintf(it->sub, sizeof(it->sub), "%d %s", cJSON_IsNumber(c) ? c->valueint : 0,
                         cJSON_IsNumber(c) && c->valueint == 1 ? "item" : "items");
            }
            L->more = false;
            break;
        }
        case SRC_PEOPLE: {
            snprintf(path, sizeof(path), "/people?page=%d&size=100&withHidden=false", L->page);
            r = im_json("GET", path, NULL, &st);
            const cJSON* p;
            cJSON_ArrayForEach(p, cJSON_GetObjectItem(r, "people")) {
                const char* id = jstr(p, "id");
                if (!id) continue;
                item_t* it = list_add(L);
                if (!it) break;
                snprintf(it->id, sizeof(it->id), "%s", id);
                snprintf(it->thumb, sizeof(it->thumb), "/people/%s/thumbnail", id);
                const char* name = jstr(p, "name");
                snprintf(it->label, sizeof(it->label), "%s", name && name[0] ? name : "");
            }
            L->more = cJSON_IsTrue(cJSON_GetObjectItem(r, "hasNextPage"));
            break;
        }
    }
    if (!r) {
        L->error = st ? st : -1;
        L->more  = false;
    }
    cJSON_Delete(r);
    L->page++;
    ESP_LOGI(TAG, "list %d: %d items (+%d), more %d", L->src, L->n, L->n - before, L->more);
    return L->n > before;
}

// ---- a thumbnail ----

static bool load_thumb(list_t* L, item_t* it) {
    if (!it->thumb[0]) {
        it->failed = 1;
        return false;
    }
    char*   data = NULL;
    size_t  len  = 0;
    int64_t t0   = esp_timer_get_time();
    int     st   = im_request("GET", it->thumb, NULL, &data, &len, 4 << 20, NULL, 0);
    int64_t t1   = esp_timer_get_time();
    picture_t p;
    bool      ok = st == 200 && data && pic_decode((uint8_t*)data, len, &p);
    free(data);
    ESP_LOGI(TAG, "thumb %u bytes %dx%d: get %d ms, decode %d ms", (unsigned)len, ok ? p.w : 0, ok ? p.h : 0,
             (int)((t1 - t0) / 1000), (int)((esp_timer_get_time() - t1) / 1000));
    if (!ok) {
        ESP_LOGW(TAG, "thumbnail %s: HTTP %d", it->thumb, st);
        it->failed = 1;
        return false;
    }
    it->px = heap_caps_malloc((size_t)L->cell_w * L->cell_h * 2, MALLOC_CAP_SPIRAM);
    if (it->px) pic_render_fill(&p, it->px, L->cell_w, L->cell_h);
    picture_free(&p);
    return it->px != NULL;
}

static void blit_cell(const uint16_t* px, int x, int y, int w, int h) {
    for (int j = 0; j < h; j++) {
        int yy = y + j;
        if (yy < 0 || yy >= GFX_H) continue;
        memcpy(gfx_canvas + (size_t)yy * GFX_W + x, px + (size_t)j * w, w * 2);
    }
}

// A small play triangle in the corner of a video's thumbnail
static void video_mark(int x, int y) {
    gfx_fill(x, y, 26, 22, RGB(0x000000));
    for (int j = 0; j < 12; j++) {
        int w = j < 6 ? j + 1 : 12 - j;
        gfx_fill(x + 9, y + 5 + j, w, 1, RGB(0xFFFFFF));
    }
}

// ---- the full-screen picture ----

static picture_t view_pic;
static char      view_id[40];

static bool load_preview(const char* id) {
    if (view_pic.px && strcmp(view_id, id) == 0) return true;
    picture_free(&view_pic);
    view_id[0] = 0;
    char path[96];
    snprintf(path, sizeof(path), "/assets/%s/thumbnail?size=preview", id);
    char*   data = NULL;
    size_t  len  = 0;
    int64_t t0   = esp_timer_get_time();
    int     st   = im_request("GET", path, NULL, &data, &len, 12 << 20, NULL, 0);
    int64_t t1   = esp_timer_get_time();
    bool    ok   = st == 200 && data && pic_decode((uint8_t*)data, len, &view_pic);
    ESP_LOGI(TAG, "preview %u bytes %dx%d: get %d ms, decode %d ms", (unsigned)len, ok ? view_pic.w : 0,
             ok ? view_pic.h : 0, (int)((t1 - t0) / 1000), (int)((esp_timer_get_time() - t1) / 1000));
    if (!ok) ESP_LOGW(TAG, "preview %s: HTTP %d, %u bytes", id, st, (unsigned)len);
    free(data);
    if (ok) snprintf(view_id, sizeof(view_id), "%s", id);
    return ok;
}

// The details of a photo, as lines of text
static void asset_info(const char* id, char* out, size_t len) {
    char path[64];
    snprintf(path, sizeof(path), "/assets/%s", id);
    int    st;
    cJSON* a = im_json("GET", path, NULL, &st);
    if (!a) {
        snprintf(out, len, "%s", im_status_text(st));
        return;
    }
    size_t       n = 0;
    const cJSON* e = cJSON_GetObjectItem(a, "exifInfo");
    char         d[48];
    const char*  when = jstr(a, "localDateTime");
    fmt_date(when, d, sizeof(d), true);
    n += snprintf(out + n, len - n, "%s\n", d);
    const char* fn = jstr(a, "originalFileName");
    if (fn) n += snprintf(out + n, len - n, "%s\n", fn);
    const char *city = jstr(e, "city"), *country = jstr(e, "country");
    if (city || country)
        n += snprintf(out + n, len - n, "%s%s%s\n", city ? city : "", city && country ? ", " : "", country ? country : "");
    const char *make = jstr(e, "make"), *model = jstr(e, "model");
    if (make || model) n += snprintf(out + n, len - n, "%s %s\n", make ? make : "", model ? model : "");
    const cJSON *fnum = cJSON_GetObjectItem(e, "fNumber"), *iso = cJSON_GetObjectItem(e, "iso"),
                *focal = cJSON_GetObjectItem(e, "focalLength");
    const char* exp = jstr(e, "exposureTime");
    if (cJSON_IsNumber(fnum) || exp || cJSON_IsNumber(iso)) {
        if (cJSON_IsNumber(fnum)) n += snprintf(out + n, len - n, "f/%.1f  ", fnum->valuedouble);
        if (exp) n += snprintf(out + n, len - n, "%s s  ", exp);
        if (cJSON_IsNumber(focal)) n += snprintf(out + n, len - n, "%.0f mm  ", focal->valuedouble);
        if (cJSON_IsNumber(iso)) n += snprintf(out + n, len - n, "ISO %d", iso->valueint);
        n += snprintf(out + n, len - n, "\n");
    }
    const cJSON *ew = cJSON_GetObjectItem(e, "exifImageWidth"), *eh = cJSON_GetObjectItem(e, "exifImageHeight");
    if (cJSON_IsNumber(ew) && cJSON_IsNumber(eh))
        n += snprintf(out + n, len - n, "%d x %d\n", ew->valueint, eh->valueint);
    const cJSON* p;
    int          people = 0;
    cJSON_ArrayForEach(p, cJSON_GetObjectItem(a, "people")) {
        const char* name = jstr(p, "name");
        if (!name || !name[0]) continue;
        n += snprintf(out + n, len - n, "%s%s", people++ ? ", " : "", name);
        if (n >= len - 1) break;
    }
    if (people && n < len - 1) n += snprintf(out + n, len - n, "\n");
    const char* desc = jstr(e, "description");
    if (desc && desc[0] && n < len - 1) snprintf(out + n, len - n, "%s\n", desc);
    cJSON_Delete(a);
}

static void viewer(list_t* L, int* index) {
    bool    info = false, show = false;
    char    info_text[768];
    int     info_for = -1;
    int64_t next_slide = 0;
    for (;;) {
        int     i  = *index;
        item_t* it = &L->v[i];
        bool    ok = view_pic.px && strcmp(view_id, it->id) == 0;
        if (!ok) {
            // keep the last picture while the next one loads, with a note
            gfx_fill(0, GFX_H - 28, GFX_W, 28, RGB(0x000000));
            text_center(GFX_W / 2, GFX_H - 24, F_SMALL, "loading...", C_DIM, GFX_W);
            gfx_present();
            ok = load_preview(it->id);
        }
        gfx_fill(0, 0, GFX_W, GFX_H, RGB(0x000000));
        int64_t td = esp_timer_get_time();
        if (ok) pic_draw_fit(&view_pic, 0, 0, GFX_W, GFX_H);
        else text_center(GFX_W / 2, GFX_H / 2 - 12, F_MID, "This picture did not load.", C_WARN, GFX_W - 40);
        ESP_LOGI(TAG, "view %d: scaled in %d ms", i, (int)((esp_timer_get_time() - td) / 1000));
        if (it->video) {
            video_mark(12, 12);
            gfx_text(44, 15, F_SMALL, "video (shows its picture)", RGB(0xFFFFFF), 0x000000, 0);
        }
        if (info) {
            if (info_for != i) {
                asset_info(it->id, info_text, sizeof(info_text));
                info_for = i;
            }
            int lines = 1;
            for (const char* c = info_text; *c; c++) lines += *c == '\n';
            int h = lines * 22 + 16, y = GFX_H - h;
            gfx_fill(0, y, GFX_W, h, RGB(0x000000));
            char        line[200];
            const char* c  = info_text;
            int         ly = y + 8;
            while (*c) {
                const char* e = strchr(c, '\n');
                int         n = e ? e - c : (int)strlen(c);
                if (n > (int)sizeof(line) - 1) n = sizeof(line) - 1;
                memcpy(line, c, n);
                line[n] = 0;
                text_fit(16, ly, F_SMALL, line, ly == y + 8 ? C_ACCENT : C_FG, GFX_W - 32);
                ly += 22;
                c += n + (e ? 1 : 0);
                if (!e) break;
            }
            char pos[32];
            snprintf(pos, sizeof(pos), "%d / %d%s", i + 1, L->n, L->more ? "+" : "");
            gfx_text(GFX_W - 16 - gfx_text_width(F_SMALL, pos), y + 8, F_SMALL, pos, RGB(C_DIM), -1, 0);
        }
        if (show) {
            gfx_fill(GFX_W - 60, 8, 52, 22, RGB(0x000000));
            gfx_text(GFX_W - 56, 11, F_SMALL, "show", RGB(C_ACCENT), -1, 0);
        }
        gfx_present();

        // the next picture of a slide show: wait for its time, or a key
        if (show && next_slide == 0) next_slide = esp_timer_get_time() + 6 * 1000000LL;
        ukey_t k;
        int    wait = show ? (int)((next_slide - esp_timer_get_time()) / 1000) : 600000;
        if (wait < 0) wait = 0;
        bool got = ui_get_key(&k, wait);
        int  step = 0;
        if (!got) {
            if (!show) continue;
            step       = 1;
            next_slide = 0;
        } else if (ui_is_back(&k)) {
            return;
        } else if (k.type == UK_NAV && (k.nav == BSP_INPUT_NAVIGATION_KEY_RIGHT || k.nav == BSP_INPUT_NAVIGATION_KEY_DOWN)) {
            step = 1;
        } else if (k.type == UK_NAV && (k.nav == BSP_INPUT_NAVIGATION_KEY_LEFT || k.nav == BSP_INPUT_NAVIGATION_KEY_UP)) {
            step = -1;
        } else if (ui_is_enter(&k) || (k.type == UK_CHAR && (k.cp == 'i' || k.cp == 'I'))) {
            info = !info;
        } else if (k.type == UK_CHAR && (k.cp == 's' || k.cp == 'S' || k.cp == ' ')) {
            show       = !show;
            next_slide = 0;
        }
        if (step) {
            next_slide = 0;
            int ni     = i + step;
            if (ni >= L->n && L->more) list_more(L);
            if (ni >= L->n) ni = show ? 0 : L->n - 1;  // a slide show starts again
            if (ni < 0) ni = 0;
            *index = ni;
        }
    }
}

// ---- the grid ----

typedef enum { GRID_BACK, GRID_OPEN } grid_result_t;

// A grid of thumbnails. labels: albums and people (a name under each). Enter on a photo opens the viewer here;
// on an album or a person it returns GRID_OPEN with *sel.
static grid_result_t grid(const char* title, list_t* L, bool labels, int* sel_io) {
    const int gap   = 4;
    // the badge (720 x 720): 5 x 4 photos, 4 x 3 albums or people; the Tanmatsu (800 x 480): 6 x 3 and 6 x 2
    const int cols  = GFX_H < 600 ? 6 : labels ? 4 : 5;
    const int cw    = (GFX_W - gap * (cols + 1)) / cols;
    const int ch    = labels ? cw : cw;
    const int lab_h = labels ? 40 : 0;
    const int area  = GFX_H - HEADER_H - FOOTER_H;
    const int rows  = area / (ch + lab_h + gap) > 0 ? area / (ch + lab_h + gap) : 1;
    const int x0    = (GFX_W - (cols * cw + (cols - 1) * gap)) / 2;
    const int y0    = HEADER_H + gap;
    L->cell_w = cw;
    L->cell_h = ch;

    if (L->n == 0) {
        busy(title, "loading...");
        list_more(L);
    }
    if (L->n == 0) {
        header(title);
        const char* t = L->error ? im_status_text(L->error) : "Nothing here.";
        text_center(GFX_W / 2, GFX_H / 2 - 12, F_MID, t, L->error ? C_WARN : C_DIM, GFX_W - 40);
        footer("any key: back");
        gfx_present();
        ukey_t k;
        while (!ui_get_key(&k, 600000)) {}
        return GRID_BACK;
    }
    int sel = *sel_io < L->n ? *sel_io : 0;
    int top = 0;  // the first row shown
    for (;;) {
        int row = sel / cols;
        if (row < top) top = row;
        if (row >= top + rows) top = row - rows + 1;
        int first = top * cols, last = first + rows * cols;  // shown: [first, last)
        // more items when the grid nears the end of what is loaded
        if (last + cols * rows > L->n && L->more) {
            list_more(L);
            continue;
        }
        // forget thumbnails far from what is shown
        for (int i = 0; i < L->n; i++) {
            if (L->v[i].px && (i < first - 3 * rows * cols || i >= last + 3 * rows * cols)) {
                free(L->v[i].px);
                L->v[i].px = NULL;
            }
        }
        header(title);
        for (int i = first; i < last && i < L->n; i++) {
            item_t* it = &L->v[i];
            int     c = (i - first) % cols, r = (i - first) / cols;
            int     x = x0 + c * (cw + gap), y = y0 + r * (ch + lab_h + gap);
            if (i == sel) gfx_fill(x - 3, y - 3, cw + 6, ch + lab_h + 6, RGB(C_ACCENT));
            if (it->px) blit_cell(it->px, x, y, cw, ch);
            else gfx_fill(x, y, cw, ch, RGB(it->failed ? 0x3A2020 : C_CELL));
            if (it->video) video_mark(x + 4, y + 4);
            if (labels) {
                gfx_fill(x, y + ch, cw, lab_h, RGB(i == sel ? 0x26344F : C_BG));
                text_center(x + cw / 2, y + ch + 2, F_SMALL, it->label, C_FG, cw - 8);
                if (it->sub[0]) text_center(x + cw / 2, y + ch + 21, F_TINY, it->sub, C_DIM, cw - 8);
            }
        }
        char foot[160];
        if (labels) snprintf(foot, sizeof(foot), "%d / %d%s   Enter: open   Esc: back", sel + 1, L->n, L->more ? "+" : "");
        else snprintf(foot, sizeof(foot), "%s%s   %d / %d%s   Enter: view", L->v[sel].sub, L->v[sel].video ? "  (video)" : "",
                      sel + 1, L->n, L->more ? "+" : "");
        footer(foot);
        gfx_present();

        // load the missing thumbnails one by one, but a key comes first
        int missing = -1;
        for (int i = first; i < last && i < L->n; i++) {
            if (!L->v[i].px && !L->v[i].failed && L->v[i].thumb[0]) {
                missing = i;
                break;
            }
        }
        ukey_t k;
        if (!ui_get_key(&k, missing >= 0 ? 0 : 600000)) {
            if (missing >= 0) load_thumb(L, &L->v[missing]);
            continue;
        }
        if (ui_is_back(&k)) {
            *sel_io = sel;
            return GRID_BACK;
        }
        if (ui_is_enter(&k)) {
            *sel_io = sel;
            if (labels) return GRID_OPEN;
            viewer(L, &sel);
            continue;
        }
        if (k.type != UK_NAV) continue;
        switch (k.nav) {
            case BSP_INPUT_NAVIGATION_KEY_LEFT: sel--; break;
            case BSP_INPUT_NAVIGATION_KEY_RIGHT: sel++; break;
            case BSP_INPUT_NAVIGATION_KEY_UP: sel -= cols; break;
            case BSP_INPUT_NAVIGATION_KEY_DOWN: sel += cols; break;
            case BSP_INPUT_NAVIGATION_KEY_PGUP: sel -= cols * rows; break;
            case BSP_INPUT_NAVIGATION_KEY_PGDN: sel += cols * rows; break;
            case BSP_INPUT_NAVIGATION_KEY_HOME: sel = 0; break;
            case BSP_INPUT_NAVIGATION_KEY_END: sel = L->n - 1; break;
            default: break;
        }
        if (sel < 0) sel = 0;
        if (sel >= L->n) sel = L->n - 1;
    }
}

static void photos(const char* title, src_t src, const char* arg) {
    list_t L = {.src = src, .page = 1, .more = true};
    snprintf(L.arg, sizeof(L.arg), "%s", arg ? arg : "");
    int sel = 0;
    grid(title, &L, false, &sel);
    list_free(&L);
}

// Albums or people: a grid of them, Enter shows the photos of one
static void collections(const char* title, src_t src) {
    list_t L   = {.src = src, .page = 1, .more = true};
    int    sel = 0;
    while (grid(title, &L, true, &sel) == GRID_OPEN) {
        item_t* it = &L.v[sel];
        char    t[96];
        snprintf(t, sizeof(t), "%s", it->label[0] ? it->label : "(no name)");
        photos(t, src == SRC_ALBUMS ? SRC_ALBUM : SRC_PERSON, it->id);
    }
    list_free(&L);
}

// ---- the account ----

// /sd/immich/account.txt, when there: "server=...", "key=..." lines (a long API key is easier to paste on a PC)
static bool import_account_file(void) {
    FILE* f = fopen("/sd/immich/account.txt", "r");
    if (!f) return false;
    char line[256], server[160] = "", key[128] = "";
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char* v                     = strchr(line, '=');
        if (!v || line[0] == '#') continue;
        *v++ = 0;
        while (*v == ' ') v++;
        if (strcmp(line, "server") == 0) snprintf(server, sizeof(server), "%s", v);
        if (strcmp(line, "key") == 0) snprintf(key, sizeof(key), "%s", v);
    }
    fclose(f);
    if (!server[0] || !key[0]) return false;
    char old_server[sizeof(im_account.server)];
    snprintf(old_server, sizeof(old_server), "%s", im_account.server);
    im_set_server(server);
    if (strcmp(old_server, im_account.server) == 0 && strcmp(im_account.key, key) == 0) return false;
    snprintf(im_account.key, sizeof(im_account.key), "%s", key);
    im_account.token[0] = 0;
    im_save();
    ESP_LOGI(TAG, "account from /sd/immich/account.txt: %s", im_account.server);
    return true;
}

static bool account_setup(void) {
    char buf[160];
    snprintf(buf, sizeof(buf), "%s", im_account.server);
    if (!ui_input("Immich server", "The address of your Immich server, e.g. 192.168.1.10:2283 or https://photos.example.org",
                  buf, sizeof(buf), false))
        return false;
    im_set_server(buf);
    int       how = 0;
    ui_item_t items[] = {{"API key", "made in Immich: Account settings, API keys"},
                         {"E-mail and password", "logs in, keeps only the session"}};
    if (ui_list("Log in with", items, 2, &how, NULL, "choose", NULL) != 'E') return false;
    const char* err = NULL;
    if (how == 0) {
        char key[128] = "";
        if (!ui_input("API key", "The API key (permissions: user.read, asset.read, asset.view, album.read, person.read, memory.read)",
                      key, sizeof(key), false))
            return false;
        snprintf(im_account.key, sizeof(im_account.key), "%s", key);
        im_account.token[0] = 0;
    } else {
        char email[96], pw[96] = "";
        snprintf(email, sizeof(email), "%s", im_account.email);
        if (!ui_input("Log in", "E-mail address", email, sizeof(email), false)) return false;
        if (!ui_input("Log in", "Password", pw, sizeof(pw), true)) return false;
        busy("Log in", "logging in...");
        err = im_login(email, pw);
        memset(pw, 0, sizeof(pw));
        if (!err) im_account.key[0] = 0;
    }
    char name[64] = "";
    if (!err) {
        busy("Log in", "checking...");
        err = im_check(name, sizeof(name));
    }
    if (err) {
        ui_message("Log in", err);
        im_load();  // what worked before, if anything
        return false;
    }
    im_save();
    char hello[128];
    snprintf(hello, sizeof(hello), "Logged in as %s.", name);
    ui_message("Immich", hello);
    return true;
}

static void settings_screen(void) {
    int sel = 0;
    for (;;) {
        char who[200];
        snprintf(who, sizeof(who), "%s", im_account.server[0] ? im_account.server : "not set");
        ui_item_t items[] = {
            {"Server and login", who},
            {"Log out", im_account.key[0] ? "forget the API key" : "forget the session"},
            {"Rotate with the badge", gfx_autorotate() ? "on" : "off"},
        };
        // the Tanmatsu's picture does not turn with it: no rotation line there
        int r = ui_list("Settings", items, CC_TANMATSU ? 2 : 3, &sel, NULL, "change", NULL);
        if (r == -1) return;
        if (r != 'E') continue;
        if (sel == 0) account_setup();
        if (sel == 1 && ui_confirm("Log out", "Forget the API key or the session on this badge?")) {
            im_account.key[0] = im_account.token[0] = 0;
            im_save();
        }
        if (sel == 2) gfx_set_autorotate(!gfx_autorotate());
    }
}

static void search_screen(void) {
    static char q[128];
    if (!ui_input("Search", "What is in the photo? (smart search, e.g. \"dog on the beach\")", q, sizeof(q), false) || !q[0])
        return;
    char t[150];
    snprintf(t, sizeof(t), "\"%s\"", q);
    photos(t, SRC_SEARCH, q);
}

#ifdef IMMICH_AUTOTEST
// Autotest: keys into the BSP's queue, as if someone pressed them
static void key_nav(bsp_input_navigation_key_t key, int wait_ms) {
    QueueHandle_t q = NULL;
    bsp_input_get_queue(&q);
    bsp_input_event_t e = {.type = INPUT_EVENT_TYPE_NAVIGATION, .args_navigation = {.key = key, .state = true}};
    xQueueSend(q, &e, portMAX_DELAY);
    e.args_navigation.state = false;
    xQueueSend(q, &e, portMAX_DELAY);
    vTaskDelay(pdMS_TO_TICKS(wait_ms));
}
static void key_text(const char* s, int wait_ms) {
    QueueHandle_t q = NULL;
    bsp_input_get_queue(&q);
    for (; *s; s++) {
        bsp_input_event_t e = {.type = INPUT_EVENT_TYPE_KEYBOARD, .args_keyboard = {.ascii = *s}};
        e.args_keyboard.utf8[0] = *s;
        xQueueSend(q, &e, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    vTaskDelay(pdMS_TO_TICKS(wait_ms));
}
#define ENTER BSP_INPUT_NAVIGATION_KEY_RETURN
#define ESC   BSP_INPUT_NAVIGATION_KEY_ESC
#define DOWN  BSP_INPUT_NAVIGATION_KEY_DOWN
#define RIGHT BSP_INPUT_NAVIGATION_KEY_RIGHT
static void autotest_task(void* arg) {
    vTaskDelay(pdMS_TO_TICKS(15000));
    ESP_LOGI("autotest", "photos");
    key_nav(ENTER, 15000);
    key_nav(BSP_INPUT_NAVIGATION_KEY_PGDN, 12000);
    key_nav(RIGHT, 300);
    ESP_LOGI("autotest", "viewer");
    key_nav(ENTER, 5000);
    key_text("i", 3000);
    key_nav(RIGHT, 5000);
    key_nav(RIGHT, 5000);
    key_text("s", 15000);
    key_nav(ESC, 500);
    key_nav(ESC, 1000);
    ESP_LOGI("autotest", "albums");
    key_nav(DOWN, 300);
    key_nav(ENTER, 6000);
    key_nav(RIGHT, 300);
    key_nav(ENTER, 10000);
    key_nav(ESC, 500);
    key_nav(ESC, 1000);
    ESP_LOGI("autotest", "people");
    key_nav(DOWN, 300);
    key_nav(ENTER, 8000);
    key_nav(ENTER, 10000);
    key_nav(ESC, 500);
    key_nav(ESC, 1000);
    ESP_LOGI("autotest", "favourites");
    key_nav(DOWN, 300);
    key_nav(ENTER, 8000);
    key_nav(ESC, 1000);
    ESP_LOGI("autotest", "memories");
    key_nav(DOWN, 300);
    key_nav(ENTER, 6000);
    key_nav(ESC, 1000);
    ESP_LOGI("autotest", "search");
    key_nav(DOWN, 300);
    key_nav(ENTER, 1000);
    key_text("dog", 300);
    key_nav(ENTER, 10000);
    key_nav(ESC, 1000);
    ESP_LOGI("autotest", "done: PSRAM %u free", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    vTaskDelete(NULL);
}
#endif

static void app_task(void* arg);

void app_main(void) {
    if (xTaskCreatePinnedToCore(app_task, "app", 32768, NULL, uxTaskPriorityGet(NULL), NULL, 0) != pdPASS)
        ESP_LOGE(TAG, "no memory for the app task");
}

static void app_task(void* arg) {
    nvs_flash_init();  // the launcher keeps the WiFi networks in NVS: never erase it
    if (!gfx_init(0)) {
        bsp_device_restart_to_launcher();
        vTaskDelete(NULL);
    }
    ui_input_init();
    ui_theme_override = &im_theme;
    ui_status_text    = status_text;
    im_load();
    struct stat st;
    if (bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd") == ESP_OK && stat("/sd", &st) == 0) import_account_file();
    net_start();
    busy(NULL, "connecting to WiFi...");
    net_wait_connected(10000);
    if (!im_configured()) account_setup();
    ESP_LOGI(TAG, "server %s, free: internal %u, PSRAM %u", im_account.server,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
#ifdef IMMICH_AUTOTEST
    xTaskCreatePinnedToCore(autotest_task, "autotest", 4096, NULL, 3, NULL, 1);
#endif
    int sel = 0;
    for (;;) {
        ui_item_t items[] = {
            {"Photos", "the timeline, newest first"},
            {"Albums", NULL},
            {"People", NULL},
            {"Favourites", NULL},
            {"On this day", "memories"},
            {"Search", "smart search"},
            {"Settings", NULL},
        };
        int r = ui_list("Immich", items, 7, &sel, NULL, "open", NULL);
        if (r == -1) {
            bsp_device_restart_to_launcher();
            vTaskDelete(NULL);
        }
        if (r != 'E') continue;
        if (sel != 6 && !im_configured()) {
            if (!account_setup()) continue;
        }
        switch (sel) {
            case 0: photos("Photos", SRC_TIMELINE, NULL); break;
            case 1: collections("Albums", SRC_ALBUMS); break;
            case 2: collections("People", SRC_PEOPLE); break;
            case 3: photos("Favourites", SRC_FAVOURITES, NULL); break;
            case 4: photos("On this day", SRC_MEMORIES, NULL); break;
            case 5: search_screen(); break;
            case 6: settings_screen(); break;
        }
        picture_free(&view_pic);
        view_id[0] = 0;
    }
}
