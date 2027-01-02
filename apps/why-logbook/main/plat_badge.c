// The device: display, keys, storage, the launcher's settings. WiFi is in net.c.
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include "app.h"
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "bsp/power.h"
#include "bsp/rtc.h"
#include "bsp/storage.h"
#include "driver/ppa.h"
#ifdef LOGBOOK_TEST
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#endif
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "selfreg.h"

static const char* TAG = "logbook";
#define SLUG "com.github.sebastius.logbook"

static SemaphoreHandle_t   files;
static bool                sd;
static QueueHandle_t       events;
static uint16_t *          fb_front, *fb_back;
static size_t              panel_w, panel_h;
static ppa_client_handle_t ppa;
static const uint16_t*     shown;
static int64_t             last_flip;

// ---- small things ----

int64_t  plat_ms(void) { return esp_timer_get_time() / 1000; }
void     plat_sleep(int ms) { vTaskDelay(pdMS_TO_TICKS(ms) + 1); }
uint32_t plat_random(void) { return esp_random(); }
void*    plat_alloc(size_t n) { return heap_caps_calloc(1, n ? n : 1, MALLOC_CAP_SPIRAM); }
void*    plat_realloc(void* p, size_t n) { return heap_caps_realloc(p, n ? n : 1, MALLOC_CAP_SPIRAM); }
void     plat_lock(void) { xSemaphoreTakeRecursive(files, portMAX_DELAY); }
void     plat_unlock(void) { xSemaphoreGiveRecursive(files); }

typedef struct {
    void (*fn)(void*);
} start_t;
static void run(void* arg) {
    start_t s = *(start_t*)arg;
    free(arg);
    s.fn(NULL);
    vTaskDelete(NULL);
}
bool plat_task(void (*fn)(void*), const char* name, int stack) {
    start_t* s = malloc(sizeof(start_t));
    if (!s) return false;
    s->fn = fn;
    if (xTaskCreatePinnedToCore(run, name, stack, s, 4, NULL, 1) == pdPASS) return true;
    ESP_LOGE(TAG, "no room for task %s", name);
    free(s);
    return false;
}

int plat_battery(void) {
    static int     last = -1;
    static int64_t next;
    if (plat_ms() < next) return last;
    next                                 = plat_ms() + 10000;
    bsp_power_battery_information_t info = {0};
    last                                 = -1;
    if (bsp_power_get_battery_information(&info) == ESP_OK && info.battery_available) {
        last = (int)(info.remaining_percentage + 0.5);
        if (last < 0 || last > 100) last = -1;
    }
    return last;
}

bool plat_set_time(int64_t t) {
    struct timeval tv = {.tv_sec = t};
    bsp_rtc_set_time(t);  // not on every badge
    return settimeofday(&tv, NULL) == 0;
}

#ifdef LOGBOOK_TEST
#define FOLDER "logbook-test"  // tests stay away from the real notes
#else
#define FOLDER "logbook"
#endif
const char* plat_notes_dir(void) { return sd ? "/sd/" FOLDER : "/int/" FOLDER; }
const char* plat_config_dir(void) { return "/int/" FOLDER; }
bool        plat_on_sd(void) { return sd; }

// ---- the launcher's settings ----

static void setting_u32(nvs_handle_t h, const char* key, uint32_t* out) {
    uint8_t b;
    if (nvs_get_u32(h, key, out) != ESP_OK && nvs_get_u8(h, key, &b) == ESP_OK) *out = b;
}

void plat_launcher_theme(launcher_theme_t* out) {
#if ON_TANMATSU
    uint32_t base = 0, accent = 0, dark = 1, style = 0, pattern = 1;
#else
    uint32_t base = 0, accent = 0, dark = 1, style = 1, pattern = 4;
#endif
    nvs_handle_t h;
    if (nvs_open("system", NVS_READONLY, &h) == ESP_OK) {
        setting_u32(h, "theme.base", &base);
        setting_u32(h, "theme.accent", &accent);
        setting_u32(h, "theme.dark", &dark);
        setting_u32(h, "theme.style", &style);
        setting_u32(h, "theme.pattern", &pattern);
        nvs_close(h);
    }
    if (ON_TANMATSU) style = 0;
    *out = (launcher_theme_t){.base = base, .accent = accent, .dark = dark, .style = style, .pattern = pattern};
}

static void timezone(void) {
    char         tz[64] = "CET-1CEST,M3.5.0,M10.5.0/3";
    size_t       n      = sizeof(tz);
    nvs_handle_t h;
    if (nvs_open("system", NVS_READONLY, &h) == ESP_OK) {
        char s[64];
        if (nvs_get_str(h, "tz", s, &n) == ESP_OK && s[0]) strcpy(tz, s);
        nvs_close(h);
    }
    setenv("TZ", tz, 1);
    tzset();
}

