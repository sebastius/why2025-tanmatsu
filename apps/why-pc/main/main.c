// SPDX-FileCopyrightText: 2026 Sebastian
// SPDX-License-Identifier: MIT
//
// A PC on the WHY2025 badge (and the Tanmatsu): tab5-pc's build of tiny386 (yejun/tab5-pc, MIT; tiny386 by Chunhui
// He, BSD-3-Clause) with this file as its platform in place of the Tab5's sketch: the badge-bsp for the keyboard and
// the SD card, the port kit (annejan/tanmatsu-port-kit) for the picture.
//
// - The SD card is mounted at /sdcard, as on the Tab5. The machine is /pc/tiny386.ini on the card (its disks in /pc);
//   without it, a card made for the Tab5 (tiny386.ini at its root, from tab5-pc's tools/make_sdcard.py) starts too.
// - Core 1 runs the PC flat out. Core 0 looks 30 times a second whether the VGA's picture changed and if so has
//   tiny386 draw it into a 720 x 480 buffer, which the PPA scales onto the panel at 4:3.
// - The badge's keys go to the PC's PS/2 keyboard as the PC scancodes the badge-bsp reports.
// - USB keyboards and mice on the bottom USB-C port (the port kit's tpk_badge_hid; a hub works, but the badge gives
//   the port no 5 V, so the hub needs its own power): a keyboard arrives as the same scancodes as the badge's own, a
//   mouse becomes the PC's PS/2 mouse.

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "bsp/power.h"
#include "badge_hid_host.h"
#include "usb/usb_host.h"
#include "bsp/storage.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"
// tab5-pc's build settings for the core, first: pc.h must see what the core files saw
#include "tab5_config.h"
#include "pc.h"
#include "tpk_audio.h"
#include "tpk_display.h"

static char const TAG[] = "pc";

#define SD_ROOT "/sdcard"
#define EMU_W   720  // tiny386's frame buffer (the VGA's picture, centred in it)
#define EMU_H   480

static PC*       pc       = NULL;
static uint16_t* emu_fb   = NULL;
static PCConfig  conf;
static uint8_t*  vga_shadow;
static size_t    vga_shadow_size;

// tab5-pc's additions to tiny386 (firmware/tab5_386/src)
uint32_t t386_vga_frame_hash(VGAState* s);
void     t386_vga_snapshot(VGAState* s, uint8_t* shadow, size_t shadow_size);
int      t386_vga_picture(VGAState* s, int* w, int* h);
extern VGAState* t386_vga;
void             t386_vga_fw_update(void);
void             t386_lfb_hooks(void);
extern void (*t386_shutdown)(void);
int t386_vga_text(VGAState* s, void (*out)(const char*));

// ---- input: queued here, delivered by core 1 between steps (the PC's keyboard controller is core 1's) ----

typedef struct {
    int16_t code;
    int8_t  down;
} pc_key_t;
static QueueHandle_t keys;

// The USB mouse: movement added up on core 0, handed to the PC's PS/2 mouse by core 1
static portMUX_TYPE mouse_lock = portMUX_INITIALIZER_UNLOCKED;
static int          mouse_dx, mouse_dy, mouse_dz, mouse_buttons;
static bool         mouse_pending;

// The PC halted (HLT, or a loop that only waits): sleep a tick when the timer is slow and no key waits
void t386_halt_wait(void) {
    if (pc != NULL && uxQueueMessagesWaiting(keys) == 0 && !mouse_pending) {
        int count = pit_get_initial_count(pc->pit, 0);
        if ((count ? count : 0x10000) >= 3579) {  // 3 ms at 1.193182 MHz
            vTaskDelay(1);
            return;
        }
    }
    usleep(1);
}

