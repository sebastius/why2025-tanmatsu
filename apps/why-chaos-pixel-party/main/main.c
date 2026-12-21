// Chaos Paint Canvas for the WHY2025 badge (Tanmatsu launcher, AppFS app).
// One binary for every badge: at start the user picks PAINTER or BEACON.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "bsp/device.h"
#include "bsp/input.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "app.h"
#include "ble.h"
#include "btstate.h"
#include "edit.h"
#include "gfx.h"
#include "store.h"

static const char* TAG = "cpc";

#ifndef CPC_REVISION
#error "CPC_REVISION comes from release.json via cpc-badge-app/CMakeLists.txt"
#endif

app_t        app;
list_entry_t app_list[LIST_MAX];
int          app_list_n;

static SemaphoreHandle_t lock;
static QueueHandle_t     input;
static bool              pen_down;
static role_t            start_request;  // role chosen: started by the main loop, outside the lock
static int               recent_idx;

void app_lock(void) { xSemaphoreTakeRecursive(lock, portMAX_DELAY); }
void app_unlock(void) { xSemaphoreGiveRecursive(lock); }

void app_message(const char* fmt, ...) {
    app_lock();
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(app.message, sizeof(app.message), fmt, ap);
    va_end(ap);
    app.message_until_ms = (uint32_t)(esp_timer_get_time() / 1000) + 4000;
    app_unlock();
    ESP_LOGI(TAG, "%s", app.message);
}

// ---------------------------------------------------------------- keys
typedef struct {
    bool     nav;    // navigation key (arrows, Enter, Esc, F-keys...) or a character
    int      key;    // bsp_input_navigation_key_t
    char     ch;     // ASCII for characters
    uint32_t mods;
} ukey_t;

// Held arrow keys repeat (the BSP sends a press and a release, no repeats): after 350 ms, every 70 ms.
static int      held_nav;
static uint32_t held_mods;
static int64_t  next_repeat_us;

static bool is_arrow(int n) {
    return n == BSP_INPUT_NAVIGATION_KEY_LEFT || n == BSP_INPUT_NAVIGATION_KEY_RIGHT ||
           n == BSP_INPUT_NAVIGATION_KEY_UP || n == BSP_INPUT_NAVIGATION_KEY_DOWN;
}

static bool get_key(ukey_t* k, uint32_t timeout_ms) {
    bsp_input_event_t e;
    TickType_t        wait = pdMS_TO_TICKS(timeout_ms);
    if (held_nav) {
        int64_t until = next_repeat_us - esp_timer_get_time();
        if (until < 0) until = 0;
        if (until / 1000 < timeout_ms) wait = pdMS_TO_TICKS(until / 1000);
    }
    while (xQueueReceive(input, &e, wait) == pdTRUE) {
        wait = 0;
        if (e.type == INPUT_EVENT_TYPE_NAVIGATION) {
            int n = e.args_navigation.key;
            if (!e.args_navigation.state) {  // released
                if (n == held_nav) held_nav = 0;
                continue;
            }
            // Space also arrives as a character; Super belongs to the launcher.
            if (n == BSP_INPUT_NAVIGATION_KEY_SPACE_L || n == BSP_INPUT_NAVIGATION_KEY_SPACE_M ||
                n == BSP_INPUT_NAVIGATION_KEY_SPACE_R || n == BSP_INPUT_NAVIGATION_KEY_SUPER)
                continue;
            *k = (ukey_t){.nav = true, .key = n, .mods = e.args_navigation.modifiers};
            if (is_arrow(n)) {
                held_nav       = n;
                held_mods      = e.args_navigation.modifiers;
                next_repeat_us = esp_timer_get_time() + 350000;
            } else {
                held_nav = 0;
            }
            return true;
        }
        if (e.type == INPUT_EVENT_TYPE_KEYBOARD && e.args_keyboard.ascii) {
            *k = (ukey_t){.nav = false, .ch = e.args_keyboard.ascii, .mods = e.args_keyboard.modifiers};
            return true;
        }
    }
    if (held_nav && esp_timer_get_time() >= next_repeat_us) {
        next_repeat_us = esp_timer_get_time() + 70000;
        *k             = (ukey_t){.nav = true, .key = held_nav, .mods = held_mods};
        return true;
    }
    return false;
}

static bool is_nav(const ukey_t* k, int n) { return k->nav && k->key == n; }

static bool is_b(const ukey_t* k) { return !k->nav && (k->ch == 'b' || k->ch == 'B'); }

