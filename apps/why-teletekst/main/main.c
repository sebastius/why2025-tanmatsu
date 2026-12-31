// Teletekst: NOS Teletekst on the WHY2025 badge, from the JSON feed that the NOS website uses
// (https://teletekst-data.nos.nl/json/<page>, for example 100 or 100-2 for a subpage).
//
// A page is 40 x 25 cells of HTML: <span class="yellow bg-blue"> for the colours, <a href="#101"> for links, and
// the block graphics as the codepoints U+F020..U+F07F (the teletext mosaic characters 0x20..0x7F). The app draws it
// in cells of 18 x 24 pixels: 720 x 600, with a bar above (page number, WiFi) and the four coloured fastext keys below.
//
// Keys: digits choose a page, left/right the previous/next page, up/down the subpages, Tab the next link and Enter
// follows it, the four symbol keys are the fastext keys, R loads the page again, S the settings (rotate with the
// badge), Esc goes back to the launcher.
//
// A background task keeps every page in a cache (PSRAM, about 460 pages and subpages, 8 KB each): first the pages
// around the one on screen, then the rest, over one kept-alive HTTPS connection. The page on screen is refreshed
// every minute, all pages every fifteen minutes. The cache is saved to /sd/teletekst/cache.bin, so the next start
// shows the pages at once, also before WiFi is up.
#include <ctype.h>
#include <sys/stat.h>
#include "bsp/storage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/device.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "gfx.h"
#include "net.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "store.h"
#include "theme.h"
#include "ui.h"

#define URL_BASE   "https://teletekst-data.nos.nl/json/"
#define COLS       40
#define ROWS       25
#if CC_TANMATSU  // 800 x 480: cells of 15 x 18, the shape of a teletext page on a 4:3 TV (600 x 450),
                 // with the page number, the state and the coloured keys in a column on the right
#define CELL_W 15
#define CELL_H 18
#define TOP_H  15
#define SIDE_X (8 + COLS * CELL_W + 14)
#else
#define CELL_W 18
#define CELL_H 24
#define TOP_H  48
#endif
#if CC_TANMATSU
#define PAGE_X 8
#else
#define PAGE_X ((GFX_W - COLS * CELL_W) / 2)  // the page centred, black at the sides
#endif
#define PAGE_Y     TOP_H
#define FOOT_Y     (PAGE_Y + ROWS * CELL_H)
#define MAX_BODY   (128 * 1024)
#define REFRESH_US (60LL * 1000000)       // the page on screen
#define RECRAWL_US (15 * 60LL * 1000000)  // all pages
#define CACHE_DIR  "/sd/teletekst"
#define CACHE_FILE CACHE_DIR "/cache.bin"

static const char* TAG = "teletekst";
settings_t          settings;

// Teletext colours
enum { C_BLACK, C_RED, C_GREEN, C_YELLOW, C_BLUE, C_MAGENTA, C_CYAN, C_WHITE };
static const uint32_t palette[8] = {0x000000, 0xFF0000, 0x00FF00, 0xFFFF00, 0x0000FF, 0xFF00FF, 0x00FFFF, 0xFFFFFF};
static const char* const color_names[8] = {"black", "red", "green", "yellow", "blue", "magenta", "cyan", "white"};

typedef struct {
    uint32_t cp;      // text codepoint, or 0xF020..0xF07F for a mosaic
    uint8_t  fg, bg;  // palette index
    uint16_t link;    // page number of a link, 0 for none
} cell_t;

typedef struct {
    char   id[12];  // "100" or "100-2"
    cell_t cells[ROWS][COLS];
    char   prev[12], next[12], prev_sub[12], next_sub[12];
    struct {
        char title[24];
        char page[12];
    } fast[4];
    int fast_count;
} page_t;

static page_t* page;      // the page on screen
static page_t* incoming;  // the page being loaded
static char    entry[4];  // digits typed so far
static int     link_sel = -1;  // index of the highlighted link (in reading order), -1 for none
static char    message[64];    // shown in the top bar instead of the WiFi state, e.g. "Pagina 300 bestaat niet"

static const char* status_text(void) { return net_status(); }

// ---- fetching: one HTTPS connection, kept alive (a new TLS handshake costs about a second) ----

typedef struct {
    char*  data;
    size_t len;
} body_t;

static esp_http_client_handle_t client;
static body_t                   body;

static esp_err_t on_http_event(esp_http_client_event_t* e) {
    if (e->event_id == HTTP_EVENT_ON_DATA && body.len + e->data_len <= MAX_BODY) {
        memcpy(body.data + body.len, e->data, e->data_len);
        body.len += e->data_len;
    }
    return ESP_OK;
}