static void input_task(void* arg) {
    QueueHandle_t queue = NULL;
    bsp_input_get_queue(&queue);
    for (;;) {
        bsp_input_event_t event;
        if (queue == NULL || xQueueReceive(queue, &event, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        // The power button: back to the launcher (the PC's disks are written as it runs, nothing is pending)
        if (event.type == INPUT_EVENT_TYPE_ACTION && event.args_action.type == BSP_INPUT_ACTION_TYPE_POWER_BUTTON &&
            event.args_action.state) {
            ESP_LOGI(TAG, "power button: to the launcher");
            tpk_audio_stop();
            bsp_device_restart_to_launcher();
        }
        if (event.type != INPUT_EVENT_TYPE_SCANCODE) {
            continue;
        }
        uint32_t    sc = event.args_scancode.scancode;
        pc_key_t k  = {
             .code = (int16_t)(sc & ~(uint32_t)BSP_INPUT_SCANCODE_RELEASE_MODIFIER),
             .down = (sc & BSP_INPUT_SCANCODE_RELEASE_MODIFIER) ? 0 : 1,
        };
        if (k.code == 0) {
            continue;
        }
        if (xQueueSend(keys, &k, 0) != pdTRUE) {
            ESP_LOGW(TAG, "key queue full, key dropped");
        }
    }
}

static void input_deliver(void) {
    pc_key_t k;
    while (xQueueReceive(keys, &k, 0) == pdTRUE) {
        ps2_put_keycode(pc->kbd, k.down, (uint16_t)k.code);
    }
    if (mouse_pending) {
        taskENTER_CRITICAL(&mouse_lock);
        int dx = mouse_dx, dy = mouse_dy, dz = mouse_dz, buttons = mouse_buttons;
        mouse_dx = mouse_dy = mouse_dz = 0;
        mouse_pending = false;
        taskEXIT_CRITICAL(&mouse_lock);
        ps2_mouse_event(pc->mouse, dx, dy, dz, buttons);
    }
}

// The bottom USB-C port as USB host: keyboards straight into the BSP's queue (input_task takes them from there),
// mice read here every tick
static void usb_task(void* arg) {
    (void)arg;
    if (bsp_power_set_usb_host_boost_enabled(true) != ESP_OK) {
        ESP_LOGW(TAG, "USB host: the port can't be switched to the P4");
        vTaskDelete(NULL);
        return;
    }
    QueueHandle_t queue = NULL;
    bsp_input_get_queue(&queue);
    esp_err_t err = badge_hid_init(queue);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "USB host failed: %s", esp_err_to_name(err));
        bsp_power_set_usb_host_boost_enabled(false);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "USB host started (keyboard, mouse; a hub needs its own power)");

    uint32_t sequence = 0;
    int      last_x = 0, last_y = 0, last_scroll = 0;
    bool     seen = false;
    int      ticks = 0, last_devices = -1;
    for (;;) {
        vTaskDelay(1);
        if (++ticks % 100 == 0) {  // once a second: log what is plugged in, when it changes
            usb_host_lib_info_t info = {0};
            usb_host_lib_info(&info);
            if (info.num_devices != last_devices) {
                ESP_LOGI(TAG, "USB devices: %d", info.num_devices);
                last_devices = info.num_devices;
            }
        }
        badge_hid_state_t state;
        badge_hid_get_state(&state);
        if (!state.mouse_seen || state.sequence == sequence) {
            continue;
        }
        sequence = state.sequence;
        if (!seen) {
            ESP_LOGI(TAG, "USB mouse: %s %s", state.manufacturer, state.product);
            seen = true;
        }
        {
            // HID and the PS/2 mouse agree on the buttons (left, right, middle) and on y (down is more); a wheel
            // turned away from you is more in HID and less on the PS/2 mouse
            taskENTER_CRITICAL(&mouse_lock);
            mouse_dx += state.mouse_x - last_x;
            mouse_dy += state.mouse_y - last_y;
            mouse_dz -= state.mouse_scroll - last_scroll;
            mouse_buttons = state.mouse.buttons.val & 7;
            mouse_pending = true;
            taskEXIT_CRITICAL(&mouse_lock);
        }
        last_x = state.mouse_x;
        last_y = state.mouse_y;
        last_scroll = state.mouse_scroll;
    }
}

// ---- picture ----