// The Bluetooth switch (0.2.1): the same rule on the start screen, in Painter, in Beacon, in the menu and on the
// Bluetooth screen. It only sends a request; ON / OFF appear when the BLE task has confirmed them (btstate.c).
// Called with the app lock held (recursive).
static void bt_switch(void) {
    switch (bt_switch_action(&app.bt)) {
        case BT_SWITCH_BUSY:
            app_message("Bluetooth is busy (%s): please wait", app.bt.power == BT_STOPPING ? "stopping" : "starting");
            break;
        case BT_SWITCH_OFF:
            app_message("switching Bluetooth off...");
            ble_request(false);
            break;
        case BT_SWITCH_ON:
            app_message(app.bt.power == BT_FAILED ? "trying Bluetooth again..." : "switching Bluetooth on...");
            ble_request(true);
            break;
    }
}

// Back to the launcher. The Bluetooth trace says the run ended normally (see store_bt_trace).
static void exit_to_launcher(void) {
    store_bt_trace("EXIT");
    bsp_device_restart_to_launcher();
}

static void open_screen(screen_t s) {
    if (app.screen != SCREEN_BLUETOOTH && app.screen != SCREEN_BEACON) app.back_screen = app.screen;
    app.screen    = s;
    app.menu_open = false;
}

// ---------------------------------------------------------------- actions
static void push_recent(cpc_rgb_t c) {
    settings_t* s = &app.set;
    int         n = 0;
    cpc_rgb_t   out[RECENT_CUSTOM];
    out[n++] = c;
    for (int i = 0; i < s->recent_count && n < RECENT_CUSTOM; i++)
        if (s->recent_custom[i] != c) out[n++] = s->recent_custom[i];
    memcpy(s->recent_custom, out, sizeof(cpc_rgb_t) * n);
    s->recent_count = (uint8_t)n;
}

static void paint_here(bool erase) {
    int       x = app.cx, y = app.cy;
    uint8_t   op  = (erase || app.erase_mode) ? CPC_OP_ERASE : CPC_OP_PAINT;
    cpc_rgb_t rgb = app_selected_colour(&app);
    if (app.role == ROLE_BEACON) beacon_local_paint(x, y, rgb, op);
    else painter_paint(x, y, rgb, op);
}

static void start_edit(edit_field_t f) {
    app.edit = f;
    edit_begin(f, &app.set, app.edit_buf, sizeof(app.edit_buf));
}

// Saves the editor's text. Invalid input keeps the editor open with a message; nothing is ever shortened.
static void commit_edit(void) {
    char          msg[48];
    cpc_rgb_t     c  = 0;
    edit_status_t st = edit_commit(app.edit, app.edit_buf, &app.set, &c);
    if (st != EDIT_OK) {
        app_message("%s", edit_status_text(st, app.edit, msg, sizeof(msg)));
        return;  // stay in the editor
    }
    if (app.edit == EDIT_HEX) {
        app.custom = c;
        app.sel    = CPC_PALETTE_SIZE;
        push_recent(c);
        recent_idx = 0;
    }
    app.edit = EDIT_NONE;
    settings_save(&app.set);
}

static void edit_key(const ukey_t* k) {
    if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_ESC)) app.edit = EDIT_NONE;
    else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_RETURN)) commit_edit();
    else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_BACKSPACE)) edit_backspace(app.edit_buf);
    else if (!k->nav) {
        edit_status_t st = edit_insert(app.edit, app.edit_buf, sizeof(app.edit_buf), k->ch);
        if (st != EDIT_OK) {  // refused, not silently dropped: say why
            char msg[48];
            app_message("%s", edit_status_text(st, app.edit, msg, sizeof(msg)));
        }
    }
}

static void start_role(role_t r) {
    app_lock();
    app.role          = r;
    app.set.last_role = (uint8_t)r;
    settings_save(&app.set);
    app.venue_token = cpc_venue_token(app.set.venue_id);
    app.screen      = r == ROLE_BEACON ? SCREEN_BEACON : SCREEN_CANVAS;  // the beacon starts on its status
    app.back_screen = SCREEN_CANVAS;
    app.link        = LINK_STARTING;
    app.cx          = ZONE_W / 2;
    app.cy          = ZONE_H / 2;
    if (r == ROLE_BEACON) {
        memcpy(app.zone, app.set.zone, sizeof(app.zone));
    }
    app.now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    app_unlock();
    app_message("starting the radio...");
    app_lock();
    view_draw(&app);
    app_unlock();
    gfx_present();
    if (r == ROLE_BEACON) beacon_start();
    else painter_start();
}

