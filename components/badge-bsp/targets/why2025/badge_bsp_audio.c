// SPDX-FileCopyrightText: 2026 why2025-tanmatsu contributors
// SPDX-License-Identifier: MIT
//
// Audio for the WHY2025 badge: a MAX98357A class D amplifier on I2S. It has no
// I2C and no volume control, and it plays one channel. So the BSP does both in
// software: apps write 16-bit stereo to the BSP's I2S channel as on the
// Tanmatsu, and every write passes through __wrap_i2s_channel_write (the link
// option is in the BSP's CMakeLists.txt), which mixes left and right and scales
// by the volume. No app has to change for that.
//
// Volume = master volume (the system's, Fn + '-' / Fn + '=' in any app, kept in
// NVS) x app volume (bsp_audio_set_volume(), what a Tanmatsu app sets for
// itself). The master volume follows a square law, so a step sounds about as
// large at every level.
//
// The amplifier is on while sound is written and goes off a second after the
// last write, unless an app switched it off with bsp_audio_set_amplifier().
// A volume beep switches it on regardless.

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/audio.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "why2025_hardware.h"
#include "why2025_usb_audio.h"
#include "bsp/audio_output.h"

static char const TAG[] = "BSP audio";

#define DEFAULT_RATE      44100
#define DEFAULT_MASTER    40
#define MASTER_STEP       5
#define NVS_NAMESPACE     "bsp_audio"
#define NVS_KEY_MASTER    "master"
#define NVS_KEY_OUTPUT    "output"
#define AMP_IDLE_US       (1000 * 1000)
#define SAVE_DELAY_US     (2000 * 1000)
#define BEEP_IDLE_US      (300 * 1000)
#define CHUNK_FRAMES      256

esp_err_t __real_i2s_channel_write(i2s_chan_handle_t handle, const void* src, size_t size, size_t* bytes_written,
                                   uint32_t timeout_ms);

static i2s_chan_handle_t  i2s_handle   = NULL;
static SemaphoreHandle_t  write_lock   = NULL;
static esp_timer_handle_t amp_timer    = NULL;
static esp_timer_handle_t save_timer   = NULL;
static TaskHandle_t       beep_task    = NULL;
static uint32_t           sample_rate  = DEFAULT_RATE;
static uint8_t            master       = DEFAULT_MASTER;
static uint8_t            output       = BSP_AUDIO_OUTPUT_SPEAKER;
static float              app_volume   = 100.0f;
static volatile int32_t   gain_q15     = 0;      // master x app, 32768 = unity
static volatile bool      amp_allowed  = true;   // bsp_audio_set_amplifier()
static volatile bool      amp_on       = false;  // the SD_MODE pin
static volatile int64_t   last_write   = 0;      // last write by an app, esp_timer time
static i2s_data_bit_width_t data_width = I2S_DATA_BIT_WIDTH_16BIT;
static i2s_slot_mode_t      slot_mode  = I2S_SLOT_MODE_STEREO;

static volatile int32_t usb_gain_q15 = 32768;  // headphones on USB: the app's volume only (master: on the device)

static void update_gain(void) {
    float m      = master / 100.0f;
    float g      = m * m * (app_volume / 100.0f);
    gain_q15     = (int32_t)lroundf(g * 32768.0f);
    usb_gain_q15 = (int32_t)lroundf(app_volume / 100.0f * 32768.0f);
    why2025_usb_audio_set_volume(master);
}

static void set_amp_pin(bool on) {
    if (amp_on != on) {
        amp_on = on;
        gpio_set_level(BSP_I2S_SD_MODE, on ? 1 : 0);
    }
}

static void amp_timer_cb(void* arg) {
    (void)arg;
    if (esp_timer_get_time() - last_write >= AMP_IDLE_US - 1000) {
        set_amp_pin(false);
    }
}

// Before sound goes out: amplifier on, and off again a second after the last write.
static void sound_coming(void) {
    last_write = esp_timer_get_time();
    if (amp_allowed) {
        set_amp_pin(true);
    }
    if (amp_timer) {
        esp_timer_stop(amp_timer);
        esp_timer_start_once(amp_timer, AMP_IDLE_US);
    }
}

static void save_timer_cb(void* arg) {
    (void)arg;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, NVS_KEY_MASTER, master);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

void why2025_rotation_load_setting(void);  // badge_bsp_rotation.c