// tiny386's redraw callback: its whole buffer, the picture centred in it
static void redraw(void* opaque, int x, int y, int w, int h) {
    (void)opaque;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    static int shown_w = 0, shown_h = 0;
    int        pw, ph;
    if (!t386_vga_picture(pc->vga, &pw, &ph) || pw > EMU_W || ph > EMU_H || pw <= 0 || ph <= 0) {
        pw = EMU_W;
        ph = EMU_H;
    }
    if (pw != shown_w || ph != shown_h) {
        // A monitor showed every mode at 4:3: 640 x 400 and 320 x 200 have pixels 1.2 times as tall as wide
        tpk_display_present_wait();
        tpk_display_set_pixel_aspect((3.0f / 4.0f) / ((float)ph / (float)pw));
        tpk_display_set_picture_size(pw, ph);
        tpk_display_set_picture_stride(EMU_W);
        shown_w = pw;
        shown_h = ph;
        ESP_LOGI(TAG, "picture %d x %d", pw, ph);
    }
    const uint16_t* pic = emu_fb + ((EMU_H - ph) / 2) * EMU_W + (EMU_W - pw) / 2;
    tpk_display_present(pic);  // (waits: tiny386 draws into the same buffer next time)
}

static void display_task(void* arg) {
    uint32_t   last_hash = 0;
    TickType_t wake      = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(33));
        uint32_t hash = t386_vga_frame_hash(pc->vga);
        if (hash == last_hash) {
            continue;
        }
        last_hash = hash;
        if (vga_shadow != NULL) {
            t386_vga_snapshot(pc->vga, vga_shadow, vga_shadow_size);
        }
        vga_refresh(pc->vga, redraw, NULL, pc->full_update != 0);
        if (pc->full_update == 2) {
            pc->full_update = 0;
        }
    }
}

// ---- sound: the PC speaker, Sound Blaster 16 and AdLib, mixed by tiny386 at 44.1 kHz, 16-bit stereo ----

// The kit's audio task (core 0) asks for a block: the mixer at the sound's real pace also drains the Sound Blaster's
// buffer, and programs wait for the interrupt that follows (tab5-pc audio.h)
static void audio_fill(int16_t* samples, int frames) {
    const int chunk = MIXER_BUF_LEN / 2;  // stereo frames a mixer call can take
    for (int i = 0; i < frames; i += chunk) {
        int n = frames - i < chunk ? frames - i : chunk;
        mixer_callback(pc, (uint8_t*)(samples + 2 * i), n * 4);
    }
}

// ---- the PC ----

static bool file_exists(const char* path) {
    FILE* f = fopen(path, "rb");
    if (f != NULL) {
        fclose(f);
    }
    return f != NULL;
}

static void load_config(bool have_sd) {
    memset(&conf, 0, sizeof(conf));
    conf.mem_size      = 16 * 1024 * 1024;
    conf.vga_mem_size  = 2 * 1024 * 1024;
    conf.cpu_gen       = 4;
    conf.fpu           = 0;
    conf.fill_cmos     = 1;
    conf.vga_force_8dm = 1;  // text 8 dots wide (640 x 400)
    // This badge's machine in /pc on the card; else one made for the Tab5 (at the card's root)
    if (have_sd && ini_parse(SD_ROOT "/pc/tiny386.ini", parse_conf_ini, &conf) == 0) {
        ESP_LOGI(TAG, "config: " SD_ROOT "/pc/tiny386.ini");
    } else if (have_sd && ini_parse(SD_ROOT "/tiny386.ini", parse_conf_ini, &conf) == 0) {
        ESP_LOGI(TAG, "config: " SD_ROOT "/tiny386.ini");
    } else if (have_sd) {
        if (file_exists(SD_ROOT "/hda.img")) conf.disks[0] = SD_ROOT "/hda.img";
        if (file_exists(SD_ROOT "/cda.iso")) conf.disks[2] = SD_ROOT "/cda.iso", conf.iscd[2] = 1;
        if (file_exists(SD_ROOT "/fda.img")) conf.fdd[0] = SD_ROOT "/fda.img";
        ESP_LOGI(TAG, "config: defaults (no " SD_ROOT "/tiny386.ini)");
    }
    conf.width  = EMU_W;
    conf.height = EMU_H;
    // A disk that can't be opened stops the emulator (an assert): leave it out (a CD-ROM drive: empty)
    for (int i = 0; i < 4; i++) {
        if (conf.disks[i] && conf.disks[i][0] && !file_exists(conf.disks[i])) {
            ESP_LOGW(TAG, "disk %d: %s not found", i, conf.disks[i]);
            conf.disks[i] = conf.iscd[i] ? "" : NULL;
        }
    }
    for (int i = 0; i < 2; i++) {
        if (conf.fdd[i] && conf.fdd[i][0] && !file_exists(conf.fdd[i])) {
            ESP_LOGW(TAG, "floppy %d: %s not found", i, conf.fdd[i]);
            conf.fdd[i] = NULL;
        }
    }
    ESP_LOGI(TAG, "pc: %ld KB RAM, %ld KB video, %d86 | hda %s | hdb %s | cd %s | fda %s", conf.mem_size / 1024,
             conf.vga_mem_size / 1024, conf.cpu_gen, conf.disks[0] ? conf.disks[0] : "-",
             conf.disks[1] ? conf.disks[1] : "-", conf.disks[2] ? conf.disks[2] : "-",
             conf.fdd[0] ? conf.fdd[0] : "-");
}