static void menu_action(int item) {
    switch (item) {
        case MENU_ERASE: app.erase_mode = !app.erase_mode; break;
        case MENU_CHOOSE_BEACON:
            if (app.role == ROLE_PAINTER) {
                app.list_open = true;
                app.list_sel  = 0;
            } else {
                app_message("only for painters");
            }
            break;
        case MENU_MODE:
            app.set.select_mode = (uint8_t)((app.set.select_mode + 1) % 3);
            settings_save(&app.set);
            break;
        case MENU_PREFER_THIS:
            if (app.role == ROLE_PAINTER && app.beacon_id) {
                app.set.preferred_beacon = app.beacon_id;
                settings_save(&app.set);
                app_message("preferred beacon: %s", app.zone);
            }
            break;
        case MENU_RESYNC:
            if (app.role == ROLE_PAINTER) painter_resync();
            break;
        case MENU_CLEAR_CUSTOM:
            app.set.recent_count = 0;
            settings_save(&app.set);
            break;
        case MENU_BLUETOOTH: bt_switch(); break;  // F2: details
        case MENU_STATUS:
            if (app.role == ROLE_BEACON) open_screen(SCREEN_BEACON);
            else open_screen(SCREEN_BLUETOOTH);  // the painter's status is on the Bluetooth screen
            break;
        case MENU_EXPORT:
            if (app.role != ROLE_BEACON) {
                app_message("only the beacon keeps the saved drawing of its zone");
            } else {
                char            out[80];
                export_result_t r = store_export_snapshot(app.venue_token, app.zone, out, sizeof(out));
                static const char* why[] = {"", "no SD card found", "no saved drawing yet (saved every 10 s)",
                                            "the saved drawing is damaged: not copied", "writing to the SD card failed"};
                if (r == EXPORT_OK) app_message("saved drawing copied to %s", out);
                else app_message("export: %s", why[r]);
            }
            break;
        case MENU_EXIT: exit_to_launcher(); break;
    }
    if (item != MENU_MODE && item != MENU_ERASE) app.menu_open = false;
}

static void canvas_key(const ukey_t* k) {
    if (app.edit != EDIT_NONE) {
        edit_key(k);
        return;
    }
    if (app.menu_open) {
        if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_UP)) app.menu_sel = (app.menu_sel + MENU_COUNT - 1) % MENU_COUNT;
        else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_DOWN)) app.menu_sel = (app.menu_sel + 1) % MENU_COUNT;
        else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_RETURN) || (!k->nav && k->ch == ' ')) menu_action(app.menu_sel);
        else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_ESC) || is_nav(k, BSP_INPUT_NAVIGATION_KEY_F1)) app.menu_open = false;
        return;
    }
    if (app.list_open) {
        if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_UP) && app.list_sel > 0) app.list_sel--;
        else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_DOWN) && app.list_sel < app_list_n - 1) app.list_sel++;
        else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_RETURN) && app.list_sel < app_list_n) {
            uint32_t id = app_list[app.list_sel].beacon_id;
            if (app.set.select_mode != CPC_SELECT_MANUAL) {
                app.set.select_mode = CPC_SELECT_MANUAL;
                settings_save(&app.set);
            }
            app.list_open = false;
            app_unlock();
            painter_choose(id);
            app_lock();
        } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_ESC)) app.list_open = false;
        return;
    }
    int step = (k->mods & BSP_INPUT_MODIFIER_SHIFT) ? 4 : 1;
    int ox = app.cx, oy = app.cy;
    if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_LEFT)) app.cx -= step;
    else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_RIGHT)) app.cx += step;
    else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_UP)) app.cy -= step;
    else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_DOWN)) app.cy += step;
    if (app.cx < 0) app.cx = 0;
    if (app.cy < 0) app.cy = 0;
    if (app.cx >= ZONE_W) app.cx = ZONE_W - 1;
    if (app.cy >= ZONE_H) app.cy = ZONE_H - 1;
    bool moved = (ox != app.cx || oy != app.cy);

    if (moved) {
        if (pen_down) {
            app_unlock();
            paint_here(false);
            app_lock();
        }
    } else if ((!k->nav && k->ch == ' ') || is_nav(k, BSP_INPUT_NAVIGATION_KEY_RETURN)) {
        app_unlock();
        paint_here(false);
        app_lock();
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_BACKSPACE)) {
        app_unlock();
        paint_here(true);
        app_lock();
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_TAB) || (!k->nav && (k->ch == '.' || k->ch == ']'))) {
        bool back = k->nav && (k->mods & BSP_INPUT_MODIFIER_SHIFT);
        app.sel   = (app.sel + (back ? SLOTS - 1 : 1)) % SLOTS;
        app.erase_mode = false;
    } else if (!k->nav && (k->ch == ',' || k->ch == '[')) {
        app.sel = (app.sel + SLOTS - 1) % SLOTS;
        app.erase_mode = false;
    } else if (!k->nav && k->ch == '#') {
        start_edit(EDIT_HEX);
    } else if (!k->nav && (k->ch == 'c' || k->ch == 'C')) {  // recall recent custom colours
        if (app.set.recent_count) {
            recent_idx = (recent_idx + 1) % app.set.recent_count;
            app.custom = app.set.recent_custom[recent_idx];
            app.sel    = CPC_PALETTE_SIZE;
        } else {
            app_message("no custom colours yet: press # to make one");
        }
    } else if (!k->nav && (k->ch == 'p' || k->ch == 'P')) {
        pen_down = !pen_down;
        app_message(pen_down ? "pen down: moving paints" : "pen up");
    } else if (!k->nav && (k->ch == 'e' || k->ch == 'E')) {
        app.erase_mode = !app.erase_mode;
    } else if (is_b(k)) {
        bt_switch();
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_F2)) {
        open_screen(SCREEN_BLUETOOTH);
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_F3) && app.role == ROLE_BEACON) {
        open_screen(SCREEN_BEACON);
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_F1) || is_nav(k, BSP_INPUT_NAVIGATION_KEY_ESC) ||
               (!k->nav && (k->ch == 'm' || k->ch == 'M'))) {
        app.menu_open = true;
    }
}

