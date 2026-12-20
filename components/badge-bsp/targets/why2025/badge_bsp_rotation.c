// SPDX-FileCopyrightText: 2026 why2025-tanmatsu contributors
// SPDX-License-Identifier: MIT
//
// Automatic rotation for the WHY2025 badge, from the BMI270 accelerometer (badge_bsp_orientation.c).
//
// An app opts in (bsp_display_set_auto_rotation) and draws with bsp_display_get_rotation(). The user switches it
// off for every app with the system setting (NVS, the launcher's Settings) or Fn + R in any app. The screen is
// square, so an app only has to draw its picture turned: the size stays 720 x 720.
//
// While an app has it on, a task on core 0 reads the accelerometer ten times a second. Gravity in the plane of the
// screen gives the angle at which the badge is held. A new orientation is taken when the badge is held within 30
// degrees of it (so it does not flip back and forth around 45 degrees) for half a second, and not while the badge
// lies (nearly) flat. A change is announced as an input event (BSP_INPUT_ACTION_TYPE_ROTATION).

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include "bsp/display.h"
#include "bsp/input.h"
#include "bsp/orientation.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#define NVS_NAMESPACE "bsp_display"
#define NVS_KEY_AUTO  "autorotate"

#define POLL_MS       100
#define STABLE_POLLS  5      // half a second in the new orientation
#define LOST_POLLS    10     // a second without a measurement: the sensor lost its configuration
#define MARGIN_DEG    30.0f  // within this of the new orientation (45 would flip at the boundary)
#define MIN_TILT      4.9f   // m/s^2 of gravity in the plane of the screen (about 30 degrees from flat)

// How the accelerometer sits on the badge. The BMI270 (U8) is on the back of the carrier board, so its +Z points to
// the back (flat with the screen up it reads z = -g). Held upright its +Y points up (BadgeVMS: 0 degrees at +Y), and
// as its axes are right-handed, +X then points left as seen from the front. So upright, atan2(y, x) is 90 degrees;
// turned a quarter clockwise the left side points up (x = +g), 0 degrees: the angle drops when turning clockwise.
#define UPRIGHT_DEG   90.0f
#define CLOCKWISE_DIR -1.0f

static const char* TAG = "BSP rotation";

static TaskHandle_t  task          = NULL;
static volatile bool app_enabled   = false;
static volatile bool setting       = true;
static bool          setting_read  = false;
static volatile int  turn          = 0;  // how the badge is held: quarter turns clockwise from upright
static int           last_reported = -1;
static int           no_data       = 0;  // polls in a row without a measurement
static volatile bool measured      = false;  // the first measurement after automatic rotation went on

esp_err_t why2025_orientation_restart(void);  // badge_bsp_orientation.c

// Called at the BSP's start (badge_bsp_audio.c), from the app's main task: the games ask for the rotation from a task
// with its stack in PSRAM, and reading flash from there is an assert.
void why2025_rotation_load_setting(void) {
    uint8_t on_stack = 0;
    if (setting_read || esp_ptr_external_ram(&on_stack)) return;
    setting_read = true;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t value;
        if (nvs_get_u8(nvs, NVS_KEY_AUTO, &value) == ESP_OK) setting = value != 0;
        nvs_close(nvs);
    }
}

static bool active(void) {
    why2025_rotation_load_setting();
    return app_enabled && setting;
}

bsp_display_rotation_t bsp_display_get_rotation(void) {
    int rotation = bsp_display_get_default_rotation();
    // a rotation is how far the picture is turned (counter-clockwise) onto the panel: turned clockwise with the badge,
    // the panel needs the picture a quarter further for it to stay upright
    if (active()) rotation = (rotation + turn) & 3;
    return (bsp_display_rotation_t)rotation;
}

static void report_if_changed(void) {
    int rotation = bsp_display_get_rotation();
    if (rotation == last_reported) return;
    bool first    = last_reported < 0;
    last_reported = rotation;
    if (first) return;
    QueueHandle_t queue = NULL;
    if (bsp_input_get_queue(&queue) != ESP_OK || queue == NULL) return;
    bsp_input_event_t event = {
        .type        = INPUT_EVENT_TYPE_ACTION,
        .args_action = {.type = BSP_INPUT_ACTION_TYPE_ROTATION, .state = true},
    };
    xQueueSend(queue, &event, 0);
}

