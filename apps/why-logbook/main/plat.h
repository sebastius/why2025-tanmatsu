// What the app needs from the device. Two implementations: plat_badge.c (and net.c, web.c) on the badges,
// host/plat_host.c on a PC, for tests without a badge.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "device.h"

// ---- keys ----

typedef enum {
    K_NONE,
    K_CHAR,  // cp
    K_ESC, K_ENTER, K_TAB, K_BACKSPACE, K_DELETE,
    K_LEFT, K_RIGHT, K_UP, K_DOWN, K_HOME, K_END, K_PGUP, K_PGDN,
    // The symbol keys: F1-F6 on both badges and on a USB keyboard
    K_CROSS, K_TRIANGLE, K_SQUARE, K_CIRCLE, K_CLOUD, K_DIAMOND,
} key_code_t;

#define MOD_SHIFT 1
#define MOD_CTRL  2
#define MOD_ALT   4

typedef struct {
    key_code_t code;
    uint32_t   cp;    // K_CHAR
    uint8_t    mods;  // MOD_*
} key_ev_t;

bool plat_init(void);                           // display, keys, storage
void plat_present(const uint16_t* canvas);      // GFX_W x GFX_H, RGB565
bool plat_key(key_ev_t* k, int timeout_ms);     // with auto-repeat; false = nothing
bool plat_key_waiting(void);                    // a key is there already: no need to draw first
void plat_exit(void);                           // back to the launcher
int64_t plat_ms(void);
void plat_sleep(int ms);
uint32_t plat_random(void);
void* plat_alloc(size_t size);                  // large memory (PSRAM), zeroed; release with free()
void* plat_realloc(void* p, size_t size);
void plat_lock(void);                           // the files: the app and the sync task (recursive)
void plat_unlock(void);
bool plat_task(void (*fn)(void*), const char* name, int stack);
int  plat_battery(void);                        // percent, -1 = unknown
bool plat_set_time(int64_t unix_time);

// Where things are: the notes (SD card, or the internal flash without a card), and the settings
const char* plat_notes_dir(void);
const char* plat_config_dir(void);
bool        plat_on_sd(void);

// Brightness of the display or the keyboard in percent; -1: this badge cannot do it, -2: only after plat_brightness_prepare(), which starts
// the radio (on the WHY2025 badge the ESP32-C6 drives the backlight) and can take seconds.
int  plat_brightness_get(bool keyboard);
void plat_brightness_prepare(void);
bool plat_brightness_set(bool keyboard, int percent);

// The launcher's theme settings (NVS, namespace "system")
typedef struct {
    uint32_t base, accent;  // 0xFFRRGGBB, 0 = automatic
    bool     dark;
    uint8_t  style;    // 0 none, 1 terminal, 2 neon, 3 amber (WHY2025)
    uint8_t  pattern;  // 0 plain, 1 hexagons, 2 cyberdeck, 3 grid, 4 front panel
} launcher_theme_t;
void plat_launcher_theme(launcher_theme_t* out);

// ---- network ----

typedef enum { NET_OFF, NET_STARTING, NET_CONNECTING, NET_CONNECTED, NET_FAILED, NET_NO_RADIO, NET_OWN } net_state_t;
net_state_t net_state(void);
void        net_start(void);               // connect to a network saved in the launcher, in the background
bool        net_wait(int timeout_ms);      // true = connected
bool        net_own_start(void);           // the badge's own WiFi network
void        net_own_stop(void);
const char* net_own_ssid(void);
const char* net_own_password(void);
const char* net_address(void);             // "192.168.1.23"

bool        web_start(void);               // the web page (web.c)
void        web_stop(void);
const char* web_code(void);                // the code to log in with
int         web_changes(void);             // goes up when the page changed a note

// One HTTP request for the WebDAV client. Returns the status, or < 0.
typedef struct {
    const char* method;
    const char* url;
    const char* user;
    const char* password;
    const char* headers[6];  // name, value, name, value, ...; NULL ends it
    const char* body;
    size_t      body_len;
    size_t      max_reply;
    // out
    char*  reply;            // plat_alloc, NUL-terminated; the caller frees it
    size_t reply_len;
    char   etag[96];
} http_req_t;
int http_request(http_req_t* r);
