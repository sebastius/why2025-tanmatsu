// SPDX-FileCopyrightText: 2025 Nicolai Electronics
// SPDX-License-Identifier: MIT

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "bsp/device.h"
#include "bsp/i2c.h"
#include "bsp/macro.h"
#include "esp_err.h"
#include "sdkconfig.h"

// On the WHY2025, DMA writes to the PSRAM (the SD card) flip bits from 140 MHz, writes by the CPU from 160 MHz
// (tools/psram-test of why2025-tanmatsu): the M.2 card feeds the PSRAM IO from 3.3 V instead of 1.8 V.
// Modules with the supply mod run fine at 200 MHz. CONFIG_SPIRAM_SPEED_WHY_SELECT picks 120 or 200 MHz at
// boot from a marker in flash; CONFIG_SPIRAM_SPEED_120M is the fixed safe clock. Both need tools/patch_esp_idf.sh:
// stock ESP-IDF has neither and silently falls back to 200 MHz for an unknown one.
#if CONFIG_SPIRAM && CONFIG_SPIRAM_SPEED > 120 && !CONFIG_SPIRAM_SPEED_WHY_SELECT
#error "PSRAM above 120 MHz is not reliable on the WHY2025: set CONFIG_SPIRAM_SPEED_WHY_SELECT or _120M (needs tools/patch_esp_idf.sh)"
#endif

static i2c_master_bus_handle_t i2c_bus_handle_internal   = NULL;
static SemaphoreHandle_t       i2c_concurrency_semaphore = NULL;

static char const device_name[]         = "WHY2025";
static char const device_manufacturer[] = "WHY2025 team:badge";

esp_err_t bsp_device_initialize_custom(void) {
    BSP_RETURN_ON_FAILURE(bsp_i2c_primary_bus_get_handle(&i2c_bus_handle_internal));
    BSP_RETURN_ON_FAILURE(bsp_i2c_primary_bus_get_semaphore(&i2c_concurrency_semaphore));
    return ESP_OK;
}

bool bsp_device_get_initialized_without_coprocessor(void) {
    return false;
}

esp_err_t bsp_device_get_name(char* output, uint8_t buffer_length) {
    if (output == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(output, device_name, buffer_length);
    return ESP_OK;
}

esp_err_t bsp_device_get_manufacturer(char* output, uint8_t buffer_length) {
    if (output == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(output, device_manufacturer, buffer_length);
    return ESP_OK;
}
