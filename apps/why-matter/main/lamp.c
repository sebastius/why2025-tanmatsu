// The badge screen as a Matter light: a big lamp in the colour Matter asks for.
#include "lamp.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "bsp/power.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pax_fonts.h"
#include "pax_gfx.h"
#include "pax_text.h"
#include "wifi_connection.h"
#include "wifi_remote.h"

extern int esp_hosted_connect_to_slave(void);

static const char* TAG = "lamp";

static pax_buf_t         fb;
static size_t            h_res, v_res;
static SemaphoreHandle_t lock;
static volatile bool     dirty = true, toggle = false;

static bool     on = true;
static uint8_t  level = 25;  // percent
static uint16_t hue = 0;     // degrees
static uint8_t  sat = 0;     // percent
static uint32_t kelvin = 4000;
static float    cie_x = 0.3127f, cie_y = 0.329f;
static enum { MODE_HS, MODE_TEMP, MODE_XY } mode = MODE_TEMP;
static char     status[96] = "Starting";

static void changed(void) { dirty = true; }

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

// Colour of the lamp at full brightness, 0..1 per channel
static void lamp_rgb(float* r, float* g, float* b) {
    if (mode == MODE_HS) {
        float h = hue / 60.0f, s = sat / 100.0f, c = s, x = c * (1 - fabsf(fmodf(h, 2) - 1)), m = 1 - c;
        float rr = 0, gg = 0, bb = 0;
        switch ((int)h % 6) {
            case 0: rr = c; gg = x; break;
            case 1: rr = x; gg = c; break;
            case 2: gg = c; bb = x; break;
            case 3: gg = x; bb = c; break;
            case 4: rr = x; bb = c; break;
            default: rr = c; bb = x; break;
        }
        *r = rr + m; *g = gg + m; *b = bb + m;
    } else if (mode == MODE_TEMP) {
        // Tanner Helland's black-body approximation
        float t = kelvin / 100.0f;
        *r = t <= 66 ? 1 : clamp01(329.7f * powf(t - 60, -0.1332f) / 255);
        *g = t <= 66 ? clamp01((99.47f * logf(t) - 161.1f) / 255) : clamp01(288.1f * powf(t - 60, -0.0755f) / 255);
        *b = t >= 66 ? 1 : t <= 19 ? 0 : clamp01((138.5f * logf(t - 10) - 305.0f) / 255);
    } else {
        float Y = 1, X = cie_y > 0 ? cie_x * Y / cie_y : 0, Z = cie_y > 0 ? (1 - cie_x - cie_y) * Y / cie_y : 0;
        float rr = 3.2406f * X - 1.5372f * Y - 0.4986f * Z;
        float gg = -0.9689f * X + 1.8758f * Y + 0.0415f * Z;
        float bb = 0.0557f * X - 0.2040f * Y + 1.0570f * Z;
        float mx = fmaxf(rr, fmaxf(gg, bb));
        if (mx <= 0) mx = 1;
        *r = clamp01(rr / mx); *g = clamp01(gg / mx); *b = clamp01(bb / mx);
    }
}

static void draw(void) {
    int w = pax_buf_get_width(&fb), h = pax_buf_get_height(&fb);
    pax_background(&fb, 0xFF101018);
    float r, g, b;
    lamp_rgb(&r, &g, &b);
    float k = on ? 0.15f + 0.85f * level / 100.0f : 0;
    pax_col_t col = pax_col_rgb((uint8_t)(r * k * 255), (uint8_t)(g * k * 255), (uint8_t)(b * k * 255));
    int cx = w / 2, cy = h / 2 - 10, rad = (h < w ? h : w) / 3;
    if (on) pax_draw_circle(&fb, pax_col_argb(60, (uint8_t)(r * 255), (uint8_t)(g * 255), (uint8_t)(b * 255)), cx, cy, rad + 30);
    pax_draw_circle(&fb, on ? col : 0xFF303038, cx, cy, rad);
    const pax_font_t* f = pax_font_sky_mono;
    pax_draw_text(&fb, 0xFFFFFFFF, f, 18, 10, 8, "Matter light");
    char line[96];
    snprintf(line, sizeof line, "%s  %d%%", on ? "ON" : "OFF", level);
    pax_vec2f sz = pax_text_size(f, 18, line);
    pax_draw_text(&fb, 0xFFFFFFFF, f, 18, w - 10 - sz.x, 8, line);
    pax_draw_text(&fb, 0xFFB0B0B0, f, 18, 10, h - 56, status);
    pax_draw_text(&fb, 0xFF808080, f, 18, 10, h - 28, "Enter: on/off   Esc: quit");
    bsp_display_blit(0, 0, h_res, v_res, pax_buf_get_pixels(&fb));
}

