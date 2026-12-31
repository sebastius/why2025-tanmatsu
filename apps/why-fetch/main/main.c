// SD Fetch: downloads files over WiFi to the SD card, for game data that is too big for BadgeLink.
//
// The list is /sd/fetch/fetch.txt, one "<URL> <path>" per line; '#' starts a comment. The path is on the SD card
// ("/sd/..." or relative to /sd). The app never overwrites a file: one that exists with the size the server
// reports is done, one with another size is skipped and shown as a conflict. A download goes to "<path>.part"
// first and gets its name when it is complete; when the connection breaks, the app tries again (up to 10 times) and
// goes on from the .part file with an HTTP Range request, also in a later run. Missing folders are made.
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "bsp/device.h"
#include "bsp/storage.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "gfx.h"
#include "net.h"
#include "nvs_flash.h"
#include "store.h"
#include "theme.h"
#include "ui.h"

#define LIST_PATH "/sd/fetch/fetch.txt"
#define MAX_ITEMS 1024  // in PSRAM: 64 KB
#define BUF_SIZE  (64 * 1024)

static const char* TAG = "fetch";
settings_t          settings;

typedef enum { ST_WAIT, ST_DONE, ST_EXISTS, ST_CONFLICT, ST_FAILED } status_t;

typedef struct {
    char*    url;
    char*    path;
    status_t status;
    char     note[48];
} item_t;

static item_t* items;
static int    item_count;

static const char* status_text(void) { return net_status(); }

// %XX in a path on the card -> the byte, in place.
static void percent_decode(char* s) {
    char* o = s;
    for (char* p = s; *p; p++) {
        if (p[0] == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = {p[1], p[2], 0};
            *o++        = (char)strtol(hex, NULL, 16);
            p += 2;
        } else {
            *o++ = *p;
        }
    }
    *o = 0;
}

static bool load_list(void) {
    FILE* f = fopen(LIST_PATH, "r");
    if (!f) return false;
    items = heap_caps_calloc(MAX_ITEMS, sizeof(item_t), MALLOC_CAP_SPIRAM);
    if (!items) {
        fclose(f);
        return false;
    }
    char line[512];
    while (item_count < MAX_ITEMS && fgets(line, sizeof(line), f)) {
        char* hash = strchr(line, '#');
        if (hash) *hash = 0;
        char* url  = strtok(line, " \t\r\n");
        char* path = url ? strtok(NULL, " \t\r\n") : NULL;
        if (!url || !path) continue;
        percent_decode(path);  // a space in a name is written %20
        char full[256];
        if (strncmp(path, "/sd/", 4) == 0) {
            snprintf(full, sizeof(full), "%s", path);
        } else {
            snprintf(full, sizeof(full), "/sd/%s", path[0] == '/' ? path + 1 : path);
        }
        if (strstr(full, "/../")) continue;  // stay on the card
        items[item_count].url    = strdup(url);
        items[item_count].path   = strdup(full);
        items[item_count].status = ST_WAIT;
        item_count++;
    }
    fclose(f);
    return true;
}

static void mkdirs(const char* path) {
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", path);
    for (char* p = dir + 4; (p = strchr(p, '/')); p++) {
        *p = 0;
        mkdir(dir, 0777);
        *p = '/';
    }
}

static void mb(uint64_t bytes, char* out, size_t len) {
    snprintf(out, len, "%lu.%lu MB", (unsigned long)(bytes / 1048576), (unsigned long)(bytes % 1048576 * 10 / 1048576));
}

static bool finished;  // all files tried: the settings key works