// HTTP status, or -1 when there was no connection. The answer is in body (NUL terminated).
static int http_get(const char* url) {
    if (!body.data) body.data = heap_caps_malloc(MAX_BODY + 1, MALLOC_CAP_SPIRAM);
    if (!body.data) return -1;
    body.len = 0;
    if (!client) {
        esp_http_client_config_t cfg = {
            .url               = url,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .timeout_ms        = 4000,  // a page is a few KB: a stall is better retried than waited out
            .buffer_size       = 4096,
            .user_agent        = "why2025-teletekst",
            .event_handler     = on_http_event,
            .keep_alive_enable = true,
        };
        client = esp_http_client_init(&cfg);
        if (!client) return -1;
    } else {
        esp_http_client_set_url(client, url);
    }
    if (esp_http_client_perform(client) != ESP_OK) {
        esp_http_client_cleanup(client);  // start over with a new connection next time
        client = NULL;
        return -1;
    }
    body.data[body.len] = 0;
    return esp_http_client_get_status_code(client);
}

// ---- parsing the page's HTML ----

static int color_index(const char* name, size_t len) {
    for (int i = 0; i < 8; i++) {
        if (strlen(color_names[i]) == len && strncmp(color_names[i], name, len) == 0) return i;
    }
    return -1;
}

typedef struct {
    uint8_t  fg, bg;
    uint16_t link;
} style_t;

// Apply the attributes of a tag (<span class="..."> or <a class="..." href="#101">) to a style.
static void apply_tag(const char* tag, const char* end, style_t* s) {
    const char* cls = strstr(tag, "class=\"");
    if (cls && cls < end) {
        cls += 7;
        const char* q = memchr(cls, '"', end - cls);
        if (q) {
            for (const char* w = cls; w < q;) {
                while (w < q && *w == ' ') w++;
                const char* e = w;
                while (e < q && *e != ' ') e++;
                if (e - w > 3 && strncmp(w, "bg-", 3) == 0) {
                    int c = color_index(w + 3, e - w - 3);
                    if (c >= 0) s->bg = c;
                } else {
                    int c = color_index(w, e - w);
                    if (c >= 0) s->fg = c;
                }
                w = e;
            }
        }
    }
    const char* href = strstr(tag, "href=\"#");
    if (href && href < end) s->link = (uint16_t)atoi(href + 7);
}

static uint32_t named_entity(const char* name, size_t len) {
    static const struct {
        const char* name;
        uint32_t    cp;
    } table[] = {
        {"amp", '&'},      {"lt", '<'},       {"gt", '>'},       {"quot", '"'},     {"apos", '\''},
        {"nbsp", ' '},     {"euml", 0xEB},    {"eacute", 0xE9},  {"egrave", 0xE8},  {"ecirc", 0xEA},
        {"iuml", 0xEF},    {"iacute", 0xED},  {"ouml", 0xF6},    {"oacute", 0xF3},  {"ocirc", 0xF4},
        {"uuml", 0xFC},    {"uacute", 0xFA},  {"auml", 0xE4},    {"aacute", 0xE1},  {"agrave", 0xE0},
        {"acirc", 0xE2},   {"ccedil", 0xE7},  {"ntilde", 0xF1},  {"szlig", 0xDF},   {"Euml", 0xCB},
        {"Eacute", 0xC9},  {"Ouml", 0xD6},    {"Uuml", 0xDC},    {"Auml", 0xC4},    {"Iuml", 0xCF},
        {"deg", 0xB0},     {"euro", 0x20AC},  {"pound", 0xA3},   {"frac12", 0xBD},  {"frac14", 0xBC},
        {"frac34", 0xBE},  {"middot", 0xB7},  {"times", 0xD7},   {"divide", 0xF7},  {"laquo", 0xAB},
        {"raquo", 0xBB},   {"para", 0xB6},    {"sect", 0xA7},    {"copy", 0xA9},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (strlen(table[i].name) == len && strncmp(table[i].name, name, len) == 0) return table[i].cp;
    }
    return '?';
}

static void parse_content(const char* html, page_t* p) {
    for (int r = 0; r < ROWS; r++) {
        for (int c = 0; c < COLS; c++) p->cells[r][c] = (cell_t){' ', C_WHITE, C_BLACK, 0};
    }
    style_t     stack[8] = {{C_WHITE, C_BLACK, 0}};
    int         depth    = 0;
    int         row = 0, col = 0;
    const char* s = html;
    while (*s && row < ROWS) {
        uint32_t cp;
        if (*s == '<') {
            const char* end = strchr(s, '>');
            if (!end) break;
            if (s[1] == '/') {
                if (depth > 0) depth--;
            } else if (end[-1] != '/') {  // an opening tag inherits the style around it
                style_t st = stack[depth];
                apply_tag(s, end, &st);
                if (depth < 7) stack[++depth] = st;
            }
            s = end + 1;
            continue;
        }
        if (*s == '\n') {
            row++;
            col = 0;
            s++;
            continue;
        }
        if (*s == '&') {
            const char* semi = strchr(s, ';');
            if (semi && semi - s < 12) {
                if (s[1] == '#') {
                    cp = (s[2] == 'x' || s[2] == 'X') ? strtoul(s + 3, NULL, 16) : strtoul(s + 2, NULL, 10);
                } else {
                    cp = named_entity(s + 1, semi - s - 1);
                }
                s = semi + 1;
            } else {
                cp = '&';
                s++;
            }
        } else {
            cp = utf8_next(&s);
        }
        if (col < COLS) {
            p->cells[row][col] = (cell_t){cp, stack[depth].fg, stack[depth].bg, stack[depth].link};
        }
        col++;
    }
}

