// WHY2025 display test: RGB565, 2 framebuffers (Supaplex config).
// Phase A (5 s): blit from a separate PSRAM buffer -> horizontal red/green/blue bands.
// Phase B (5 s): draw into the driver's back framebuffer and flip -> vertical red/green/blue bands.
#include <string.h>
#include "bsp/device.h"
#include "bsp/display.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char* TAG = "disptest";
#define RED   0xF800
#define GREEN 0x07E0
#define BLUE  0x001F

static void fill(uint16_t* fb, size_t w, size_t h, bool vertical) {
    for (size_t y = 0; y < h; y++)
        for (size_t x = 0; x < w; x++) {
            size_t   band = (vertical ? x : y) * 3 / (vertical ? w : h);
            fb[y * w + x] = band == 0 ? RED : band == 1 ? GREEN : BLUE;
        }
}

void app_main(void) {
    bsp_configuration_t cfg = {.display = {.requested_color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB, .num_fbs = 2}};
    ESP_ERROR_CHECK(bsp_device_initialize(&cfg));
    size_t w, h;
    bsp_display_color_format_t fmt;
    ESP_ERROR_CHECK(bsp_display_get_parameters(&w, &h, &fmt, NULL));
    ESP_LOGI(TAG, "panel %ux%u fmt %d", (unsigned)w, (unsigned)h, (int)fmt);
    esp_lcd_panel_handle_t panel;
    ESP_ERROR_CHECK(bsp_display_get_panel(&panel));
    uint16_t *fb0 = NULL, *fb1 = NULL;
    ESP_ERROR_CHECK(esp_lcd_dpi_panel_get_frame_buffer(panel, 2, (void**)&fb0, (void**)&fb1));
    ESP_LOGI(TAG, "fb0 %p fb1 %p", fb0, fb1);
    uint16_t* scratch = heap_caps_aligned_calloc(64, 1, w * h * 2, MALLOC_CAP_SPIRAM);
    while (1) {
        ESP_LOGI(TAG, "Phase A: blit horizontal bands");
        fill(scratch, w, h, false);
        esp_cache_msync(scratch, w * h * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        ESP_LOGI(TAG, "blit: %s", esp_err_to_name(bsp_display_blit(0, 0, w, h, scratch)));
        bsp_display_wait(1000);
        vTaskDelay(pdMS_TO_TICKS(5000));
        ESP_LOGI(TAG, "Phase B: framebuffer flip vertical bands");
        fill(fb1, w, h, true);
        ESP_LOGI(TAG, "flip: %s", esp_err_to_name(bsp_display_blit(0, 0, w, h, fb1)));
        bsp_display_wait(1000);
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}
