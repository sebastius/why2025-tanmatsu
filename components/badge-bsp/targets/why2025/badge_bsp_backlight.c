// SPDX-FileCopyrightText: 2026 why2025-tanmatsu contributors
// SPDX-License-Identifier: MIT
//
// The display and keyboard backlight are on the ESP32-C6. It is asked over ESP-Hosted's custom messages (the
// messages are described in c6-hosted/fork/slave/main/why2025_backlight.c) and remembers the brightness itself, so
// an app that never uses the radio has the brightness too.
//
// Setting it works only in an app that
// - started the radio (wifi_remote_initialize()), and
// - links ESP-Hosted's side of it: target_link_options(... "-Wl,-u,esp_hosted_send_custom_data")
// In others, and with C6 firmware without why2025_backlight.c, these functions return an error and nothing changes.

#include "bsp/display.h"
#include "bsp/input.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define MSG_ID  0x57485942  // "WHYB"
#define VERSION 1

// Weak: most apps have no ESP-Hosted
extern esp_err_t esp_hosted_send_custom_data(uint32_t msg_id, const uint8_t* data, size_t len) __attribute__((weak));
extern esp_err_t esp_hosted_register_custom_callback(uint32_t msg_id,
                                                     void (*callback)(uint32_t, const uint8_t*, size_t))
    __attribute__((weak));
extern bool wifi_remote_get_initialized(void) __attribute__((weak));

static SemaphoreHandle_t answered;
static volatile uint8_t  brightness[2];

static void on_answer(uint32_t msg_id, const uint8_t* data, size_t len) {
    if (len < 3 || data[0] != VERSION) return;
    brightness[0] = data[1];
    brightness[1] = data[2];
    xSemaphoreGive(answered);
}

// The C6 answers every message with the brightness it has now
static esp_err_t ask(const uint8_t* message, size_t len) {
    if (!esp_hosted_send_custom_data || !esp_hosted_register_custom_callback || !wifi_remote_get_initialized) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    // Before that there is no queue for the message, and sending it would crash
    if (!wifi_remote_get_initialized()) return ESP_ERR_INVALID_STATE;
    if (!answered) {
        answered = xSemaphoreCreateBinary();
        if (!answered) return ESP_ERR_NO_MEM;
        esp_err_t res = esp_hosted_register_custom_callback(MSG_ID, on_answer);
        if (res != ESP_OK) {
            vSemaphoreDelete(answered);
            answered = NULL;
            return res;
        }
    }
    xSemaphoreTake(answered, 0);
    esp_err_t res = esp_hosted_send_custom_data(MSG_ID, message, len);
    if (res != ESP_OK) return res;
    return xSemaphoreTake(answered, pdMS_TO_TICKS(300)) == pdTRUE ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t get(int channel, uint8_t* out) {
    if (!out) return ESP_ERR_INVALID_ARG;
    const uint8_t message[] = {VERSION, 0};
    esp_err_t     res       = ask(message, sizeof(message));
    if (res == ESP_OK) *out = brightness[channel];
    return res;
}

static esp_err_t set(int channel, uint8_t percentage) {
    const uint8_t message[] = {VERSION, 1, channel, percentage > 100 ? 100 : percentage};
    return ask(message, sizeof(message));
}

esp_err_t bsp_display_get_backlight_brightness(uint8_t* out_percentage) { return get(0, out_percentage); }
esp_err_t bsp_display_set_backlight_brightness(uint8_t percentage) { return set(0, percentage); }
esp_err_t bsp_input_get_backlight_brightness(uint8_t* out_percentage) { return get(1, out_percentage); }
esp_err_t bsp_input_set_backlight_brightness(uint8_t percentage) { return set(1, percentage); }
