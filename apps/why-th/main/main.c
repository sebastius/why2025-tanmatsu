// Theme Hospital on the WHY2025 badge: CorsixTH (the fork in ../corsixth) with a software renderer.
// The game's files go in /sd/th: CorsixTH/ (CorsixTH's Lua scripts and graphics) and hospital/ (the
// original game's files). SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "sdkconfig.h"
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/storage.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lauxlib.h"
#include "lua.h"
#include "nvs_flash.h"
#include "platform.h"
#include "thsdl_platform.h"
#ifdef TH_PROFILE
#include "luaprof.h"
#endif

static const char *TAG = "th";

#define ROOT    "/sd/th"
#define SCRIPTS ROOT "/CorsixTH/CorsixTH.lua"
#define GAME    ROOT "/hospital"
#define CONFIG  ROOT "/config"

int       corsixth_run(int argc, char **argv);
uint16_t *th_soft_frame_begin(int width, int height, int *stride);
void      th_soft_frame_end(void);

// ---- Lua in PSRAM, with a garbage collector that keeps the heap close to what is in use (the default
// lets it grow to twice that).
static void *lua_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    (void)ud;
    (void)osize;
    if (nsize == 0) {
        heap_caps_free(ptr);
        return NULL;
    }
    return heap_caps_realloc(ptr, nsize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

lua_State *__wrap_luaL_newstate(void) {
    lua_State *L = lua_newstate(lua_alloc, NULL);
    if (L) lua_gc(L, LUA_GCINC, 125, 400, 0);
#ifdef TH_PROFILE
    if (L) luaprof_attach(L);
#endif
    return L;
}

// ---- the first start: CorsixTH's settings for the badge
#if CONFIG_BSP_TARGET_TANMATSU
#define DEVICE_NAME "Tanmatsu"
#define TH_WIDTH    "800"  // the whole 800x480 screen: more of the hospital, no black bars
#else
#define DEVICE_NAME "WHY2025 badge"
#define TH_WIDTH    "640"  // scaled to 720x540
#endif
static void make_config(void) {
    struct stat st;
    mkdir(CONFIG, 0777);
    mkdir(CONFIG "/CorsixTH", 0777);
    if (stat(CONFIG "/CorsixTH/config.txt", &st) == 0) return;
    FILE *f = fopen(CONFIG "/CorsixTH/config.txt", "w");
    if (!f) return;
    fputs("-- Settings for the " DEVICE_NAME "; CorsixTH adds the rest.\n"
          "theme_hospital_install = [[" GAME "]]\n"
          "width = " TH_WIDTH "\n"
          "height = 480\n"
          "fullscreen = false\n"
          "play_intro = false\n"
          "movies = false\n"
          "check_for_updates = false\n"
          "audio_frequency = 22050\n",
          f);
    fclose(f);
}

static void fail(const char *why) {
    ESP_LOGE(TAG, "%s", why);
    int       stride;
    uint16_t *px = th_soft_frame_begin(640, 480, &stride);  // red: the log tells why
    if (px) {
        for (int i = 0; i < stride * 480; i++) px[i] = 0xA000;
        th_soft_frame_end();
    }
    vTaskDelay(pdMS_TO_TICKS(5000));
    bsp_device_restart_to_launcher();
}

static void game_task(void *arg) {
    (void)arg;
    char *argv[] = {"corsix-th", NULL};
    int   code   = corsixth_run(1, argv);
    ESP_LOGI(TAG, "CorsixTH exits (%d): back to the launcher", code);
    bsp_device_restart_to_launcher();
}

void app_main(void) {
    // Never erase here: the launcher's settings (WiFi) live in NVS.
    nvs_flash_init();
    bsp_configuration_t cfg = {.display = {.requested_color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB, .num_fbs = 2}};
    if (bsp_device_initialize(&cfg) != ESP_OK || !platform_init()) {
        ESP_LOGE(TAG, "badge init failed");
        bsp_device_restart_to_launcher();
    }
    static esp_pm_lock_handle_t pm;
    if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "th", &pm) == ESP_OK) esp_pm_lock_acquire(pm);

    struct stat st;
    if (bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd") != ESP_OK || stat("/sd", &st) != 0) fail("no SD card");
    if (stat(SCRIPTS, &st) != 0) fail("no " SCRIPTS ": put CorsixTH's files in " ROOT "/CorsixTH");
    if (stat(GAME, &st) != 0) fail("no " GAME ": put Theme Hospital's files there");
    if (!thsdl_music_load_bank(GAME "/SOUND/SAMPLE.AD")) ESP_LOGW(TAG, "no " GAME "/SOUND/SAMPLE.AD: no music");
    make_config();
    setenv("HOME", ROOT, 1);
    setenv("XDG_CONFIG_HOME", CONFIG, 1);
    setenv("USER", "PLAYER", 1);  // CorsixTH names the player after the user

    TaskHandle_t t;
    if (xTaskCreatePinnedToCoreWithCaps(game_task, "th", 64 * 1024, NULL, 4, &t, 0,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS &&
        xTaskCreatePinnedToCoreWithCaps(game_task, "th", 128 * 1024, NULL, 4, &t, 0, MALLOC_CAP_SPIRAM) !=
            pdPASS) {
        fail("no memory for the game's stack");
    }
}
