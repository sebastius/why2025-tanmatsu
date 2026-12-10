// Teletekst: NOS Teletekst on the WHY2025 badge, from the JSON feed that the NOS website uses
// (https://teletekst-data.nos.nl/json/<page>, for example 100 or 100-2 for a subpage).
//
// A page is 40 x 25 cells of HTML: <span class="yellow bg-blue"> for the colours, <a href="#101"> for links, and
// the block graphics as the codepoints U+F020..U+F07F (the teletext mosaic characters 0x20..0x7F). The app draws it
// in cells of 18 x 24 pixels: 720 x 600, with a bar above (page number, WiFi) and the four coloured fastext keys below.
//
// Keys: digits choose a page, left/right the previous/next page, up/down the subpages, Tab the next link and Enter
// follows it, the four symbol keys are the fastext keys, R loads the page again, Esc goes back to the launcher.
// The page refreshes itself every minute.
#include <ctype.h>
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
#define CELL_W     18
#define CELL_H     24
#define TOP_H      48
#define PAGE_Y     TOP_H
#define FOOT_Y     (PAGE_Y + ROWS * CELL_H)
#define MAX_BODY   (128 * 1024)
#define REFRESH_US (60LL * 1000000)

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

// ---- fetching ----

typedef struct {
    char*  data;
    size_t len;
} body_t;

// HTTP status, or -1 when there was no connection. body->data is malloc'ed (NUL terminated) on 200.
static int http_get(const char* url, body_t* body) {
    body->data = NULL;
    body->len  = 0;
    esp_http_client_config_t cfg = {
        .url               = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = 10000,
        .buffer_size       = 4096,
        .user_agent        = "why2025-teletekst",
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    int status = -1;
    if (esp_http_client_open(c, 0) == ESP_OK) {
        esp_http_client_fetch_headers(c);
        status = esp_http_client_get_status_code(c);
        if (status == 200) {
            char* buf = heap_caps_malloc(MAX_BODY + 1, MALLOC_CAP_SPIRAM);
            if (buf) {
                size_t len = 0;
                int    n;
                while (len < MAX_BODY && (n = esp_http_client_read(c, buf + len, MAX_BODY - len)) > 0) len += n;
                if (n < 0) {
                    free(buf);
                    status = -1;
                } else {
                    buf[len]   = 0;
                    body->data = buf;
                    body->len  = len;
                }
            } else {
                status = -1;
            }
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return status;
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
    body_t body;
    int    status = http_get(url, &body);
    ESP_LOGI(TAG, "%s: HTTP %d, %u bytes", id, status, (unsigned)body.len);
    if (status == 404) return 0;
    if (status != 200 || !body.data) {
        free(body.data);
        return -1;
    }
    if (body.len == 0) {
        free(body.data);
        return 0;
    }
    cJSON* root = cJSON_Parse(body.data);
    free(body.data);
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

// ---- drawing ----

static void draw_mosaic(int x, int y, uint8_t code, uint16_t fg) {
    static const int cw[2] = {9, 9}, ch[3] = {8, 8, 8};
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

// A 12 x 24 glyph stretched to 18 x 24
static void draw_char(int x, int y, uint32_t cp, uint16_t fg) {
    const font_t*  f   = ui_font();
    const uint8_t* bmp = font_glyph(f, cp);
    if (!bmp) return;
    for (int r = 0; r < CELL_H && r < f->h; r++) {
        const uint8_t* row = bmp + r * f->bytes_per_row;
        uint16_t*      out = gfx_canvas + (y + r) * GFX_W + x;
        for (int dx = 0; dx < CELL_W; dx++) {
            int sx = dx * f->w / CELL_W;
            if (row[sx >> 3] & (0x80 >> (sx & 7))) out[dx] = fg;
        }
    }
}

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
    gfx_text(12, 12, ui_font(), left, RGB(0xFFFF00), -1, 200);
    if (page->next_sub[0] || page->prev_sub[0]) {
        gfx_text(150, 12, ui_font(), "subpagina's: op/neer", RGB(t->dim), -1, 300);
    }
    const char* right = message[0] ? message : net_status();
    int         w     = gfx_text_width(ui_font(), right);
    gfx_text(GFX_W - 12 - w, 12, ui_font(), right, RGB(message[0] ? 0xFF4040 : t->dim), -1, 0);
    gfx_fill(0, TOP_H - 2, GFX_W, 2, RGB(0x202020));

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
            int           x = c * CELL_W, y = PAGE_Y + r * CELL_H;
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
                    draw_char(x, y, code, fg);  // capitals "blast through" in mosaic mode
                } else {
                    draw_mosaic(x, y, code, fg);
                }
            } else if (cell->cp != ' ') {
                draw_char(x, y, cell->cp, fg);
            }
        }
    }

    // fastext: the four coloured keys, on the symbol keys from left to right
    static const uint32_t fast_colors[4] = {0xFF0000, 0x00FF00, 0xFFFF00, 0x00FFFF};
    int                   bw             = GFX_W / 4;
    for (int i = 0; i < 4; i++) {
        int x = i * bw, y = FOOT_Y + 10;
        if (i < page->fast_count) {
            gfx_symbol(ui_symbol_order[i], x + 22, y + 26, 26);
            gfx_text(x + 42, y + 14, ui_font(), page->fast[i].title, RGB(fast_colors[i]), -1, bw - 48);
        }
    }
    gfx_text(12, GFX_H - 22, ui_small(), "0-9 pagina  </> vorige/volgende  Tab link  R ververs  Esc stop",
             RGB(t->dim), -1, GFX_W - 24);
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

// Load a page and show it; on failure the old page stays, with a message.
static void go(const char* id) {
    if (!id || !id[0]) return;
    entry[0] = 0;
    snprintf(message, sizeof(message), "laden %s...", id);
    draw_page();
    int r = load(id, incoming);
    if (r == 1) {
        page_t* tmp = page;
        page        = incoming;
        incoming    = tmp;
        link_sel    = -1;
        message[0]  = 0;
        if (!strchr(id, '-')) save_page(id);
    } else if (r == 0) {
        snprintf(message, sizeof(message), "pagina %s bestaat niet", id);
    } else {
        snprintf(message, sizeof(message), "geen verbinding");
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
    if (!page || !incoming) return;
    parse_content("", page);
    char start[12];
    restore_page(start, sizeof(start));
    net_start();
    snprintf(message, sizeof(message), "verbinden met WiFi...");
    draw_page();
    if (!net_wait_connected(30000)) {
        ui_message("Teletekst", "Geen WiFi. Stel WiFi in in de launcher (Settings) en probeer het opnieuw.");
        bsp_device_restart_to_launcher();
        return;
    }
    go(start);
    int64_t loaded = esp_timer_get_time();
    for (;;) {
        ukey_t k;
        if (!ui_get_key(&k, 1000)) {
            if (esp_timer_get_time() - loaded > REFRESH_US && !entry[0] && page->id[0]) {
                char id[12];
                snprintf(id, sizeof(id), "%s", page->id);
                int keep = link_sel;
                go(id);
                link_sel = keep;
                loaded   = esp_timer_get_time();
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
        } else if (k.type == UK_CHAR && (k.ascii == 'r' || k.ascii == 'R')) {
            target = page->id;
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
            loaded = esp_timer_get_time();
        }
    }
}
