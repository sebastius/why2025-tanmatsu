// SPDX-FileCopyrightText: 2025 Nicolai Electronics
// SPDX-License-Identifier: MIT

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "bsp/display.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st7703.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/projdefs.h"
#include "hal/gpio_types.h"
#include "hal/lcd_types.h"
#include "why2025_hardware.h"
#include "why2025_lcd_init_cmds.h"

static char const* TAG = "BSP display";

static esp_ldo_channel_handle_t  ldo_mipi_phy    = NULL;
static SemaphoreHandle_t         flush_semaphore = NULL;
static bool                      color_format_888        = false;
static bool                      bsp_display_initialized = false;
static volatile bool             flush_busy              = false;
static esp_lcd_dsi_bus_handle_t  mipi_dsi_bus    = NULL;
static esp_lcd_panel_io_handle_t mipi_dbi_io     = NULL;
static esp_lcd_panel_handle_t    panel_handle    = NULL;

IRAM_ATTR static bool bsp_display_flush_ready(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t* edata,
                                              void* user_ctx) {
    flush_busy = false;
    xSemaphoreGiveFromISR(flush_semaphore, NULL);
    return true;
}

static esp_err_t bsp_display_enable_dsi_phy_power(void) {
    if (ldo_mipi_phy != NULL) {
        return ESP_OK;
    }
    esp_ldo_channel_config_t ldo_mipi_phy_config = {
        .chan_id    = BSP_DSI_LDO_CHAN,
        .voltage_mv = BSP_DSI_LDO_VOLTAGE_MV,
    };
    return esp_ldo_acquire_channel(&ldo_mipi_phy_config, &ldo_mipi_phy);
}

static esp_err_t bsp_display_reset(void) {
    return ESP_OK;
}

static esp_err_t bsp_display_initialize_panel(const bsp_display_configuration_t* configuration) {
    // Same behaviour as the Tanmatsu BSP: RGB565 unless the application requests RGB888.
    // Like the Tanmatsu, the DSI link and panel run in the same format as the framebuffer
    // (565 -> 888 conversion in the DSI bridge showed only a blue screen on the WHY2025 panel).
    color_format_888 = configuration && configuration->requested_color_format == BSP_DISPLAY_COLOR_FORMAT_24_888RGB;
    size_t num_fbs   = (configuration && configuration->num_fbs > 0) ? configuration->num_fbs : 1;

    ESP_LOGI(TAG, "Initialize MIPI DSI bus");
    esp_lcd_dsi_bus_config_t bus_config = {
        .bus_id             = 0,
        .num_data_lanes     = 2,
        .phy_clk_src        = MIPI_DSI_PHY_CLK_SRC_DEFAULT,
        .lane_bit_rate_mbps = 1000,
    };
    ESP_ERROR_CHECK(esp_lcd_new_dsi_bus(&bus_config, &mipi_dsi_bus));

    ESP_LOGI(TAG, "Install panel IO");
    esp_lcd_dbi_io_config_t dbi_config = {
        .virtual_channel = 0,
        .lcd_cmd_bits    = 8,
        .lcd_param_bits  = 8,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_dbi(mipi_dsi_bus, &dbi_config, &mipi_dbi_io));

    ESP_LOGI(TAG, "Install ST7703 panel driver");
    const esp_lcd_dpi_panel_config_t dpi_config = {.dpi_clk_src        = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
                                                   .dpi_clock_freq_mhz = 47,
                                                   .virtual_channel    = 0,
                                                   .in_color_format    = color_format_888 ? LCD_COLOR_FMT_RGB888 : LCD_COLOR_FMT_RGB565,
                                                   .out_color_format   = color_format_888 ? LCD_COLOR_FMT_RGB888 : LCD_COLOR_FMT_RGB565,
                                                   .num_fbs            = num_fbs,
                                                   .video_timing =
                                                       {
                                                           .h_size            = 720,
                                                           .v_size            = 720,
                                                           .hsync_back_porch  = 120,
                                                           .hsync_pulse_width = 60,
                                                           .hsync_front_porch = 106,
                                                           .vsync_back_porch  = 20,
                                                           .vsync_pulse_width = 4,
                                                           .vsync_front_porch = 20,
                                                       },
                                                   .flags.disable_lp = false};

    st7703_vendor_config_t vendor_config = {.mipi_config =
                                                {
                                                    .dsi_bus    = mipi_dsi_bus,
                                                    .dpi_config = &dpi_config,
                                                },
                                            .init_cmds            = custom_init,
                                            .init_cmds_size       = sizeof(custom_init) / sizeof(st7703_lcd_init_cmd_t),
                                            .init_in_command_mode = true};
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num          = BSP_LCD_RESET_PIN,
        .rgb_ele_order           = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel          = color_format_888 ? 24 : 16,  // sets the panel COLMOD (0x77 / 0x55)
        .vendor_config           = &vendor_config,
        .flags.reset_active_high = 1,
    };

    ESP_ERROR_CHECK(esp_lcd_new_panel_st7703(mipi_dbi_io, &panel_config, &panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_dpi_panel_enable_dma2d(panel_handle));
    return ESP_OK;
}