static void copy_str(cJSON* root, const char* key, char* out, size_t len) {
    cJSON* v = cJSON_GetObjectItem(root, key);
    snprintf(out, len, "%s", cJSON_IsString(v) ? v->valuestring : "");
}

// 1: loaded into *p, 0: the page does not exist, -1: no connection or a broken answer
static int load(const char* id, page_t* p) {
    char url[64];
    snprintf(url, sizeof(url), URL_BASE "%s", id);
    int status = http_get(url);
    ESP_LOGD(TAG, "%s: HTTP %d, %u bytes", id, status, (unsigned)body.len);
    if (status == 404 || (status == 200 && body.len == 0)) return 0;
    if (status != 200) return -1;
    cJSON* root = cJSON_Parse(body.data);
    cJSON* content = root ? cJSON_GetObjectItem(root, "content") : NULL;
    if (!cJSON_IsString(content)) {
        cJSON_Delete(root);
        return -1;
    }
    memset(p, 0, sizeof(*p));
    snprintf(p->id, sizeof(p->id), "%s", id);
    parse_content(content->valuestring, p);
    copy_str(root, "prevPage", p->prev, sizeof(p->prev));
    copy_str(root, "nextPage", p->next, sizeof(p->next));
    copy_str(root, "prevSubPage", p->prev_sub, sizeof(p->prev_sub));
    copy_str(root, "nextSubPage", p->next_sub, sizeof(p->next_sub));
    cJSON* fast = cJSON_GetObjectItem(root, "fastTextLinks");
    cJSON* item;
    cJSON_ArrayForEach(item, fast) {
        if (p->fast_count >= 4) break;
        copy_str(item, "title", p->fast[p->fast_count].title, sizeof(p->fast[0].title));
        copy_str(item, "page", p->fast[p->fast_count].page, sizeof(p->fast[0].page));
        p->fast_count++;
    }
    cJSON_Delete(root);
    return 1;
}

// ---- the cache ----

enum { E_QUEUED, E_OK, E_MISSING };
typedef struct {
    char     id[12];
    uint8_t  state;
    bool     queued;
    int64_t  fetched;  // esp_timer time; STALE = from the SD card, refresh it
    page_t*  page;
} entry_t;

#define MAX_ENTRIES 1500
#define STALE       (-(1LL << 50))
#define Q_SIZE      2048
static entry_t*          entries;  // PSRAM
static int               entry_count;
static SemaphoreHandle_t cache_mx;
static volatile uint32_t cache_version;  // +1 for every stored page
static volatile int64_t  last_store;
static bool              cache_dirty;
static int               ok_count;
// two queues of entry indexes: "near" (around the page on screen) goes before "crawl" (everything else)
static int16_t           q_near[Q_SIZE], q_crawl[Q_SIZE];
static int               near_head, near_tail, crawl_head, crawl_tail;

static int find_locked(const char* id) {
    for (int i = 0; i < entry_count; i++) {
        if (strcmp(entries[i].id, id) == 0) return i;
    }
    return -1;
}

static bool valid_id(const char* id) {
    int n = atoi(id);
    return n >= 100 && n <= 899 && strlen(id) < 12;
}

// Queue a page. near: in front of the crawl. force: also when it is in the cache already (a refresh).
static void enqueue(const char* id, bool near, bool force) {
    if (!id || !valid_id(id)) return;
    xSemaphoreTake(cache_mx, portMAX_DELAY);
    int i = find_locked(id);
    if (i < 0 && entry_count < MAX_ENTRIES) {
        i = entry_count++;
        memset(&entries[i], 0, sizeof(entries[i]));
        snprintf(entries[i].id, sizeof(entries[i].id), "%s", id);
        entries[i].state = E_QUEUED;
        force            = true;
    }
    if (i >= 0 && force && !entries[i].queued) {
        entries[i].queued = true;
        if (near) {  // the newest wish first
            near_head            = (near_head - 1 + Q_SIZE) % Q_SIZE;
            q_near[near_head]    = i;
            if (near_head == near_tail) near_tail = (near_tail - 1 + Q_SIZE) % Q_SIZE;  // full: drop the oldest
        } else if ((crawl_tail + 1) % Q_SIZE != crawl_head) {
            q_crawl[crawl_tail] = i;
            crawl_tail          = (crawl_tail + 1) % Q_SIZE;
        } else {
            entries[i].queued = false;
        }
    }
    xSemaphoreGive(cache_mx);
}