// The text screen in the log (a text mode only), to follow the PC without looking at the badge
static void text_line(const char* line) {
    ESP_LOGI(TAG, "| %s", line);
}

static void reset_request(void) {
    pc->reset_request = 1;  // a triple fault: the PC resets, as a board does
}

static void pc_task(void* arg) {
    uint64_t last_report = esp_timer_get_time();
    for (;;) {
        if (uxQueueMessagesWaiting(keys)) {
            input_deliver();
        }
        pc_step(pc);
        uint64_t now = esp_timer_get_time();
        if (now - last_report > 10 * 1000 * 1000) {
            last_report = now;
            ESP_LOGI(TAG, "alive: PSRAM %u free, internal %u free",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
#ifdef CONFIG_LOG_DEFAULT_LEVEL_INFO
            t386_vga_text(pc->vga, text_line);
#endif
        }
    }
}

void app_main(void) {
    esp_err_t res = nvs_flash_init();
    if (res == ESP_ERR_NVS_NO_FREE_PAGES || res == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    const bsp_configuration_t bsp_configuration = {
        .display =
            {
                .requested_color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB,
                .num_fbs                = 2,
            },
    };
    res = bsp_device_initialize(&bsp_configuration);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "BSP: %s", esp_err_to_name(res));
        return;
    }

    bool have_sd = false;
    for (int attempt = 0; attempt < 3 && !have_sd; attempt++) {
        have_sd = bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, SD_ROOT) == ESP_OK;
        if (!have_sd) vTaskDelay(pdMS_TO_TICKS(300));
    }
    ESP_LOGI(TAG, "PC (tiny386) starting, SD card %s", have_sd ? "mounted" : "not found");
    load_config(have_sd);

    emu_fb = heap_caps_aligned_calloc(128, 1, EMU_W * EMU_H * 2, MALLOC_CAP_SPIRAM);
    keys   = xQueueCreate(64, sizeof(pc_key_t));
    if (emu_fb == NULL || keys == NULL || tpk_display_init(EMU_W, EMU_H) != ESP_OK) {
        ESP_LOGE(TAG, "no memory or display");
        return;
    }

    pc            = pc_new(redraw, NULL, (u8*)emu_fb, &conf);
    t386_shutdown = reset_request;
    t386_lfb_hooks();
    t386_vga = pc->vga;
    t386_vga_fw_update();
    vga_shadow_size = conf.vga_mem_size < 0x40000 ? conf.vga_mem_size : 0x40000;
    vga_shadow      = heap_caps_malloc(vga_shadow_size, MALLOC_CAP_SPIRAM);
    load_bios_and_reset(pc);
    pc->boot_start_time = get_uticks();
    ESP_LOGI(TAG, "PC ready: PSRAM %u free", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    if (tpk_audio_start(audio_fill) != ESP_OK) {
        ESP_LOGW(TAG, "no sound");
    }
    xTaskCreatePinnedToCore(input_task, "pc-input", 4096, NULL, 5, NULL, 0);
    xTaskCreatePinnedToCore(display_task, "pc-display", 8192, NULL, 2, NULL, 0);
    xTaskCreatePinnedToCore(pc_task, "pc", 16384, NULL, 1, NULL, 1);
    xTaskCreatePinnedToCore(usb_task, "pc-usb", 4096, NULL, 4, NULL, 0);
}
