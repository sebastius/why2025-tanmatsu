// Badge side of gfx: BSP display init and showing the frame.
// The WHY2025 BSP copies a whole-screen app buffer into its back framebuffer with the PPA (DMA) and swaps at
// the end of a refresh (components/badge-bsp/targets/why2025/badge_bsp_display.c, bsp_display_blit), so the
// CPU cache is written back first.
#include "bsp/device.h"
#include "bsp/display.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "gfx.h"

static const char* TAG = "cpc-gfx";

bool gfx_init(void) {
    bsp_configuration_t cfg = {.display = {.requested_color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB, .num_fbs = 2}};
    if (bsp_device_initialize(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "BSP init failed");
        return false;
    }
    size_t w = 0, h = 0;
    bsp_display_get_parameters(&w, &h, NULL, NULL);
    if (w != GFX_W || h != GFX_H) {
        ESP_LOGE(TAG, "unexpected panel %ux%u (this build is for the WHY2025 badge, 720x720)", (unsigned)w, (unsigned)h);
        return false;
    }
    gfx_fb = heap_caps_aligned_calloc(64, 1, GFX_W * GFX_H * 2, MALLOC_CAP_SPIRAM);
    return gfx_fb != NULL;
}

void gfx_present(void) {
    esp_cache_msync(gfx_fb, GFX_W * GFX_H * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    bsp_display_blit(0, 0, GFX_W, GFX_H, gfx_fb);
}