static void load_master(void) {
    esp_err_t res = nvs_flash_init();  // ESP_OK when the app already did it
    if (res != ESP_OK) {
        ESP_LOGW(TAG, "No NVS (%s), master volume %u%%", esp_err_to_name(res), master);
        return;
    }
    why2025_rotation_load_setting();
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t value = 0;
        if (nvs_get_u8(nvs, NVS_KEY_MASTER, &value) == ESP_OK && value <= 100) {
            master = value;
        }
        if (nvs_get_u8(nvs, NVS_KEY_OUTPUT, &value) == ESP_OK && value <= BSP_AUDIO_OUTPUT_USB) {
            output = value;
        }
        nvs_close(nvs);
    }
}

// Mix to mono (the amplifier plays one channel) and scale, into out; returns the bytes produced.
static size_t process(const uint8_t* in, size_t bytes, uint8_t* out) {
    int32_t g = gain_q15;
    if (data_width == I2S_DATA_BIT_WIDTH_16BIT) {
        const int16_t* s = (const int16_t*)in;
        int16_t*       d = (int16_t*)out;
        if (slot_mode == I2S_SLOT_MODE_STEREO) {
            for (size_t i = 0; i < bytes / 4; i++) {
                int32_t m    = ((int32_t)s[2 * i] + s[2 * i + 1]) * g >> 16;
                d[2 * i]     = (int16_t)m;
                d[2 * i + 1] = (int16_t)m;
            }
        } else {
            for (size_t i = 0; i < bytes / 2; i++) d[i] = (int16_t)((int32_t)s[i] * g >> 15);
        }
    } else {  // 32 bit
        const int32_t* s = (const int32_t*)in;
        int32_t*       d = (int32_t*)out;
        if (slot_mode == I2S_SLOT_MODE_STEREO) {
            for (size_t i = 0; i < bytes / 8; i++) {
                int32_t m    = (int32_t)((((int64_t)s[2 * i] + s[2 * i + 1]) * g) >> 16);
                d[2 * i]     = m;
                d[2 * i + 1] = m;
            }
        } else {
            for (size_t i = 0; i < bytes / 4; i++) d[i] = (int32_t)(((int64_t)s[i] * g) >> 15);
        }
    }
    return bytes;
}

esp_err_t __wrap_i2s_channel_write(i2s_chan_handle_t handle, const void* src, size_t size, size_t* bytes_written,
                                   uint32_t timeout_ms) {
    if (handle == NULL || handle != i2s_handle ||
        (data_width != I2S_DATA_BIT_WIDTH_16BIT && data_width != I2S_DATA_BIT_WIDTH_32BIT)) {
        return __real_i2s_channel_write(handle, src, size, bytes_written, timeout_ms);
    }
    // Headphones on USB: the device takes the sound (and sets the pace); the speaker stays off.
    if (data_width == I2S_DATA_BIT_WIDTH_16BIT && why2025_usb_audio_connected()) {
        size_t frame = slot_mode == I2S_SLOT_MODE_STEREO ? 4 : 2;
        xSemaphoreTake(write_lock, portMAX_DELAY);
        esp_err_t res = why2025_usb_audio_write(src, size / frame, slot_mode == I2S_SLOT_MODE_STEREO, sample_rate,
                                                usb_gain_q15, timeout_ms);
        xSemaphoreGive(write_lock);
        if (res != ESP_ERR_INVALID_STATE) {
            last_write = esp_timer_get_time();
            if (bytes_written) *bytes_written = size - size % frame;
            return res;
        }
    }
    sound_coming();

    static uint32_t buffer[CHUNK_FRAMES * 2];  // 256 frames of 32-bit stereo, 512 of 16-bit stereo
    size_t          frame = (data_width == I2S_DATA_BIT_WIDTH_16BIT ? 2 : 4) * (slot_mode == I2S_SLOT_MODE_STEREO ? 2 : 1);
    size_t          done  = 0;
    esp_err_t       res   = ESP_OK;
    xSemaphoreTake(write_lock, portMAX_DELAY);
    while (done + frame <= size) {
        size_t n = size - done;
        if (n > sizeof(buffer)) n = sizeof(buffer);
        n -= n % frame;
        process((const uint8_t*)src + done, n, (uint8_t*)buffer);
        size_t w = 0;
        res      = __real_i2s_channel_write(handle, buffer, n, &w, timeout_ms);
        done += w;
        if (res != ESP_OK || w < n) break;
    }
    xSemaphoreGive(write_lock);
    if (bytes_written) *bytes_written = done;
    return res;
}