static int dequeue(void) {
    int i = -1;
    xSemaphoreTake(cache_mx, portMAX_DELAY);
    if (near_head != near_tail) {
        i         = q_near[near_head];
        near_head = (near_head + 1) % Q_SIZE;
    } else if (crawl_head != crawl_tail) {
        i          = q_crawl[crawl_head];
        crawl_head = (crawl_head + 1) % Q_SIZE;
    }
    if (i >= 0) entries[i].queued = false;
    xSemaphoreGive(cache_mx);
    return i;
}

// Copy a cached page. Returns the entry's state, or -1 when it is not known; *fetched gets its time.
static int cache_get(const char* id, page_t* out, int64_t* fetched) {
    xSemaphoreTake(cache_mx, portMAX_DELAY);
    int i = find_locked(id), st = -1;
    if (i >= 0) {
        st = entries[i].state;
        if (st == E_OK && out) memcpy(out, entries[i].page, sizeof(page_t));
        if (fetched) *fetched = entries[i].fetched;
    }
    xSemaphoreGive(cache_mx);
    return st;
}

static void cache_store(const char* id, const page_t* p) {
    xSemaphoreTake(cache_mx, portMAX_DELAY);
    int i = find_locked(id);
    if (i >= 0) {
        if (p) {
            if (!entries[i].page) entries[i].page = heap_caps_malloc(sizeof(page_t), MALLOC_CAP_SPIRAM);
            if (entries[i].page) {
                if (entries[i].state != E_OK) ok_count++;
                memcpy(entries[i].page, p, sizeof(page_t));
                entries[i].state = E_OK;
            }
        } else {
            if (entries[i].state == E_OK) ok_count--;
            entries[i].state = E_MISSING;
        }
        entries[i].fetched = esp_timer_get_time();
        cache_dirty        = true;
        cache_version++;
        last_store = esp_timer_get_time();
    }
    xSemaphoreGive(cache_mx);
}

// The pages a page points to: next/previous, subpages, links and fastext
static void enqueue_neighbours(const page_t* p, bool near) {
    enqueue(p->next, near, false);
    enqueue(p->next_sub, near, false);
    enqueue(p->prev, near, false);
    enqueue(p->prev_sub, near, false);
    for (int i = 0; i < p->fast_count; i++) enqueue(p->fast[i].page, near, false);
    for (int r = 0; r < ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            uint16_t l = p->cells[r][c].link;
            if (l && (c == 0 || p->cells[r][c - 1].link != l)) {
                char id[8];
                snprintf(id, sizeof(id), "%u", l);
                enqueue(id, near, false);
            }
        }
    }
}

// ---- the cache on the SD card ----

#define CACHE_MAGIC 0x54544331u  // "TTC1"

static void cache_save(void) {
    mkdir(CACHE_DIR, 0777);
    FILE* f = fopen(CACHE_FILE ".tmp", "wb");
    if (!f) return;
    uint32_t head[2] = {CACHE_MAGIC, sizeof(page_t)};
    bool     ok      = fwrite(head, sizeof(head), 1, f) == 1;
    page_t*  tmp     = heap_caps_malloc(sizeof(page_t), MALLOC_CAP_SPIRAM);
    for (int i = 0; ok && tmp && i < entry_count; i++) {
        xSemaphoreTake(cache_mx, portMAX_DELAY);
        bool have = entries[i].state == E_OK && entries[i].page;
        if (have) memcpy(tmp, entries[i].page, sizeof(page_t));
        xSemaphoreGive(cache_mx);
        if (have) ok = fwrite(tmp, sizeof(page_t), 1, f) == 1;
    }
    free(tmp);
    ok = fclose(f) == 0 && ok;
    if (ok) {
        unlink(CACHE_FILE);
        ok = rename(CACHE_FILE ".tmp", CACHE_FILE) == 0;
    }
    ESP_LOGI(TAG, "cache saved: %d pages, %s", ok_count, ok ? "ok" : "failed");
}

static void cache_load(void) {
    FILE* f = fopen(CACHE_FILE, "rb");
    if (!f) return;
    uint32_t head[2];
    page_t*  tmp = heap_caps_malloc(sizeof(page_t), MALLOC_CAP_SPIRAM);
    if (tmp && fread(head, sizeof(head), 1, f) == 1 && head[0] == CACHE_MAGIC && head[1] == sizeof(page_t)) {
        while (entry_count < MAX_ENTRIES && fread(tmp, sizeof(page_t), 1, f) == 1) {
            tmp->id[sizeof(tmp->id) - 1] = 0;
            if (!valid_id(tmp->id)) continue;
            int i = entry_count++;
            memset(&entries[i], 0, sizeof(entries[i]));
            snprintf(entries[i].id, sizeof(entries[i].id), "%s", tmp->id);
            entries[i].page = heap_caps_malloc(sizeof(page_t), MALLOC_CAP_SPIRAM);
            if (!entries[i].page) break;
            memcpy(entries[i].page, tmp, sizeof(page_t));
            entries[i].state   = E_OK;
            entries[i].fetched = STALE;  // from an earlier run: refresh it
            ok_count++;
        }
    }
    free(tmp);
    fclose(f);
    ESP_LOGI(TAG, "cache loaded: %d pages", entry_count);
}