static esp_err_t bsp_display_initialize_flush(void) {
    flush_semaphore = xSemaphoreCreateBinary();
    if (flush_semaphore == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_lcd_dpi_panel_event_callbacks_t callbacks = {
        .on_color_trans_done = bsp_display_flush_ready,
    };
    return esp_lcd_dpi_panel_register_event_callbacks(panel_handle, &callbacks, NULL);
}

// Public functions

esp_err_t bsp_display_initialize(const bsp_display_configuration_t* configuration) {
    if (bsp_display_initialized) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(bsp_display_enable_dsi_phy_power(), TAG, "Failed to enable DSI PHY power");
    ESP_RETURN_ON_ERROR(bsp_display_reset(), TAG, "Failed to reset display");
    ESP_RETURN_ON_ERROR(bsp_display_initialize_panel(configuration), TAG, "Failed to initialize panel");
    ESP_RETURN_ON_ERROR(bsp_display_initialize_flush(), TAG, "Failed to initialize flush callback");
    bsp_display_initialized = true;
    return ESP_OK;
}

esp_err_t bsp_display_get_parameters(size_t* h_res, size_t* v_res, bsp_display_color_format_t* color_fmt,
                                     bsp_display_endianness_t* data_endian) {
    if (!bsp_display_initialized) {
        return ESP_FAIL;
    }
    if (h_res) {
        *h_res = 720;
    }
    if (v_res) {
        *v_res = 720;
    }
    if (color_fmt) {
        *color_fmt = color_format_888 ? BSP_DISPLAY_COLOR_FORMAT_24_888RGB : BSP_DISPLAY_COLOR_FORMAT_16_565RGB;
    }
    if (data_endian) {
        *data_endian = BSP_DISPLAY_ENDIAN_LITTLE;
    }
    return ESP_OK;
}

esp_err_t bsp_display_get_panel(esp_lcd_panel_handle_t* panel) {
    if (!bsp_display_initialized) {
        return ESP_FAIL;
    }
    *panel = panel_handle;
    return ESP_OK;
}

esp_err_t bsp_display_get_panel_io(esp_lcd_panel_io_handle_t* panel_io) {
    if (!bsp_display_initialized) {
        return ESP_FAIL;
    }
    *panel_io = mipi_dbi_io;
    return ESP_OK;
}

bsp_display_rotation_t bsp_display_get_default_rotation() {
    return BSP_DISPLAY_ROTATION_90;
}

esp_err_t bsp_display_get_backlight_brightness(uint8_t* out_percentage) {
    // The backlight is driven by the ESP32-C6, not controllable from the P4 (yet).
    ESP_RETURN_ON_FALSE(out_percentage, ESP_ERR_INVALID_ARG, TAG, "Percentage output argument is NULL");
    *out_percentage = 100;
    return ESP_OK;
}

esp_err_t bsp_display_set_backlight_brightness(uint8_t percentage) {
    return ESP_OK;
}

esp_err_t bsp_display_blit(size_t x_start, size_t y_start, size_t x_end, size_t y_end, const void* buffer) {
    if (!bsp_display_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    while (flush_busy) {
        if (xSemaphoreTake(flush_semaphore, pdMS_TO_TICKS(1000)) != pdTRUE) {
            ESP_LOGE(TAG, "Timeout while waiting for previous transfer to complete");
            return ESP_ERR_TIMEOUT;
        }
    }
    xSemaphoreTake(flush_semaphore, 0);
    flush_busy    = true;
    esp_err_t res = esp_lcd_panel_draw_bitmap(panel_handle, x_start, y_start, x_end, y_end, buffer);
    if (res != ESP_OK) {
        flush_busy = false;
    }
    return res;
}

esp_err_t bsp_display_wait(uint32_t timeout_ms) {
    if (!flush_busy) {
        return ESP_OK;
    }
    TickType_t timeout_ticks = (timeout_ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    if (xSemaphoreTake(flush_semaphore, timeout_ticks) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (flush_busy) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreGive(flush_semaphore);
    return ESP_OK;
}

bool bsp_display_get_busy(void) {
    return flush_busy;
}

esp_err_t bsp_display_interrupt(void) {
    if (flush_semaphore == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreGive(flush_semaphore);
    return ESP_OK;
}

esp_err_t bsp_display_get_framebuffer(uint8_t** out_framebuffer_ptr) {
    return bsp_display_get_framebuffer_n(0, out_framebuffer_ptr);
}

esp_err_t bsp_display_get_framebuffer_n(uint8_t buffer, uint8_t** out_framebuffer_ptr) {
    if (!bsp_display_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_lcd_dpi_panel_get_frame_buffer(panel_handle, buffer, (void**)out_framebuffer_ptr);
}