// ---- brightness ----

static int     bright[2];       // display, keyboard
static int64_t bright_next[2];  // when to ask again: on the WHY2025 badge it is a question to the radio

int plat_brightness_get(bool keyboard) {
    if (plat_ms() < bright_next[keyboard]) return bright[keyboard];
    uint8_t   percent = 0;
    esp_err_t res     = keyboard ? bsp_input_get_backlight_brightness(&percent) : bsp_display_get_backlight_brightness(&percent);
    bright[keyboard]  = res == ESP_OK ? percent : res == ESP_ERR_INVALID_STATE ? -2 : -1;
    bright_next[keyboard] = plat_ms() + (bright[keyboard] == -1 ? 5000 : 1000);
    return bright[keyboard];
}

bool plat_brightness_set(bool keyboard, int percent) {
    esp_err_t res = keyboard ? bsp_input_set_backlight_brightness(percent) : bsp_display_set_backlight_brightness(percent);
    if (res != ESP_OK) return false;
    bright[keyboard]      = percent;
    bright_next[keyboard] = plat_ms() + 1000;
    return true;
}

// ---- display ----

static bool display_init(void) {
    bsp_configuration_t cfg = {.display = {.requested_color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB, .num_fbs = 2}};
    if (bsp_device_initialize(&cfg) != ESP_OK) return false;
    bsp_display_color_format_t fmt;
    bsp_display_get_parameters(&panel_w, &panel_h, &fmt, NULL);
    esp_lcd_panel_handle_t panel;
    if (bsp_display_get_panel(&panel) != ESP_OK ||
        esp_lcd_dpi_panel_get_frame_buffer(panel, 2, (void**)&fb_front, (void**)&fb_back) != ESP_OK)
        return false;
    ppa_client_config_t pc = {.oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1};
    return ppa_register_client(&pc, &ppa) == ESP_OK;
}