static bool sd_ok;

static void worker(void* arg) {
    page_t* p          = heap_caps_malloc(sizeof(page_t), MALLOC_CAP_SPIRAM);
    int64_t last_crawl = 0, last_save = esp_timer_get_time();
    int     done_since = 0, fails = 0;
    bool    saved_once = false;
    for (;;) {
        if (!net_is_connected()) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        int i = dequeue();
        if (i < 0) {
            // all done: save the cache when it changed, and refresh everything that is old
            int64_t now = esp_timer_get_time();
            // after the first round (50 pages or more), then at most every 10 minutes (3.8 MB on the card)
            if (sd_ok && cache_dirty && ((!saved_once && done_since >= 50) || now - last_save > 10 * 60 * 1000000LL)) {
                cache_dirty = false;
                saved_once  = true;
                done_since  = 0;
                cache_save();
                last_save = now;
            }
            if (now - last_crawl > 30 * 1000000LL) {
                last_crawl = now;
                for (int k = 0; k < entry_count; k++) {
                    if (entries[k].state != E_QUEUED && now - entries[k].fetched > RECRAWL_US) enqueue(entries[k].id, false, true);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        char id[12];
        xSemaphoreTake(cache_mx, portMAX_DELAY);
        snprintf(id, sizeof(id), "%s", entries[i].id);
        xSemaphoreGive(cache_mx);
        int r = load(id, p);
        if (r >= 0) fails = 0;
        if (r == 1) {
            cache_store(id, p);
            enqueue_neighbours(p, false);
            if (++done_since % 50 == 0) ESP_LOGI(TAG, "%d pages fetched, %d in the cache", done_since, ok_count);
        } else if (r == 0) {
            cache_store(id, NULL);
        } else {
            enqueue(id, false, true);  // try again later, with a new connection
            vTaskDelay(pdMS_TO_TICKS(++fails > 3 ? 2000 : 100));
            continue;
        }
    }
}

// ---- drawing ----

static void draw_mosaic(int x, int y, uint8_t code, uint16_t fg) {
    static const int cw[2] = {CELL_W / 2, CELL_W - CELL_W / 2},
                     ch[3] = {CELL_H / 3, CELL_H / 3, CELL_H - 2 * (CELL_H / 3)};
    static const uint8_t bit[3][2] = {{0x01, 0x02}, {0x04, 0x08}, {0x10, 0x40}};
    int yy = y;
    for (int r = 0; r < 3; r++) {
        int xx = x;
        for (int c = 0; c < 2; c++) {
            if (code & bit[r][c]) gfx_fill(xx, yy, cw[c], ch[r], fg);
            xx += cw[c];
        }
        yy += ch[r];
    }
}

static inline uint16_t blend565(uint16_t a, uint16_t b, int w) {  // w / 16 of b over a
    int r = ((a >> 11) * (16 - w) + (b >> 11) * w) >> 4;
    int g = (((a >> 5) & 63) * (16 - w) + ((b >> 5) & 63) * w) >> 4;
    int bl = ((a & 31) * (16 - w) + (b & 31) * w) >> 4;
    return (uint16_t)(r << 11 | g << 5 | bl);
}

#if CC_TANMATSU
// The 12 x 24 glyph scaled to the 15 x 18 cell with smooth edges: 4 x 4 samples per pixel
static void draw_char(int x, int y, uint32_t cp, uint16_t fg, uint16_t bg) {
    const font_t*  f   = ui_font();
    const uint8_t* bmp = font_glyph(f, cp);
    if (!bmp) return;
    for (int r = 0; r < CELL_H; r++) {
        uint16_t* out = gfx_canvas + (y + r) * GFX_W + x;
        for (int dx = 0; dx < CELL_W; dx++) {
            int n = 0;
            for (int j = 0; j < 4; j++) {
                const uint8_t* row = bmp + ((r * 4 + j) * f->h / (CELL_H * 4)) * f->bytes_per_row;
                for (int i = 0; i < 4; i++) {
                    int sx = (dx * 4 + i) * f->w / (CELL_W * 4);
                    n += (row[sx >> 3] >> (7 - (sx & 7))) & 1;
                }
            }
            if (n) out[dx] = n == 16 ? fg : blend565(bg, fg, n);
        }
    }
}
#else
// A glyph stretched to the cell: 12 x 24 to 18 x 24
static void draw_char(int x, int y, uint32_t cp, uint16_t fg, uint16_t bg) {
    (void)bg;
    const font_t*  f   = ui_font();
    const uint8_t* bmp = font_glyph(f, cp);
    if (!bmp) return;
    for (int r = 0; r < CELL_H; r++) {
        const uint8_t* row = bmp + (r * f->h / CELL_H) * f->bytes_per_row;
        uint16_t*      out = gfx_canvas + (y + r) * GFX_W + x;
        for (int dx = 0; dx < CELL_W; dx++) {
            int sx = dx * f->w / CELL_W;
            if (row[sx >> 3] & (0x80 >> (sx & 7))) out[dx] = fg;
        }
    }
}
#endif

// The links in reading order: the cell where each one starts
static int link_cells(const page_t* p, int out[][2], int max) {
    int n = 0;
    for (int r = 0; r < ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            const cell_t* cell = &p->cells[r][c];
            if (!cell->link) continue;
            if (c > 0 && p->cells[r][c - 1].link == cell->link) continue;
            if (n < max) {
                out[n][0] = r;
                out[n][1] = c;
            }
            n++;
        }
    }
    return n < max ? n : max;
}

static void draw_page(void) {
    const theme_t* t = ui_theme();
    gfx_fill(0, 0, GFX_W, GFX_H, 0);
    // top bar: what is typed, or the page id; then the WiFi state or a message
    char left[32];
    if (entry[0]) {
        snprintf(left, sizeof(left), "P%s%.*s", entry, (int)(3 - strlen(entry)), "___");
    } else {
        snprintf(left, sizeof(left), "P%s", page->id[0] ? page->id : "100");
    }
    char info[48];
    snprintf(info, sizeof(info), "%s%d pag. in cache", page->next_sub[0] || page->prev_sub[0] ? "sub op/neer  " : "",
             ok_count);
    const char* right = message[0] ? message : net_status();
#if CC_TANMATSU  // the column on the right
    gfx_text(SIDE_X, 16, ui_font(), left, RGB(0xFFFF00), -1, GFX_W - SIDE_X - 8);
    gfx_text(SIDE_X, 52, ui_small(), right, RGB(message[0] ? 0xFF4040 : t->dim), -1, GFX_W - SIDE_X - 8);
    gfx_text(SIDE_X, 74, ui_small(), page->next_sub[0] || page->prev_sub[0] ? "sub op/neer" : "", RGB(t->dim), -1,
             GFX_W - SIDE_X - 8);
    snprintf(info, sizeof(info), "%d pag. in cache", ok_count);
    gfx_text(SIDE_X, 96, ui_small(), info, RGB(t->dim), -1, GFX_W - SIDE_X - 8);
#else
    gfx_text(12, (TOP_H - 24) / 2, ui_font(), left, RGB(0xFFFF00), -1, 200);
    gfx_text(130, (TOP_H - 16) / 2, ui_small(), info, RGB(t->dim), -1, 330);
    int w = gfx_text_width(ui_font(), right);
    gfx_text(GFX_W - 12 - w, (TOP_H - 24) / 2, ui_font(), right, RGB(message[0] ? 0xFF4040 : t->dim), -1, 0);
    gfx_fill(0, TOP_H - 2, GFX_W, 2, RGB(0x202020));
#endif

    // the page
    int links[64][2];
    int n_links = link_cells(page, links, 64);
    int sel_r = -1, sel_c = -1;
    if (link_sel >= 0 && link_sel < n_links) {
        sel_r = links[link_sel][0];
        sel_c = links[link_sel][1];
    }
    uint16_t sel_link = sel_r >= 0 ? page->cells[sel_r][sel_c].link : 0;
    for (int r = 0; r < ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            const cell_t* cell = &page->cells[r][c];
            int           x = PAGE_X + c * CELL_W, y = PAGE_Y + r * CELL_H;
            bool          hl = sel_link && r == sel_r && cell->link == sel_link && c >= sel_c;
            if (hl) {  // the highlighted link: as far as the same link goes on this row
                for (int k = sel_c; k < c; k++) {
                    if (page->cells[r][k].link != sel_link) hl = false;
                }
            }
            uint16_t fg = RGB(palette[cell->fg]), bg = RGB(palette[cell->bg]);
            if (hl) {
                uint16_t tmp = fg;
                fg           = bg;
                bg           = tmp;
            }
            gfx_fill(x, y, CELL_W, CELL_H, bg);
            if (cell->cp >= 0xF020 && cell->cp <= 0xF07F) {
                uint8_t code = cell->cp - 0xF000;
                if (code >= 0x40 && code < 0x60) {
                    draw_char(x, y, code, fg, bg);  // capitals "blast through" in mosaic mode
                } else {
                    draw_mosaic(x, y, code, fg);
                }
            } else if (cell->cp != ' ') {
                draw_char(x, y, cell->cp, fg, bg);
            }
        }
    }

    // fastext: the four coloured keys, on the symbol keys from left to right
    static const uint32_t fast_colors[4] = {0xFF0000, 0x00FF00, 0xFFFF00, 0x00FFFF};
    int                   bw             = GFX_W / 4;
    for (int i = 0; i < 4; i++) {
#if CC_TANMATSU  // stacked in the column on the right, then the keys
        (void)bw;
        int y = 150 + i * 40;
        if (i < page->fast_count) {
            gfx_symbol(ui_symbol_order[i], SIDE_X + 11, y + 12, 22);
            gfx_text(SIDE_X + 28, y + 4, ui_small(), page->fast[i].title, RGB(fast_colors[i]), -1, GFX_W - SIDE_X - 34);
        }
    }
    static const char* const keys[] = {"0-9 pagina", "</> vorige/volgende", "Tab link", "R ververs", "Esc stop"};
    for (int i = 0; i < 5; i++)
        gfx_text(SIDE_X, GFX_H - 16 - 18 * (5 - i), ui_small(), keys[i], RGB(t->dim), -1, GFX_W - SIDE_X - 6);
#else
        int x = i * bw, y = FOOT_Y + 10;
        if (i < page->fast_count) {
            gfx_symbol(ui_symbol_order[i], x + 22, y + 26, 26);
            gfx_text(x + 42, y + 14, ui_font(), page->fast[i].title, RGB(fast_colors[i]), -1, bw - 48);
        }
    }
    gfx_text(12, GFX_H - 22, ui_small(), "0-9 pagina  </> vorige/volgende  Tab link  R ververs  Esc stop",
             RGB(t->dim), -1, GFX_W - 24);
#endif
    gfx_present();
}

