// Holds the WHY2025 badge's ESP32-C6 in ROM download mode so it can be
// flashed over its own USB-C port. P4 GPIO12 = C6 CHIP_PU, GPIO13 = C6 BOOT (GPIO9).
#include <stdio.h>
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define C6_CHIP_PU GPIO_NUM_12
#define C6_BOOT    GPIO_NUM_13

void app_main(void) {
    gpio_config_t cfg = {
        .pin_bit_mask = BIT64(C6_CHIP_PU) | BIT64(C6_BOOT),
        .mode         = GPIO_MODE_OUTPUT,
    };
    gpio_config(&cfg);
    gpio_set_level(C6_BOOT, 0);
    gpio_set_level(C6_CHIP_PU, 0);
    vTaskDelay(pdMS_TO_TICKS(200));
    gpio_set_level(C6_CHIP_PU, 1);
    vTaskDelay(pdMS_TO_TICKS(500));
    printf("C6 held in download mode (BOOT low). Flash it via its USB port.\n");
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
