// SPDX-License-Identifier: MIT
// WHY2025: power functions of the BSP that this badge has.

#include <stdbool.h>
#include "bsp/power.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "why2025_hardware.h"

static char const TAG[] = "BSP power";
static bool       usb_host_enabled;

// The Tanmatsu switches on 5 V on its USB-A host port here. On the WHY2025 the USB switch connects the data lines of
// the bottom USB-C port to the P4's high-speed USB, so a USB mouse, keyboard or gamepad works with the apps' USB host
// code. Switched off, the port goes back to the C6. There is no 5 V output: the port's VBUS is the charger input,
// which has 5 V only while the side port is plugged into USB power (diode D1); otherwise a powered hub is needed.
esp_err_t bsp_power_set_usb_host_boost_enabled(bool enable) {
    gpio_config_t io = {.pin_bit_mask = 1ULL << BSP_USB_SEL_PIN, .mode = GPIO_MODE_OUTPUT};
    esp_err_t     res = gpio_config(&io);
    if (res != ESP_OK) return res;
    gpio_set_level(BSP_USB_SEL_PIN, enable ? 0 : 1);
    usb_host_enabled = enable;
    ESP_LOGI(TAG, "bottom USB-C port: %s", enable ? "P4 USB host" : "C6");
    return ESP_OK;
}

esp_err_t bsp_power_get_usb_host_boost_enabled(bool* out_enabled) {
    if (out_enabled == NULL) return ESP_ERR_INVALID_ARG;
    *out_enabled = usb_host_enabled;
    return ESP_OK;
}
