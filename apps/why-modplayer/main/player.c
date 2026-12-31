#include "sdkconfig.h"
#include "player.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/audio.h"
#include "driver/i2s_common.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char* TAG = "player";

#define BLOCK_FRAMES 1024  // 23 ms

static xmp_context              ctx;
static SemaphoreHandle_t        lock;   // libxmp's context: the audio task, loads and pattern reads
static SemaphoreHandle_t        frame_lock;
static i2s_chan_handle_t        i2s;
static volatile bool            loaded, paused, finished;
static struct xmp_frame_info    frame;  // under frame_lock
static int16_t                  block[BLOCK_FRAMES * 2];
static int16_t                  scope[SCOPE_FRAMES];
static volatile int             scope_pos;
static volatile float           level;

void player_lock(void) { xSemaphoreTake(lock, portMAX_DELAY); }
void player_unlock(void) { xSemaphoreGive(lock); }

static void write_block(void) {
    const uint8_t* data = (const uint8_t*)block;
    size_t         left = sizeof(block);
    while (left > 0) {
        size_t    written = 0;
        esp_err_t res     = i2s_channel_write(i2s, data, left, &written, pdMS_TO_TICKS(100));
        if (res == ESP_ERR_INVALID_STATE) {  // something switched the channel off; switch it on again
            if (i2s_channel_enable(i2s) == ESP_OK) bsp_audio_set_amplifier(true);
            vTaskDelay(1);
        } else if (res != ESP_OK && written == 0) {
            vTaskDelay(1);
            return;
        }
        data += written;
        left -= written;
    }
}

static void audio_task(void* arg) {
    for (;;) {
        if (!loaded || paused || finished) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        player_lock();
        if (!loaded) {
            player_unlock();
            continue;
        }
        int r = xmp_play_buffer(ctx, block, sizeof(block), 1);  // 1: play the module once
        if (r == -XMP_END) {
            finished = true;
            memset(block, 0, sizeof(block));
        }
        xSemaphoreTake(frame_lock, portMAX_DELAY);
        xmp_get_frame_info(ctx, &frame);
        xSemaphoreGive(frame_lock);
        player_unlock();

        int   pos  = scope_pos;
        int   peak = 0;
        for (int i = 0; i < BLOCK_FRAMES; i++) {
            int m = (block[2 * i] + block[2 * i + 1]) / 2;
            if (abs(m) > peak) peak = abs(m);
            scope[pos] = m;
            pos        = (pos + 1) % SCOPE_FRAMES;
        }
        scope_pos = pos;
        level     = peak / 32768.0f;
        write_block();
    }
}

bool player_init(void) {
    lock       = xSemaphoreCreateMutex();
    frame_lock = xSemaphoreCreateMutex();
    ctx        = xmp_create_context();
    if (!lock || !frame_lock || !ctx) return false;
    if (bsp_audio_get_i2s_handle(&i2s) != ESP_OK) {
        ESP_LOGE(TAG, "no I2S channel");
        return false;
    }
    if (i2s_channel_disable(i2s) == ESP_OK) {  // the rate only changes while the channel is off
        bsp_audio_set_rate(PLAYER_RATE);
        i2s_channel_enable(i2s);
    }
#ifndef CONFIG_BSP_TARGET_TANMATSU  // the Tanmatsu has volume buttons: the BSP keeps their level (NVS)
    bsp_audio_set_volume(100);  // the app's own level; Fn + -/= set the badge's master volume
#endif
    bsp_audio_set_amplifier(true);
    return xTaskCreatePinnedToCore(audio_task, "xmp", 16384, NULL, 10, NULL, 1) == pdPASS;
}

bool player_load(const char* path, char* err, size_t err_len) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        snprintf(err, err_len, "cannot open the file");
        return false;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* data = size > 0 ? heap_caps_malloc(size, MALLOC_CAP_SPIRAM) : NULL;
    if (!data) {
        fclose(f);
        snprintf(err, err_len, "out of memory (%ld bytes)", size);
        return false;
    }
    bool ok = fread(data, 1, size, f) == (size_t)size;
    fclose(f);
    if (!ok) {
        free(data);
        snprintf(err, err_len, "read error");
        return false;
    }
    player_lock();
    if (loaded) {
        loaded = false;
        xmp_end_player(ctx);
        xmp_release_module(ctx);
    }
    int r = xmp_load_module_from_memory(ctx, data, size);
    free(data);
    if (r == 0) r = xmp_start_player(ctx, PLAYER_RATE, 0);
    if (r == 0) {
        xmp_set_player(ctx, XMP_PLAYER_INTERP, XMP_INTERP_SPLINE);
        xmp_set_player(ctx, XMP_PLAYER_MIX, 70);  // stereo separation, as libxmp's player defaults to
        xSemaphoreTake(frame_lock, portMAX_DELAY);
        xmp_get_frame_info(ctx, &frame);
        xSemaphoreGive(frame_lock);
        loaded   = true;
        finished = false;
    } else {
        snprintf(err, err_len, r == -XMP_ERROR_FORMAT ? "not a module libxmp knows" : "libxmp error %d", r);
    }
    player_unlock();
    ESP_LOGI(TAG, "%s: %s", path, loaded ? "playing" : err);
    return loaded;
}

void player_restart(void) {
    player_lock();
    if (loaded) {
        xmp_restart_module(ctx);
        finished = false;
    }
    player_unlock();
}

void player_set_paused(bool p) { paused = p; }
bool player_paused(void) { return paused; }
bool player_loaded(void) { return loaded; }

bool player_take_finished(void) {
    if (!finished) return false;
    finished = false;
    player_lock();
    bool was = loaded;
    if (loaded) {  // stay at the end until something else is loaded
        loaded = false;
        xmp_end_player(ctx);
        xmp_release_module(ctx);
    }
    player_unlock();
    return was;
}

void player_seek_position(int dir) {
    player_lock();
    if (loaded) dir > 0 ? xmp_next_position(ctx) : xmp_prev_position(ctx);
    player_unlock();
}

void player_frame(struct xmp_frame_info* out) {
    xSemaphoreTake(frame_lock, portMAX_DELAY);
    *out = frame;
    xSemaphoreGive(frame_lock);
}

struct xmp_module* player_module(void) {
    if (!loaded) return NULL;
    struct xmp_module_info mi;
    xmp_get_module_info(ctx, &mi);
    return mi.mod;
}

void player_scope(int16_t* out) {
    int pos = scope_pos;
    for (int i = 0; i < SCOPE_FRAMES; i++) out[i] = scope[(pos + i) % SCOPE_FRAMES];
}

float player_level(void) { return loaded && !paused ? level : 0; }