// A short tone at the new volume when the master volume changes and nothing else is playing.
static void beep_task_entry(void* arg) {
    (void)arg;
    // up to 50 ms at 44.1 kHz, in PSRAM: as a static array it took 8.6 KB of every app's internal RAM, and SSH
    // Terminal then had no room left for its main task stack
    enum { TONE_SAMPLES = 2 * 2205 };
    int16_t* tone = heap_caps_malloc(TONE_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (tone == NULL) tone = malloc(TONE_SAMPLES * sizeof(int16_t));
    if (tone == NULL) {
        vTaskDelete(NULL);
        return;
    }
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (esp_timer_get_time() - last_write < BEEP_IDLE_US || data_width != I2S_DATA_BIT_WIDTH_16BIT ||
            slot_mode != I2S_SLOT_MODE_STEREO || gain_q15 == 0) {
            continue;
        }
        size_t frames = sample_rate / 20;
        if (frames > TONE_SAMPLES / 2) frames = TONE_SAMPLES / 2;
        for (size_t i = 0; i < frames; i++) {
            float   fade = i < frames / 8 ? (float)i / (frames / 8) : (i > frames * 7 / 8 ? (float)(frames - i) / (frames / 8) : 1.0f);
            int16_t v    = (int16_t)(sinf(2.0f * (float)M_PI * 880.0f * i / sample_rate) * 12000.0f * fade);
            tone[2 * i] = tone[2 * i + 1] = v;
        }
        // Through the wrap: mixed and scaled like everything else. A system sound, so the amplifier goes on
        // even when the app switched it off to save power (the launcher's mixer does); the timer switches it
        // off again. If the app disabled the channel, it stays enabled now; it only sends zeros then.
        set_amp_pin(true);
        size_t    written = 0;
        esp_err_t res     = __wrap_i2s_channel_write(i2s_handle, tone, frames * 4, &written, 50);
        if (res == ESP_ERR_INVALID_STATE && i2s_channel_enable(i2s_handle) == ESP_OK) {
            res = __wrap_i2s_channel_write(i2s_handle, tone, frames * 4, &written, 50);
        }
        (void)res;
        last_write = esp_timer_get_time() - AMP_IDLE_US + BEEP_IDLE_US;  // amplifier off soon after the beep
        if (amp_timer) {
            esp_timer_stop(amp_timer);
            esp_timer_start_once(amp_timer, BEEP_IDLE_US);
        }
    }
}

// A beep at the master volume (Fn + R: automatic rotation switched)
void bsp_audio_why2025_beep(void) {
    if (beep_task) xTaskNotifyGive(beep_task);
}

void bsp_audio_why2025_volume_step(int direction) {
    int value = (int)master + (direction > 0 ? MASTER_STEP : -MASTER_STEP);
    if (value < 0) value = 0;
    if (value > 100) value = 100;
    bsp_audio_set_master_volume((uint8_t)value);
    if (beep_task) xTaskNotifyGive(beep_task);
}

static esp_err_t initialize_i2s(uint32_t rate) {
    i2s_chan_config_t chan_cfg   = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear_after_cb = true;  // silence, not the last buffer again, when an app stops writing
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &i2s_handle, NULL), TAG, "I2S channel");

    i2s_std_config_t i2s_config = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg =
            {
                .mclk = I2S_GPIO_UNUSED,
                .bclk = BSP_I2S_BCLK,
                .ws   = BSP_I2S_WS,
                .dout = BSP_I2S_DOUT,
                .din  = I2S_GPIO_UNUSED,
            },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(i2s_handle, &i2s_config), TAG, "I2S standard mode");
    sample_rate = rate;
    return i2s_channel_enable(i2s_handle);
}

esp_err_t bsp_audio_initialize(void) {
    if (i2s_handle != NULL) {
        return ESP_OK;
    }
    gpio_config_t sd_mode = {
        .pin_bit_mask = 1ULL << BSP_I2S_SD_MODE,
        .mode         = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&sd_mode), TAG, "SD_MODE pin");
    gpio_set_level(BSP_I2S_SD_MODE, 0);

    write_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(write_lock, ESP_ERR_NO_MEM, TAG, "lock");
    const esp_timer_create_args_t amp_args  = {.callback = amp_timer_cb, .name = "bsp-amp"};
    const esp_timer_create_args_t save_args = {.callback = save_timer_cb, .name = "bsp-vol"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&amp_args, &amp_timer), TAG, "timer");
    ESP_RETURN_ON_ERROR(esp_timer_create(&save_args, &save_timer), TAG, "timer");

    load_master();
    update_gain();
    ESP_RETURN_ON_ERROR(initialize_i2s(DEFAULT_RATE), TAG, "I2S");
    xTaskCreate(beep_task_entry, "bsp-beep", 3072, NULL, 5, &beep_task);
    ESP_LOGI(TAG, "MAX98357A on I2S, master volume %u%%", master);
    if (output == BSP_AUDIO_OUTPUT_USB) {
        // Not fatal: without the USB host the sound simply stays on the speaker.
        esp_err_t res = why2025_usb_audio_start();
        if (res != ESP_OK) ESP_LOGW(TAG, "USB audio: %s", esp_err_to_name(res));
    }
    return ESP_OK;
}