// The orientation the badge is held in now: 0..3, or -1 when it lies flat or is between two orientations
static int measure(float margin) {
    bool  ready = false;
    float ax = 0, ay = 0;
    if (bsp_orientation_get(NULL, &ready, NULL, NULL, NULL, &ax, &ay, NULL) != ESP_OK || !ready) {
        no_data++;
        return -1;
    }
    no_data = 0;
    if (sqrtf(ax * ax + ay * ay) < MIN_TILT) return -1;
    float deg = (atan2f(ay, ax) * (180.0f / (float)M_PI) - UPRIGHT_DEG) * CLOCKWISE_DIR;
    while (deg < 0) deg += 360.0f;
    int   quarter = (int)lroundf(deg / 90.0f) & 3;
    float off     = fabsf(deg - quarter * 90.0f);
    if (off > 180.0f) off = 360.0f - off;
    ESP_LOGD(TAG, "x %.2f y %.2f: %.0f degrees, quarter %d", ax, ay, deg, quarter);
    return off <= margin ? quarter : -1;
}

static void rotation_task(void* arg) {
    (void)arg;
    bool sensor_on = false;
    int  candidate = -1, count = 0;
    for (;;) {
        if (!active()) {
            if (sensor_on) {
                bsp_orientation_disable_accelerometer();
                sensor_on = false;
            }
            report_if_changed();
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (!sensor_on) {
            sensor_on = bsp_orientation_enable_accelerometer() == ESP_OK;
            if (!sensor_on) {
                ESP_LOGE(TAG, "Accelerometer not available");
                app_enabled = false;
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(30));  // first sample
            // straight away, with the wide margin: the app draws its first picture the right way up
            int now = measure(45.0f);
            if (now >= 0) turn = now;
            candidate = -1;
            count     = 0;
            measured = true;
            report_if_changed();
        }
        int now = measure(MARGIN_DEG);
        if (no_data >= LOST_POLLS) {
            // Starting the radio resets the chips on the I2C bus (the keyboard controller too, see
            // badge_bsp_input.c): the accelerometer is off again then.
            ESP_LOGW(TAG, "No data from the accelerometer, setting it up again");
            no_data   = 0;
            sensor_on = false;
            if (why2025_orientation_restart() != ESP_OK) vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        if (now >= 0 && now != turn) {
            count     = now == candidate ? count + 1 : 1;
            candidate = now;
            if (count >= STABLE_POLLS) {
                turn  = now;
                count = 0;
                ESP_LOGI(TAG, "Badge turned %d degrees", now * 90);
                report_if_changed();
            }
        } else {
            candidate = -1;
            count     = 0;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(POLL_MS));
    }
}

static void wake(void) {
    if (task == NULL) {
        last_reported = bsp_display_get_rotation();
        // Above the games: theirs run on core 0 at priority 5 without a pause, and at 3 this task hardly ever ran.
        xTaskCreatePinnedToCore(rotation_task, "bsp-rotation", 3072, NULL, 6, &task, 0);
    } else {
        xTaskNotifyGive(task);
    }
}

esp_err_t bsp_display_set_auto_rotation(bool enable) {
    if (enable && !app_enabled) measured = false;
    app_enabled = enable;
    wake();
    if (enable && active()) {
        // wait (briefly) for the first measurement, so the app's first picture is the right way up
        for (int i = 0; i < 20 && !measured; i++) vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

bool bsp_display_get_auto_rotation(void) {
    return app_enabled;
}

esp_err_t bsp_display_set_auto_rotation_setting(bool enable) {
    why2025_rotation_load_setting();
    setting = enable;
    nvs_handle_t nvs;
    esp_err_t    res = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (res == ESP_OK) {
        res = nvs_set_u8(nvs, NVS_KEY_AUTO, enable ? 1 : 0);
        if (res == ESP_OK) res = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (task) xTaskNotifyGive(task);
    return res;
}

bool bsp_display_get_auto_rotation_setting(void) {
    why2025_rotation_load_setting();
    return setting;
}

// Fn + R (badge_bsp_input.c): switch automatic rotation for every app, with a beep
void bsp_display_why2025_toggle_auto_rotation(void) {
    void bsp_audio_why2025_beep(void);
    bsp_display_set_auto_rotation_setting(!bsp_display_get_auto_rotation_setting());
    ESP_LOGI(TAG, "Automatic rotation %s", setting ? "on" : "off");
    bsp_audio_why2025_beep();
}