// Bluetooth screen: ON / OFF switches the real subsystem (asynchronously); the screen shows what it reports.
static void bluetooth_key(const ukey_t* k) {
    bool toggle = is_nav(k, BSP_INPUT_NAVIGATION_KEY_RETURN) || (!k->nav && k->ch == ' ') || is_b(k);
    bool retry  = !k->nav && (k->ch == 'r' || k->ch == 'R');
    if (toggle) {
        bt_switch();  // also before a role is chosen (0.2.1)
    } else if (retry) {
        if (bt_switch_action(&app.bt) == BT_SWITCH_ON) bt_switch();
        else app_message("nothing to retry: Bluetooth is %s", bt_power_name(app.bt.power));
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_F3) && app.role == ROLE_BEACON) {
        open_screen(SCREEN_BEACON);
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_ESC) || is_nav(k, BSP_INPUT_NAVIGATION_KEY_F2)) {
        app.screen = app.back_screen;
    }
}

// Beacon status screen: C / Enter / Esc canvas, R retry after a failure, F2 Bluetooth.
static void beacon_key(const ukey_t* k) {
    if (is_b(k)) {
        bt_switch();
    } else if (!k->nav && (k->ch == 'r' || k->ch == 'R')) {
        if (bt_switch_action(&app.bt) == BT_SWITCH_ON) bt_switch();
        else app_message("nothing to retry: Bluetooth is %s", bt_power_name(app.bt.power));
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_F2)) {
        open_screen(SCREEN_BLUETOOTH);
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_RETURN) || is_nav(k, BSP_INPUT_NAVIGATION_KEY_ESC) ||
               is_nav(k, BSP_INPUT_NAVIGATION_KEY_F3) || (!k->nav && (k->ch == 'c' || k->ch == 'C' || k->ch == ' '))) {
        app.screen = SCREEN_CANVAS;
    }
}

static void role_key(const ukey_t* k) {
    if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_UP) || is_nav(k, BSP_INPUT_NAVIGATION_KEY_DOWN)) app.role_sel ^= 1;
    else if (!k->nav && k->ch == '1') start_request = ROLE_PAINTER;
    else if (!k->nav && k->ch == '2') start_request = ROLE_BEACON;
    else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_RETURN) || (!k->nav && k->ch == ' '))
        start_request = app.role_sel == 0 ? ROLE_PAINTER : ROLE_BEACON;
    else if (!k->nav && (k->ch == 's' || k->ch == 'S')) {
        app.screen    = SCREEN_SETUP;
        app.setup_sel = 0;
    } else if (is_b(k)) {
        bt_switch();  // the switch itself, not a screen (0.2.1)
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_F2)) {
        open_screen(SCREEN_BLUETOOTH);
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_ESC)) exit_to_launcher();
}