void plat_present(const uint16_t* c) {
    shown = c;
    ppa_srm_rotation_angle_t r;
    switch (bsp_display_get_rotation()) {
        case BSP_DISPLAY_ROTATION_90: r = PPA_SRM_ROTATION_ANGLE_90; break;
        case BSP_DISPLAY_ROTATION_180: r = PPA_SRM_ROTATION_ANGLE_180; break;
        case BSP_DISPLAY_ROTATION_270: r = PPA_SRM_ROTATION_ANGLE_270; break;
        default: r = PPA_SRM_ROTATION_ANGLE_0; break;
    }
    // The panel switches at its next frame: do not draw in what it still shows
    int64_t since = esp_timer_get_time() - last_flip;
    if (since < 20000) vTaskDelay(pdMS_TO_TICKS((20000 - since) / 1000 + 1));
    esp_cache_msync((void*)c, GFX_W * GFX_H * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    ppa_srm_oper_config_t op = {
        .in  = {.buffer = c, .pic_w = GFX_W, .pic_h = GFX_H, .block_w = GFX_W, .block_h = GFX_H,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .out = {.buffer = fb_back, .buffer_size = panel_w * panel_h * 2, .pic_w = panel_w, .pic_h = panel_h,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = r,
        .scale_x        = 1,
        .scale_y        = 1,
        .mode           = PPA_TRANS_MODE_BLOCKING,
    };
    if (ppa_do_scale_rotate_mirror(ppa, &op) != ESP_OK) return;
    bsp_display_blit(0, 0, panel_w, panel_h, fb_back);
    last_flip     = esp_timer_get_time();
    uint16_t* tmp = fb_front;
    fb_front      = fb_back;
    fb_back       = tmp;
}

// ---- keys ----

#define REPEAT_DELAY 450000
#define REPEAT_RATE  45000
// The BSP reports a key's press and release as a scancode, and its meaning just before or after that
static key_ev_t last_key;
static int64_t  last_time, held_time, next_repeat;
static uint32_t held;

static bool repeating(void) {
    int64_t d = last_time - held_time;
    return held && last_key.code && d > -40000 && d < 40000;
}

static uint8_t mods_of(uint32_t m) {
    return (m & BSP_INPUT_MODIFIER_SHIFT ? MOD_SHIFT : 0) | (m & BSP_INPUT_MODIFIER_CTRL ? MOD_CTRL : 0) |
           (m & BSP_INPUT_MODIFIER_ALT_L ? MOD_ALT : 0);
}

static key_code_t nav(bsp_input_navigation_key_t n, bool fn) {
    switch (n) {
        case BSP_INPUT_NAVIGATION_KEY_ESC: return K_ESC;
        case BSP_INPUT_NAVIGATION_KEY_LEFT: return fn ? K_HOME : K_LEFT;
        case BSP_INPUT_NAVIGATION_KEY_RIGHT: return fn ? K_END : K_RIGHT;
        case BSP_INPUT_NAVIGATION_KEY_UP: return fn ? K_PGUP : K_UP;
        case BSP_INPUT_NAVIGATION_KEY_DOWN: return fn ? K_PGDN : K_DOWN;
        case BSP_INPUT_NAVIGATION_KEY_HOME: return K_HOME;
        case BSP_INPUT_NAVIGATION_KEY_END: return K_END;
        case BSP_INPUT_NAVIGATION_KEY_PGUP: return K_PGUP;
        case BSP_INPUT_NAVIGATION_KEY_PGDN: return K_PGDN;
        case BSP_INPUT_NAVIGATION_KEY_RETURN: return K_ENTER;
        case BSP_INPUT_NAVIGATION_KEY_TAB: return K_TAB;
        case BSP_INPUT_NAVIGATION_KEY_BACKSPACE: return fn ? K_DELETE : K_BACKSPACE;
        case BSP_INPUT_NAVIGATION_KEY_F1: return K_CROSS;
        case BSP_INPUT_NAVIGATION_KEY_F2: return K_TRIANGLE;
        case BSP_INPUT_NAVIGATION_KEY_F3: return K_SQUARE;
        case BSP_INPUT_NAVIGATION_KEY_F4: return K_CIRCLE;
        case BSP_INPUT_NAVIGATION_KEY_F5: return K_CLOUD;
        case BSP_INPUT_NAVIGATION_KEY_F6: return K_DIAMOND;
        default: return K_NONE;
    }
}

static bool got(key_ev_t* k, int64_t now) {
    last_key    = *k;
    last_time   = now;
    next_repeat = 0;
    return true;
}

static bool modifier(uint32_t sc) {
    return sc == BSP_INPUT_SCANCODE_LEFTSHIFT || sc == BSP_INPUT_SCANCODE_RIGHTSHIFT || sc == BSP_INPUT_SCANCODE_LEFTCTRL ||
           sc == BSP_INPUT_SCANCODE_LEFTALT || sc == BSP_INPUT_SCANCODE_ESCAPED_RALT ||
           sc == BSP_INPUT_SCANCODE_ESCAPED_LEFTMETA || sc == BSP_INPUT_SCANCODE_FN;
}

#ifdef LOGBOOK_TEST
static QueueHandle_t test_keys;
extern int           ui_ms, ui_present_ms;
#endif

static bool translate(const bsp_input_event_t* e, key_ev_t* k) {
    int64_t now = esp_timer_get_time();
    *k          = (key_ev_t){0};
    if (e->type == INPUT_EVENT_TYPE_SCANCODE) {
        uint32_t sc  = e->args_scancode.scancode & ~(uint32_t)BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
        bool     rel = e->args_scancode.scancode & BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
        if (modifier(sc)) return false;
        if (rel) {
            if (sc == held) held = 0;
            return false;
        }
        held        = sc;
        held_time   = now;
        next_repeat = 0;
        if (sc != BSP_INPUT_SCANCODE_ESCAPED_GREY_DEL) return false;
        k->code = K_DELETE;  // on a USB keyboard; it has no navigation event
        return got(k, now);
    }
    if (e->type == INPUT_EVENT_TYPE_NAVIGATION && e->args_navigation.state) {
        k->code = nav(e->args_navigation.key, e->args_navigation.modifiers & BSP_INPUT_MODIFIER_FUNCTION);
        k->mods = mods_of(e->args_navigation.modifiers);
        return k->code && got(k, now);
    }
    if (e->type == INPUT_EVENT_TYPE_KEYBOARD) {
        const char* s = e->args_keyboard.utf8;
        k->code       = K_CHAR;
        k->mods       = mods_of(e->args_keyboard.modifiers);
        k->cp         = s[0] ? utf8_next(&s) : (uint8_t)e->args_keyboard.ascii;
        if (k->cp && k->cp < 27 && k->mods & MOD_CTRL) k->cp += 96;
        return k->cp >= 32 && k->cp != 127 && got(k, now);
    }
    if (e->type == INPUT_EVENT_TYPE_ACTION && e->args_action.type == BSP_INPUT_ACTION_TYPE_ROTATION && shown)
        plat_present(shown);  // the badge was turned
    return false;
}

bool plat_key_waiting(void) {
#ifdef LOGBOOK_TEST
    if (test_keys && uxQueueMessagesWaiting(test_keys)) return true;
#endif
    bsp_input_event_t e;  // a key let go waits here as well: that does not count
    return xQueuePeek(events, &e, 0) == pdTRUE && (e.type == INPUT_EVENT_TYPE_KEYBOARD || (e.type == INPUT_EVENT_TYPE_NAVIGATION && e.args_navigation.state));
}

bool plat_key(key_ev_t* k, int timeout_ms) {
    int64_t end = esp_timer_get_time() + timeout_ms * 1000ll;
    for (;;) {
#ifdef LOGBOOK_TEST
        if (test_keys && xQueueReceive(test_keys, k, 0) == pdTRUE) return true;
#endif
        bsp_input_event_t e;
        // What waits comes first: a key let go while the app was busy must not repeat
        if (xQueueReceive(events, &e, 0) == pdTRUE) {
            if (translate(&e, k)) return true;
            continue;
        }
        int64_t now = esp_timer_get_time(), until = end;
        if (repeating()) {
            if (!next_repeat) next_repeat = held_time + REPEAT_DELAY;
            if (now >= next_repeat) {
                next_repeat = now + REPEAT_RATE;
                *k          = last_key;
                return true;
            }
            if (next_repeat < until) until = next_repeat;
        }
        if (now >= end) return false;
#ifdef LOGBOOK_TEST
        if (until > now + 20000) until = now + 20000;
#endif
        xQueuePeek(events, &e, pdMS_TO_TICKS((until - now) / 1000) + 1);
    }
}

// ---- tests over the serial console: tools/logbook_test.py ----

#ifdef LOGBOOK_TEST
static void test_task(void* arg) {
    static char line[300];
    int         n = 0;
    for (;;) {
        char c;
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
        if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) != 1) continue;
#else
        if (uart_read_bytes(UART_NUM_0, &c, 1, portMAX_DELAY) != 1) continue;
#endif
        if (c != '\n' && c != '\r') {
            if (n < (int)sizeof(line) - 1) line[n++] = c;
            continue;
        }
        line[n] = 0;
        n       = 0;
        int code, mods = 0;
        if (!strcmp(line, "@@S")) shot_serial();
        else if (!strcmp(line, "@@Q")) bsp_device_restart_to_launcher();
        else if (!strcmp(line, "@@M"))
            printf("\n@@M internal %u (largest %u, lowest %u), PSRAM %u, drawing %d ms + %d\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                   (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), ui_ms, ui_present_ms);
        else if (sscanf(line, "@@K %d %d", &code, &mods) >= 1) {
            key_ev_t k = {.code = code, .mods = mods};
            xQueueSend(test_keys, &k, pdMS_TO_TICKS(1000));
        } else if (!strncmp(line, "@@T", 3)) {
            int m = atoi(line + 3);
            const char* p = strchr(line, ' ');
            for (p = p ? p + 1 : ""; *p;) {
                key_ev_t k = {.code = K_CHAR, .cp = utf8_next(&p), .mods = m};
                xQueueSend(test_keys, &k, pdMS_TO_TICKS(1000));
            }
        }
    }
}
#endif

// ---- start and end ----

bool plat_init(void) {
    files = xSemaphoreCreateRecursiveMutex();
    // The launcher keeps its settings and the WiFi networks here: never erase it
    if (nvs_flash_init() != ESP_OK) ESP_LOGE(TAG, "no NVS");
    if (!files || !display_init()) {
        ESP_LOGE(TAG, "no display");
        return false;
    }
    bsp_input_get_queue(&events);
    timezone();
    if (!clock_ok()) bsp_rtc_update_time();
    // Mounting never formats
    bool internal = bsp_storage_mount(BSP_STORAGE_TYPE_INTERNAL, "/int") == ESP_OK;
    struct stat st;
    sd = bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd") == ESP_OK && stat("/sd", &st) == 0;
    if (internal) {
        mkdir(plat_config_dir(), 0755);
        selfreg(SLUG);
    }
#ifdef LOGBOOK_TEST
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    usb_serial_jtag_driver_config_t console = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    usb_serial_jtag_driver_install(&console);
    usb_serial_jtag_vfs_use_driver();
#else
    uart_driver_install(UART_NUM_0, 1024, 0, 0, NULL, 0);
    uart_vfs_dev_use_driver(UART_NUM_0);
#endif
    test_keys = xQueueCreate(64, sizeof(key_ev_t));
    xTaskCreatePinnedToCore(test_task, "test", 16384, NULL, 3, NULL, 1);
#endif
    ESP_LOGI(TAG, "Logbook " VERSION ", notes in %s", plat_notes_dir());
    return true;
}

void plat_exit(void) {
    bsp_device_restart_to_launcher();
    for (;;) vTaskDelay(1000);
}