// ---- navigation ----

static void save_page(const char* id) {
    nvs_handle_t h;
    if (nvs_open("teletekst", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "page", id);
    nvs_commit(h);
    nvs_close(h);
}

static void restore_page(char* id, size_t len) {
    nvs_handle_t h;
    snprintf(id, len, "100");
    if (nvs_open("teletekst", NVS_READONLY, &h) != ESP_OK) return;
    size_t l = len;
    if (nvs_get_str(h, "page", id, &l) != ESP_OK || atoi(id) < 100) snprintf(id, len, "100");
    nvs_close(h);
}

static int64_t  shown_fetched;  // the cache time of the page on screen
static uint32_t shown_version;

// Show the page in *incoming (cache_get put it there)
static void show(const page_t* p, int64_t fetched) {
    page_t* tmp = page;
    if (p != incoming) memcpy(incoming, p, sizeof(page_t));
    page          = incoming;
    incoming      = tmp;
    shown_fetched = fetched;
    message[0]    = 0;
}

// Show a page: from the cache at once (and refreshed in the background when it is older than a minute), or wait
// for it. On failure the old page stays, with a message.
static void go(const char* id) {
    if (!id || !id[0]) return;
    entry[0] = 0;
    char want[12];
    snprintf(want, sizeof(want), "%s", id);
    int64_t fetched = 0;
    int     st      = cache_get(want, incoming, &fetched);
    if (st == E_OK) {
        show(incoming, fetched);
        link_sel = -1;
        if (esp_timer_get_time() - fetched > REFRESH_US) enqueue(want, true, true);
    } else if (st == E_MISSING && esp_timer_get_time() - fetched < REFRESH_US) {
        snprintf(message, sizeof(message), "pagina %s bestaat niet", want);
    } else {
        enqueue(want, true, true);
        snprintf(message, sizeof(message), "laden %s...", want);
        draw_page();
        int64_t until = esp_timer_get_time() + 15000000;
        st            = -1;
        while (esp_timer_get_time() < until) {
            vTaskDelay(pdMS_TO_TICKS(30));
            int64_t f;
            st = cache_get(want, incoming, &f);
            if ((st == E_OK || st == E_MISSING) && f > 0 && esp_timer_get_time() - f < 20000000) {
                if (st == E_OK) {
                    show(incoming, f);
                    link_sel = -1;
                }
                break;
            }
            st = -1;
        }
        if (st == E_MISSING) {
            snprintf(message, sizeof(message), "pagina %s bestaat niet", want);
        } else if (st != E_OK) {
            snprintf(message, sizeof(message), net_is_connected() ? "geen antwoord" : "geen WiFi");
        }
    }
    if (st == E_OK) {
        if (!strchr(want, '-')) save_page(want);
        enqueue_neighbours(page, true);
    }
    draw_page();
}

void app_main(void) {
    nvs_flash_init();  // the launcher keeps the WiFi networks in NVS: never erase it
    if (!gfx_init()) return;
    ui_input_init();
    ui_status_text = status_text;
    page     = heap_caps_calloc(1, sizeof(page_t), MALLOC_CAP_SPIRAM);
    incoming = heap_caps_calloc(1, sizeof(page_t), MALLOC_CAP_SPIRAM);
    entries  = heap_caps_calloc(MAX_ENTRIES, sizeof(entry_t), MALLOC_CAP_SPIRAM);
    cache_mx = xSemaphoreCreateMutex();
    if (!page || !incoming || !entries || !cache_mx) return;
    parse_content("", page);
    struct stat st;
    sd_ok = bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd") == ESP_OK && stat("/sd", &st) == 0;
    if (sd_ok) cache_load();
    char start[12];
    restore_page(start, sizeof(start));
    net_start();
    enqueue(start, true, true);
    enqueue("100", false, false);
    xTaskCreatePinnedToCore(worker, "tt-fetch", 12288, NULL, 5, NULL, 1);
    if (cache_get(start, NULL, NULL) == E_OK) {
        go(start);  // from the SD card, before WiFi
    } else {
        snprintf(message, sizeof(message), "verbinden met WiFi...");
        draw_page();
        if (!net_wait_connected(30000)) {
            ui_message("Teletekst", "Geen WiFi. Stel WiFi in in de launcher (Settings) en probeer het opnieuw.");
            bsp_device_restart_to_launcher();
            return;
        }
        go(start);
    }
    int64_t refreshed = esp_timer_get_time(), drawn = 0;
    int     last_count = ok_count;
    for (;;) {
        ukey_t k;
        if (!ui_get_key(&k, 250)) {
            int64_t now = esp_timer_get_time();
            // a newer copy of the page on screen arrived: show it, keeping the highlighted link
            if (!entry[0] && cache_version != shown_version) {
                shown_version = cache_version;
                int64_t f;
                if (cache_get(page->id, incoming, &f) == E_OK && f > shown_fetched) {
                    int keep = link_sel;
                    show(incoming, f);
                    link_sel = keep;
                    draw_page();
                    drawn = now;
                }
            }
            if (now - refreshed > REFRESH_US && page->id[0]) {
                refreshed = now;
                enqueue(page->id, true, true);
            }
            if (ok_count != last_count && now - drawn > 2000000) {  // the cache count in the top bar
                last_count = ok_count;
                drawn      = now;
                if (!entry[0]) draw_page();
            }
            continue;
        }
        const char* target = NULL;
        char        typed[8];
        if (k.type == UK_CHAR && k.ascii >= '0' && k.ascii <= '9') {
            size_t n = strlen(entry);
            if (n == 0 && (k.ascii < '1' || k.ascii > '8')) continue;
            entry[n]     = k.ascii;
            entry[n + 1] = 0;
            if (n + 1 == 3) {
                snprintf(typed, sizeof(typed), "%s", entry);
                target = typed;
            } else {
                draw_page();
            }
        } else if (!CC_TANMATSU && k.type == UK_CHAR && (k.ascii == 's' || k.ascii == 'S')) {  // rotation only
            ui_settings_screen();
            draw_page();
            continue;
        } else if (k.type == UK_CHAR && (k.ascii == 'r' || k.ascii == 'R')) {
            enqueue(page->id, true, true);  // fetch it again now; the loop above shows it when it arrives
            continue;
        } else if (k.type == UK_NAV) {
            int si = ui_symbol_index(&k);
            int fi = -1;
            for (int i = 0; i < 4; i++) {
                if (si >= 0 && ui_symbol_order[i] == si) fi = i;
            }
            switch (k.nav) {
                case BSP_INPUT_NAVIGATION_KEY_ESC:
                    if (entry[0]) {
                        entry[0] = 0;
                        draw_page();
                        continue;
                    }
                    bsp_device_restart_to_launcher();
                    return;
                case BSP_INPUT_NAVIGATION_KEY_BACKSPACE:
                    if (entry[0]) entry[strlen(entry) - 1] = 0;
                    draw_page();
                    continue;
                case BSP_INPUT_NAVIGATION_KEY_LEFT: target = page->prev; break;
                case BSP_INPUT_NAVIGATION_KEY_RIGHT: target = page->next; break;
                case BSP_INPUT_NAVIGATION_KEY_UP: target = page->prev_sub; break;
                case BSP_INPUT_NAVIGATION_KEY_DOWN: target = page->next_sub; break;
                case BSP_INPUT_NAVIGATION_KEY_TAB: {
                    int links[64][2];
                    int n = link_cells(page, links, 64);
                    if (n) {
                        bool back = k.mods & BSP_INPUT_MODIFIER_SHIFT;
                        link_sel  = link_sel < 0 ? (back ? n - 1 : 0) : (link_sel + (back ? n - 1 : 1)) % n;
                        draw_page();
                    }
                    continue;
                }
                case BSP_INPUT_NAVIGATION_KEY_RETURN: {
                    int links[64][2];
                    int n = link_cells(page, links, 64);
                    if (link_sel >= 0 && link_sel < n) {
                        snprintf(typed, sizeof(typed), "%u", page->cells[links[link_sel][0]][links[link_sel][1]].link);
                        target = typed;
                    }
                    break;
                }
                default:
                    if (fi >= 0 && fi < page->fast_count) target = page->fast[fi].page;
                    break;
            }
        }
        if (target && target[0]) {
            char id[12];
            snprintf(id, sizeof(id), "%s", target);  // target may point into the page that go() replaces
            go(id);
            refreshed = esp_timer_get_time();
        }
    }
}