static void setup_key(const ukey_t* k) {
    if (app.edit != EDIT_NONE) {
        edit_key(k);
        return;
    }
    if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_UP)) app.setup_sel = (app.setup_sel + SETUP_COUNT - 1) % SETUP_COUNT;
    else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_DOWN)) app.setup_sel = (app.setup_sel + 1) % SETUP_COUNT;
    else if ((is_nav(k, BSP_INPUT_NAVIGATION_KEY_LEFT) || is_nav(k, BSP_INPUT_NAVIGATION_KEY_RIGHT) ||
              is_nav(k, BSP_INPUT_NAVIGATION_KEY_RETURN)) && app.setup_sel == SETUP_MODE) {
        int d = is_nav(k, BSP_INPUT_NAVIGATION_KEY_LEFT) ? 2 : 1;
        app.set.select_mode = (uint8_t)((app.set.select_mode + d) % 3);
        settings_save(&app.set);
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_RETURN)) {
        switch (app.setup_sel) {
            case SETUP_VENUE: start_edit(EDIT_VENUE); break;
            case SETUP_PASS: start_edit(EDIT_PASS); break;
            case SETUP_ZONE: start_edit(EDIT_ZONE); break;
            case SETUP_NICK: start_edit(EDIT_NICK); break;
            case SETUP_BACK: app.screen = SCREEN_ROLE; break;
        }
    } else if (is_nav(k, BSP_INPUT_NAVIGATION_KEY_ESC)) app.screen = SCREEN_ROLE;
}

// ---------------------------------------------------------------- main
void app_main(void) {
    lock = xSemaphoreCreateRecursiveMutex();
    nvs_flash_init();  // the launcher keeps its WiFi networks in NVS: never erase it
    if (!gfx_init()) {
        ESP_LOGE(TAG, "display init failed");
        bsp_device_restart_to_launcher();
        return;
    }
    bsp_input_get_queue(&input);
    settings_load(&app.set);
    app.device_id = store_device_id();
    snprintf(app.version, sizeof(app.version), "%.31s (revision %d)", esp_app_get_description()->version, CPC_REVISION);
    cpc_palette_default(app.palette);
    app.custom   = app.set.recent_count ? app.set.recent_custom[0] : CPC_RGB(0xFF, 0x88, 0x00);
    app.role_sel = app.set.last_role == ROLE_BEACON ? 1 : 0;
    app.screen   = SCREEN_ROLE;
    cpc_canvas_init(&app.view, ZONE_W, ZONE_H, CPC_BACKGROUND);
    if (!store_mount()) app_message("internal storage not available: artwork is not saved");
    // How did the previous run end? A trace that stops in a step means a crash or hang during that step.
    char prev[64];
    if (store_bt_trace_read(prev, sizeof(prev)) && strncmp(prev, "EXIT", 4) != 0 && strncmp(prev, "OFF", 3) != 0) {
        if (strncmp(prev, "ON", 2) == 0)
            snprintf(app.bt.previous, sizeof(app.bt.previous), "previous run ended with Bluetooth on (power off or crash)");
        else  // "STARTING 5 BLE controller enable (C6)": crash or hang in that step
            snprintf(app.bt.previous, sizeof(app.bt.previous), "previous run stopped in: %.50s", prev);
        ESP_LOGW(TAG, "%s", app.bt.previous);
    }
    store_bt_trace("EXIT");  // nothing running yet
    ble_init();              // BLE task ready: Bluetooth can be switched before a role is chosen (0.2.1)
    ESP_LOGI(TAG, "Chaos Pixel Party %s, badge %08lx", app.version, (unsigned long)app.device_id);

    uint32_t last_tick = 0;
    for (;;) {
        ukey_t k;
        bool  got = get_key(&k, 40);
        app_lock();
        app.now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (got) {
            switch (app.screen) {
                case SCREEN_ROLE: role_key(&k); break;
                case SCREEN_SETUP: setup_key(&k); break;
                case SCREEN_CANVAS: canvas_key(&k); break;
                case SCREEN_BLUETOOTH: bluetooth_key(&k); break;
                case SCREEN_BEACON: beacon_key(&k); break;
            }
        }
        view_draw(&app);
        app_unlock();
        gfx_present();
        if (start_request != ROLE_NONE) {
            role_t r      = start_request;
            start_request = ROLE_NONE;
            start_role(r);
        }
        uint32_t t = (uint32_t)(esp_timer_get_time() / 1000);
        if (t - last_tick > 500) {
            last_tick = t;
            // every screen: the status screens need fresh checks too
            if (app.role == ROLE_BEACON) beacon_tick(t);
            if (app.role == ROLE_PAINTER) painter_tick(t);
        }
    }
}