static void draw_task(void* arg) {
    for (;;) {
        if (dirty) {
            dirty = false;
            xSemaphoreTake(lock, portMAX_DELAY);
            draw();
            xSemaphoreGive(lock);
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

static void input_task(void* arg) {
    QueueHandle_t q = arg;
    for (;;) {
        bsp_input_event_t e;
        if (xQueueReceive(q, &e, portMAX_DELAY) != pdTRUE) continue;
        if (e.type == INPUT_EVENT_TYPE_NAVIGATION && e.args_navigation.state) {
            switch (e.args_navigation.key) {
                case BSP_INPUT_NAVIGATION_KEY_ESC:
                case BSP_INPUT_NAVIGATION_KEY_F1:
                    bsp_device_restart_to_launcher();
                    break;
                case BSP_INPUT_NAVIGATION_KEY_RETURN:
                    toggle = true;
                    break;
                default: break;
            }
        }
    }
}

// "SHOT" on the console (115200) sends the framebuffer, for documentation screenshots
static void console_task(void* arg) {
    uart_driver_install(UART_NUM_0, 1024, 0, 0, NULL, 0);
    char got[4] = {0};
    for (;;) {
        uint8_t c;
        if (uart_read_bytes(UART_NUM_0, &c, 1, portMAX_DELAY) != 1) continue;
        memmove(got, got + 1, 3);
        got[3] = c;
        if (memcmp(got, "SHOT", 4) == 0) {
            xSemaphoreTake(lock, portMAX_DELAY);
            esp_log_level_set("*", ESP_LOG_NONE);
            vTaskDelay(pdMS_TO_TICKS(200));
            printf("\nSHOTBEGIN %u %u\n", (unsigned)h_res, (unsigned)v_res);
            fflush(stdout);
            uart_write_bytes(UART_NUM_0, pax_buf_get_pixels(&fb), h_res * v_res * 3);
            uart_wait_tx_done(UART_NUM_0, portMAX_DELAY);
            printf("\nSHOTEND\n");
            esp_log_level_set("*", ESP_LOG_INFO);
            xSemaphoreGive(lock);
        }
    }
}

bool lamp_toggle_requested(void) {
    bool t = toggle;
    toggle = false;
    return t;
}

void lamp_set_status(const char* text) {
    snprintf(status, sizeof status, "%s", text);
    ESP_LOGI(TAG, "%s", text);
    changed();
}

esp_err_t lamp_init(void) {
    lock = xSemaphoreCreateMutex();
    bsp_configuration_t config = {.display = {.requested_color_format = BSP_DISPLAY_COLOR_FORMAT_24_888RGB, .num_fbs = 1}};
    ESP_ERROR_CHECK(bsp_device_initialize(&config));
    bsp_display_color_format_t format;
    bsp_display_endianness_t   endian;
    ESP_ERROR_CHECK(bsp_display_get_parameters(&h_res, &v_res, &format, &endian));
    pax_buf_init(&fb, NULL, h_res, v_res, format == BSP_DISPLAY_COLOR_FORMAT_16_565RGB ? PAX_BUF_16_565RGB : PAX_BUF_24_888RGB);
    pax_buf_reversed(&fb, endian == BSP_DISPLAY_ENDIAN_BIG);
    switch (bsp_display_get_default_rotation()) {
        case BSP_DISPLAY_ROTATION_90: pax_buf_set_orientation(&fb, PAX_O_ROT_CCW); break;
        case BSP_DISPLAY_ROTATION_180: pax_buf_set_orientation(&fb, PAX_O_ROT_HALF); break;
        case BSP_DISPLAY_ROTATION_270: pax_buf_set_orientation(&fb, PAX_O_ROT_CW); break;
        default: break;
    }
    bsp_display_set_backlight_brightness(100);
    QueueHandle_t input;
    ESP_ERROR_CHECK(bsp_input_get_queue(&input));
    xTaskCreate(draw_task, "lamp_draw", 4096, NULL, 3, NULL);
    xTaskCreate(input_task, "lamp_input", 3072, input, 4, NULL);
    xTaskCreate(console_task, "lamp_console", 3072, NULL, 2, NULL);

    lamp_set_status("Connecting to WiFi");
    bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_APPLICATION);
    esp_err_t res = wifi_remote_initialize();
    if (res == ESP_OK) res = esp_hosted_connect_to_slave() == 0 ? ESP_OK : ESP_FAIL;
    if (res == ESP_OK) res = wifi_connection_init_stack();
    if (res == ESP_OK) res = wifi_connect_try_all();
    if (res != ESP_OK) {
        lamp_set_status("No WiFi: set up a network in the launcher");
        return res;
    }
    lamp_set_status("WiFi connected, starting Matter");
    return ESP_OK;
}

esp_err_t led_driver_set_power(led_driver_handle_t h, bool v) { on = v; changed(); return ESP_OK; }
esp_err_t led_driver_set_brightness(led_driver_handle_t h, uint8_t v) { level = v; changed(); return ESP_OK; }
esp_err_t led_driver_set_hue(led_driver_handle_t h, uint16_t v) { hue = v % 360; mode = MODE_HS; changed(); return ESP_OK; }
esp_err_t led_driver_set_saturation(led_driver_handle_t h, uint8_t v) { sat = v; mode = MODE_HS; changed(); return ESP_OK; }
esp_err_t led_driver_set_temperature(led_driver_handle_t h, uint32_t v) { kelvin = v; mode = MODE_TEMP; changed(); return ESP_OK; }
esp_err_t led_driver_set_xy(led_driver_handle_t h, uint16_t x, uint16_t y) {
    cie_x = x / 65535.0f; cie_y = y / 65535.0f; mode = MODE_XY; changed(); return ESP_OK;
}
