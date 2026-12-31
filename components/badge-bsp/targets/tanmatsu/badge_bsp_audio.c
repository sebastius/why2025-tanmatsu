// SPDX-FileCopyrightText: 2025 Nicolai Electronics
// SPDX-License-Identifier: MIT

#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "bsp/audio.h"
#include "bsp/i2c.h"
#include "bsp/tanmatsu.h"
#include "driver/i2s_std.h"
#include "es8156.h"
#include "esp_check.h"
#include "esp_err.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "tanmatsu_coprocessor.h"
#include "tanmatsu_hardware.h"
#include "tanmatsu_volume.h"

// Speaker on Tanmatsu starts clipping above 75% of amplified DAC output volume range
#define VOLUME_SCALING_FACTOR 0.70

static char const* TAG = "BSP: audio";

static uint8_t load_volume(void);

static i2c_master_bus_handle_t codec_i2c_bus_handle = NULL;
static es8156_handle_t         codec_handle         = NULL;
static i2s_chan_handle_t       i2s_handle           = NULL;

static esp_err_t initialize_i2s(uint32_t rate) {
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(0, I2S_ROLE_MASTER);

    esp_err_t res = i2s_new_channel(&chan_cfg, &i2s_handle, NULL);
    if (res != ESP_OK) {
        return res;
    }

    i2s_std_config_t i2s_config = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(rate),
        .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg =
            {
                .mclk = BSP_I2S_MCLK,
                .bclk = BSP_I2S_BCLK,
                .ws   = BSP_I2S_WS,
                .dout = BSP_I2S_DOUT,
                .din  = I2S_GPIO_UNUSED,
                .invert_flags =
                    {
                        .mclk_inv = false,
                        .bclk_inv = false,
                        .ws_inv   = false,
                    },
            },
    };

    res = i2s_channel_init_std_mode(i2s_handle, &i2s_config);
    if (res != ESP_OK) {
        return res;
    }

    res = i2s_channel_enable(i2s_handle);
    if (res != ESP_OK) {
        return res;
    }

    return ESP_OK;
}

esp_err_t bsp_audio_set_rate(uint32_t rate) {
    i2s_std_clk_config_t clk_config = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    return i2s_channel_reconfig_std_clock(i2s_handle, &clk_config);
}

esp_err_t bsp_audio_initialize() {
    ESP_RETURN_ON_ERROR(bsp_i2c_primary_bus_get_handle(&codec_i2c_bus_handle), TAG, "Failed to get I2C bus handle");

    es8156_config_t configuration = {
        .i2c_bus     = codec_i2c_bus_handle,
        .i2c_address = BSP_ES8156_I2C_ADDRESS,
    };

    esp_err_t res = es8156_initialize(&configuration, &codec_handle);
    if (res != ESP_OK) return res;
    res = es8156_configure(codec_handle);
    if (res != ESP_OK) return res;

    ESP_RETURN_ON_ERROR(bsp_audio_set_volume((float)load_volume()), TAG, "Failed to set default codec volume");

    return initialize_i2s(44100);
}

// ---- the volume buttons: steps of 5%, kept in NVS like the launcher's

#define VOLUME_STEP 5

static bool    headphones     = false;
static uint8_t current_volume = 50;

static char const* volume_key(void) { return headphones ? "hp.volume" : "speaker.volume"; }

// The stored volume of the active output, else 50%
static uint8_t load_volume(void) {
    uint8_t   volume = 50;
    esp_err_t res    = nvs_flash_init();  // ESP_OK when the app already did it
    if (res == ESP_OK) {
        nvs_handle_t nvs;
        if (nvs_open("system", NVS_READONLY, &nvs) == ESP_OK) {
            nvs_get_u8(nvs, volume_key(), &volume);
            nvs_close(nvs);
        }
    }
    current_volume = volume > 100 ? 100 : volume;
    return current_volume;
}

// The codec and NVS are written by a small task of their own: the buttons arrive on the timer task
static TaskHandle_t volume_task = NULL;

static void volume_task_main(void* arg) {
    (void)arg;
    uint8_t saved = 255;  // the first press is always saved
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        uint8_t volume = current_volume;
        bsp_audio_set_volume((float)volume);
        if (volume == saved) continue;
        nvs_handle_t nvs;
        if (nvs_open("system", NVS_READWRITE, &nvs) == ESP_OK) {
            nvs_set_u8(nvs, volume_key(), volume);
            nvs_commit(nvs);
            nvs_close(nvs);
            saved = volume;
        }
        ESP_LOGI(TAG, "Volume %u%%", volume);
    }
}

void tanmatsu_volume_button(bool up) {
    if (codec_handle == NULL) return;  // the app has no sound
    int next = (int)current_volume + (up ? VOLUME_STEP : -VOLUME_STEP);
    next     = next < 0 ? 0 : next > 100 ? 100 : next;
    if (next == current_volume) return;
    current_volume = (uint8_t)next;
    if (volume_task == NULL) xTaskCreate(volume_task_main, "bsp_volume", 3072, NULL, 2, &volume_task);
    if (volume_task != NULL) xTaskNotifyGive(volume_task);
}

void tanmatsu_volume_headphones(bool inside) {
    if (inside == headphones) return;
    headphones = inside;
    if (codec_handle != NULL) bsp_audio_set_volume((float)load_volume());
}

esp_err_t bsp_audio_get_volume(float* out_percentage) {
    if (out_percentage == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    float     hw_percentage = 0;
    esp_err_t res           = es8156_get_volume_percentage(codec_handle, &hw_percentage);
    if (res == ESP_OK) {
        *out_percentage = hw_percentage / VOLUME_SCALING_FACTOR;
    }
    return res;
}

esp_err_t bsp_audio_set_volume(float percentage) {
    return es8156_set_volume_percentage(codec_handle, percentage * VOLUME_SCALING_FACTOR);
}

esp_err_t bsp_audio_set_amplifier(bool enable) {
    tanmatsu_coprocessor_handle_t handle = NULL;
    ESP_RETURN_ON_ERROR(bsp_tanmatsu_coprocessor_get_handle(&handle), TAG, "Failed to get the coprocessor handle");
    return tanmatsu_coprocessor_set_amplifier_enable(handle, enable);
}

esp_err_t bsp_audio_set_amplifier_force(bool force) {
    tanmatsu_coprocessor_handle_t handle = NULL;
    ESP_RETURN_ON_ERROR(bsp_tanmatsu_coprocessor_get_handle(&handle), TAG, "Failed to get the coprocessor handle");
    return tanmatsu_coprocessor_set_amplifier_force(handle, force);
}

esp_err_t bsp_audio_get_i2s_handle(i2s_chan_handle_t* out_handle) {
    if (out_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = i2s_handle;
    return ESP_OK;
}

/* For future use when implementing I2S power saving:
   es8156_powerdown(codec_handle);
   es8156_standby_nopop(codec_handle);
   es8156_reset(codec_handle); */
