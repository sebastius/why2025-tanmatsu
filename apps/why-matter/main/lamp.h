// The badge screen as a Matter light: replaces esp-matter's led_driver.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void* led_driver_handle_t;

esp_err_t lamp_init(void);                       // display, WiFi, then the draw task
void      lamp_set_status(const char* text);     // status line on the screen
bool      lamp_toggle_requested(void);           // Enter/A pressed since the last call

esp_err_t led_driver_set_power(led_driver_handle_t h, bool on);
esp_err_t led_driver_set_brightness(led_driver_handle_t h, uint8_t percent);
esp_err_t led_driver_set_hue(led_driver_handle_t h, uint16_t hue);
esp_err_t led_driver_set_saturation(led_driver_handle_t h, uint8_t percent);
esp_err_t led_driver_set_temperature(led_driver_handle_t h, uint32_t kelvin);
esp_err_t led_driver_set_xy(led_driver_handle_t h, uint16_t x, uint16_t y);

#ifdef __cplusplus
}
#endif