static void draw(int current, uint64_t done, uint64_t total, int64_t started) {
    const theme_t* t        = ui_theme();
    const char*    hints[6] = {finished ? "Quit" : "Stop", NULL, NULL, NULL, NULL, finished && !CC_TANMATSU ? "Settings" : NULL};  // rotation only
    ui_frame("SD Fetch", hints, NULL);
    int y     = UI_HEADER_H + 16;
    const int bottom = GFX_H - UI_FOOTER_H;  // the progress text and bar sit just above the bottom bar
    int       rows   = (bottom - 88 - y) / 20 + 1;
    int first = current - rows / 2;  // keep the file being fetched in view
    if (first > item_count - rows) first = item_count - rows;
    if (first < 0) first = 0;
    for (int i = first; i < item_count; i++) {
        static const char* mark[] = {" ", "ok", "ok", "!", "x"};
        const char*        name   = strrchr(items[i].path, '/');
        char               line[160];
        snprintf(line, sizeof(line), "%-2s %s  %s", i == current ? ">" : mark[items[i].status], items[i].path,
                 items[i].note);
        uint32_t color = items[i].status == ST_FAILED || items[i].status == ST_CONFLICT ? t->warn
                         : items[i].status == ST_WAIT                                    ? t->fg
                                                                                         : t->dim;
        (void)name;
        gfx_text(16, y, ui_small(), line, RGB(color), -1, GFX_W - 32);
        y += 20;
        if (y > bottom - 88) break;
    }
    if (current >= 0) {
        char a[24], b[24], text[96];
        mb(done, a, sizeof(a));
        mb(total, b, sizeof(b));
        int64_t  us   = esp_timer_get_time() - started;
        uint32_t kbps = us > 0 ? (uint32_t)(done * 1000000 / us / 1024) : 0;
        snprintf(text, sizeof(text), "%s of %s, %lu KB/s", a, b, (unsigned long)kbps);
        gfx_text(16, bottom - 66, ui_font(), text, RGB(t->fg), -1, GFX_W - 32);
        gfx_fill(16, bottom - 32, GFX_W - 32, 16, RGB(t->bar_bg));
        gfx_fill(16, bottom - 32, total ? (int)((GFX_W - 32) * done / total) : 0, 16, RGB(t->accent));
    }
    gfx_present();
}

static bool stop_requested(void) {
    ukey_t k;
    return ui_get_key(&k, 0) && ui_is_back(&k);
}

// One attempt. false: the user stopped. *retry: the connection broke, try again (the .part file is kept).
static bool fetch_once(int i, bool* retry) {
    item_t*     it = &items[i];
    struct stat st;
    bool        exists = stat(it->path, &st) == 0;
    char        part[264];
    snprintf(part, sizeof(part), "%s.part", it->path);
    struct stat pst;
    uint64_t    have = (!exists && stat(part, &pst) == 0) ? (uint64_t)pst.st_size : 0;
    *retry           = false;

    esp_http_client_config_t cfg = {
        .url               = it->url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = 20000,
        .buffer_size       = 16384,
        .user_agent        = "why2025-sd-fetch",
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        it->status = ST_FAILED;
        snprintf(it->note, sizeof(it->note), "out of memory");
        return true;
    }
    if (have > 0) {  // go on where the last attempt stopped
        char range[48];
        snprintf(range, sizeof(range), "bytes=%llu-", (unsigned long long)have);
        esp_http_client_set_header(c, "Range", range);
    }
    bool      keep_going = true;
    FILE*     out        = NULL;
    uint8_t*  buf        = NULL;
    uint64_t  got        = 0;
    esp_err_t e          = esp_http_client_open(c, 0);
    if (e != ESP_OK) {
        it->status = ST_FAILED;
        snprintf(it->note, sizeof(it->note), "no connection");
        *retry = true;
        goto done;
    }
    int64_t length = esp_http_client_fetch_headers(c);
    int     status = esp_http_client_get_status_code(c);
    if (status == 200) {
        have = 0;  // the server sends the whole file
    } else if (status != 206 || have == 0) {
        it->status = ST_FAILED;
        snprintf(it->note, sizeof(it->note), "HTTP %d", status);
        goto done;
    }
    int64_t total = length > 0 ? (int64_t)have + length : -1;
    if (exists) {
        if (total > 0 && st.st_size == total) {
            it->status = ST_EXISTS;
            snprintf(it->note, sizeof(it->note), "already there");
        } else {
            it->status = ST_CONFLICT;
            snprintf(it->note, sizeof(it->note), "exists with another size: kept");
        }
        goto done;
    }
    mkdirs(it->path);
    out = fopen(part, have ? "ab" : "wb");
    buf = heap_caps_malloc(BUF_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!buf) buf = malloc(BUF_SIZE);
    if (!out || !buf) {
        it->status = ST_FAILED;
        snprintf(it->note, sizeof(it->note), "cannot write (%d)", errno);
        goto done;
    }
    got             = have;
    int64_t started = esp_timer_get_time(), last_draw = 0;
    for (;;) {
        int n = esp_http_client_read(c, (char*)buf, BUF_SIZE);
        if (n < 0) {
            it->status = ST_FAILED;
            snprintf(it->note, sizeof(it->note), "broke off at %llu MB", (unsigned long long)(got >> 20));
            *retry = true;
            goto done;
        }
        if (n == 0) break;
        if (fwrite(buf, 1, n, out) != (size_t)n) {
            it->status = ST_FAILED;
            snprintf(it->note, sizeof(it->note), "SD card full?");
            goto done;
        }
        got += n;
        int64_t now = esp_timer_get_time();
        if (now - last_draw > 500000) {
            last_draw = now;
            draw(i, got, total > 0 ? (uint64_t)total : got, started);
            if (stop_requested()) {
                it->status = ST_FAILED;
                snprintf(it->note, sizeof(it->note), "stopped");
                keep_going = false;
                goto done;
            }
        }
    }
    if (total > 0 && got != (uint64_t)total) {
        it->status = ST_FAILED;
        snprintf(it->note, sizeof(it->note), "incomplete at %llu MB", (unsigned long long)(got >> 20));
        *retry = true;
        goto done;
    }
    if (fclose(out) != 0) {
        out        = NULL;
        it->status = ST_FAILED;
        snprintf(it->note, sizeof(it->note), "write error");
        goto done;
    }
    out = NULL;
    if (rename(part, it->path) != 0) {
        it->status = ST_FAILED;
        snprintf(it->note, sizeof(it->note), "rename failed");
        goto done;
    }
    it->status = ST_DONE;
    char size[24];
    mb(got, size, sizeof(size));
    int64_t secs = (esp_timer_get_time() - started) / 1000000;
    snprintf(it->note, sizeof(it->note), "%s in %llds", size, (long long)secs);
    ESP_LOGI(TAG, "%s: %s", it->path, it->note);
done:
    if (it->status == ST_FAILED) ESP_LOGW(TAG, "%s: %s", it->path, it->note);
    if (out) fclose(out);  // a .part file stays: the next attempt (or run) goes on from there
    free(buf);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return keep_going;
}