esp_err_t bsp_audio_set_rate(uint32_t rate) {
    ESP_RETURN_ON_FALSE(i2s_handle, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    i2s_std_clk_config_t clk_config = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    esp_err_t            res        = i2s_channel_reconfig_std_clock(i2s_handle, &clk_config);
    if (res == ESP_OK) sample_rate = rate;
    return res;
}

esp_err_t bsp_audio_get_volume(float* out_percentage) {
    ESP_RETURN_ON_FALSE(out_percentage, ESP_ERR_INVALID_ARG, TAG, "NULL");
    *out_percentage = app_volume;
    return ESP_OK;
}

esp_err_t bsp_audio_set_volume(float percentage) {
    if (percentage < 0) percentage = 0;
    if (percentage > 100) percentage = 100;
    app_volume = percentage;
    update_gain();
    return ESP_OK;
}

esp_err_t bsp_audio_get_master_volume(uint8_t* out_percentage) {
    ESP_RETURN_ON_FALSE(out_percentage, ESP_ERR_INVALID_ARG, TAG, "NULL");
    *out_percentage = master;
    return ESP_OK;
}

esp_err_t bsp_audio_set_master_volume(uint8_t percentage) {
    master = percentage > 100 ? 100 : percentage;
    update_gain();
    ESP_LOGI(TAG, "master volume %u%%", master);
    if (save_timer) {  // write NVS once the keys are let go, not at every step
        esp_timer_stop(save_timer);
        esp_timer_start_once(save_timer, SAVE_DELAY_US);
    }
    return ESP_OK;
}

esp_err_t bsp_audio_set_amplifier(bool enable) {
    amp_allowed = enable;
    if (!enable) {
        set_amp_pin(false);
    } else if (esp_timer_get_time() - last_write < AMP_IDLE_US) {
        set_amp_pin(true);
    }
    return ESP_OK;
}

esp_err_t bsp_audio_set_amplifier_force(bool force) {
    (void)force;  // no headphone output on the WHY2025
    return ESP_OK;
}

esp_err_t bsp_audio_get_i2s_handle(i2s_chan_handle_t* out_handle) {
    ESP_RETURN_ON_FALSE(out_handle, ESP_ERR_INVALID_ARG, TAG, "NULL");
    ESP_RETURN_ON_FALSE(i2s_handle, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    *out_handle = i2s_handle;
    return ESP_OK;
}

esp_err_t bsp_audio_get_output(bsp_audio_output_t* out_output) {
    ESP_RETURN_ON_FALSE(out_output, ESP_ERR_INVALID_ARG, TAG, "NULL");
    if (i2s_handle == NULL) load_master();  // also reads the output setting
    *out_output = (bsp_audio_output_t)output;
    return ESP_OK;
}

esp_err_t bsp_audio_set_output(bsp_audio_output_t value) {
    ESP_RETURN_ON_FALSE(value == BSP_AUDIO_OUTPUT_SPEAKER || value == BSP_AUDIO_OUTPUT_USB, ESP_ERR_INVALID_ARG, TAG,
                        "output");
    output = (uint8_t)value;
    nvs_handle_t nvs;
    esp_err_t    res = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (res != ESP_OK) return res;
    res = nvs_set_u8(nvs, NVS_KEY_OUTPUT, output);
    if (res == ESP_OK) res = nvs_commit(nvs);
    nvs_close(nvs);
    // Switching on works at once; switching off needs a restart (the USB host stays).
    if (res == ESP_OK && value == BSP_AUDIO_OUTPUT_USB && i2s_handle != NULL) res = why2025_usb_audio_start();
    return res;
}

bool bsp_audio_usb_connected(void) {
    return why2025_usb_audio_connected();
}
