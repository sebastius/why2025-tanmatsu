// WHY2025 badge: the C6 drives the display backlight (GPIO15) and the keyboard backlight (GPIO10) with PWM.
// Everything of ours for it is in this file; the only changes to ESP-Hosted itself are the two calls in app_main()
// and the line in CMakeLists.txt, so it moves to another ESP-Hosted version (or to Nicolai's C6 firmware) as it is.
//
// The P4 (components/badge-bsp/targets/why2025/badge_bsp_backlight.c) asks over ESP-Hosted's custom messages:
//   P4 -> C6  {1, 0}                    what is the brightness?
//             {1, 1, channel, percent}  set it; channel 0 = display, 1 = keyboard
//   C6 -> P4  {1, display, keyboard}    the answer to both, in percent
// The brightness is kept in the C6's NVS: every app start resets the C6, also of apps that never use the radio.
#include "why2025_backlight.h"
#include <stdint.h>
#include "driver/ledc.h"
#include "esp_hosted_peer_data.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

#define MSG_ID   0x57485942  // "WHYB"
#define VERSION  1
#define CHANNELS 2
#define MAX_DUTY 80  // of 256: BadgeVMS never goes above it
#define DEFAULT  31  // percent of MAX_DUTY: 25 of 256, as in BadgeVMS

static const char* const TAG            = "backlight";
static const int         pins[CHANNELS] = {15, 10};
static const char* const keys[CHANNELS] = {"display", "keyboard"};
static uint8_t           percent[CHANNELS] = {DEFAULT, DEFAULT};
static uint8_t           saved[CHANNELS]   = {DEFAULT, DEFAULT};
static esp_timer_handle_t save_timer;

static uint32_t duty(int channel) {
    uint32_t d = (percent[channel] * MAX_DUTY + 50) / 100;
    // The display never goes black: nobody would find the setting again
    return channel == 0 && d < 2 ? 2 : d;
}

static void apply(int channel) {
    ledc_set_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)channel, duty(channel));
    ledc_update_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)channel);
}

// Some time after the last change, so that holding a key down in the settings is one write to the flash
static void save(void* arg) {
    nvs_handle_t h;
    if (nvs_open("why_backlight", NVS_READWRITE, &h) != ESP_OK) return;
    for (int i = 0; i < CHANNELS; i++) {
        if (percent[i] != saved[i] && nvs_set_u8(h, keys[i], percent[i]) == ESP_OK) saved[i] = percent[i];
    }
    nvs_commit(h);
    nvs_close(h);
}

static void on_message(uint32_t msg_id, const uint8_t* data, size_t len) {
    if (len < 2 || data[0] != VERSION) return;
    if (data[1] == 1 && len >= 4 && data[2] < CHANNELS) {
        percent[data[2]] = data[3] > 100 ? 100 : data[3];
        apply(data[2]);
        esp_timer_stop(save_timer);
        esp_timer_start_once(save_timer, 700 * 1000);
    }
    const uint8_t answer[] = {VERSION, percent[0], percent[1]};
    esp_hosted_send_custom_data(MSG_ID, answer, sizeof(answer));
}

void why2025_backlight_init(void) {
    const ledc_timer_config_t timer = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num       = LEDC_TIMER_0,
        .freq_hz         = 25000,
        .clk_cfg         = LEDC_USE_XTAL_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));
    for (int i = 0; i < CHANNELS; i++) {
        const ledc_channel_config_t ch = {
            .gpio_num   = pins[i],
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel    = (ledc_channel_t)i,
            .intr_type  = LEDC_INTR_DISABLE,
            .timer_sel  = LEDC_TIMER_0,
            .duty       = duty(i),
        };
        ESP_ERROR_CHECK(ledc_channel_config(&ch));
    }
}

void why2025_backlight_start(void) {
    nvs_handle_t h;
    if (nvs_open("why_backlight", NVS_READONLY, &h) == ESP_OK) {
        for (int i = 0; i < CHANNELS; i++) {
            uint8_t v;
            if (nvs_get_u8(h, keys[i], &v) == ESP_OK && v <= 100) {
                percent[i] = saved[i] = v;
                apply(i);
            }
        }
        nvs_close(h);
    }
    const esp_timer_create_args_t args = {.callback = save, .name = "backlight"};
    if (esp_timer_create(&args, &save_timer) != ESP_OK ||
        esp_hosted_register_custom_callback(MSG_ID, on_message) != ESP_OK) {
        ESP_LOGE(TAG, "the P4 cannot set the brightness");
    }
}