// false: the user stopped
static bool fetch(int i) {
    for (int attempt = 0; attempt < 10; attempt++) {
        bool retry = false;
        if (!fetch_once(i, &retry)) return false;
        if (!retry) return true;
        draw(-1, 0, 0, 0);
        vTaskDelay(pdMS_TO_TICKS(3000));
        if (!net_wait_connected(60000)) break;  // the network task reconnects by itself
    }
    return true;
}

// The end screen: any key goes back to the launcher, the settings key opens the settings first
static void wait_key_and_exit(void (*redraw)(void)) {
    ukey_t k;
    for (;;) {
        if (!ui_get_key(&k, 1000)) continue;
        if (CC_TANMATSU || ui_symbol_index(&k) != 5) break;
        ui_settings_screen();
        redraw();
    }
    bsp_device_restart_to_launcher();
}

static int end_done, end_failed;

static void draw_end(void) {
    draw(-1, 0, 0, 0);
    const theme_t* t = ui_theme();
    char           text[96];
    snprintf(text, sizeof(text), "%d of %d files on the card. Press a key.", end_done, item_count);
    gfx_text(16, GFX_H - UI_FOOTER_H - 36, ui_font(), text, RGB(end_failed ? t->warn : t->accent), -1, GFX_W - 32);
    gfx_present();
}

void app_main(void) {
    nvs_flash_init();  // the launcher keeps the WiFi networks in NVS: never erase it
    if (!gfx_init()) return;
    ui_input_init();
    ui_status_text = status_text;
    struct stat st;
    if (bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd") != ESP_OK || stat("/sd", &st) != 0) {
        ui_message("SD Fetch", "No SD card.");
        bsp_device_restart_to_launcher();
        return;
    }
    if (!load_list() || item_count == 0) {
        ui_message("SD Fetch", "No downloads: put a list in /sd/fetch/fetch.txt, one line per file:\n\n"
                               "<URL> <path on the SD card>\n\n"
                               "for example\nhttp://192.168.1.10:8000/MAIN.MIX /redalert/allied/MAIN.MIX");
        bsp_device_restart_to_launcher();
        return;
    }
    net_start();
    draw(-1, 0, 0, 0);
    if (!net_wait_connected(30000)) {
        ui_message("SD Fetch", "No WiFi. Set up WiFi in the launcher (Settings), then try again.");
        bsp_device_restart_to_launcher();
        return;
    }
    for (int i = 0; i < item_count; i++) {
        if (!fetch(i)) break;
        draw(-1, 0, 0, 0);
    }
    int failed = 0, done = 0;
    for (int i = 0; i < item_count; i++) {
        if (items[i].status == ST_FAILED || items[i].status == ST_CONFLICT || items[i].status == ST_WAIT) failed++;
        else done++;
    }
    ESP_LOGI(TAG, "finished: %d done, %d not", done, failed);
    finished   = true;
    end_done   = done;
    end_failed = failed;
    draw_end();
    wait_key_and_exit(draw_end);
}
