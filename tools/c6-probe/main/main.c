#include <stdio.h>
#include <ctype.h>
#include "driver/gpio.h"
#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static void try_cfg(int rx, int tx, int boot_level, int reset_pin, int boot_pin) {
    uart_driver_install(UART_NUM_1, 4096, 0, 0, NULL, 0);
    uart_config_t uc = {.baud_rate = 115200, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
                        .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_DEFAULT};
    uart_param_config(UART_NUM_1, &uc);
    uart_set_pin(UART_NUM_1, tx, rx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    gpio_reset_pin(reset_pin); gpio_reset_pin(boot_pin);
    gpio_set_direction(reset_pin, GPIO_MODE_OUTPUT);
    gpio_set_direction(boot_pin, GPIO_MODE_OUTPUT);
    gpio_set_level(boot_pin, boot_level);
    gpio_set_level(reset_pin, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    uart_flush_input(UART_NUM_1);
    gpio_set_level(reset_pin, 1);
    static uint8_t buf[600];
    int n = uart_read_bytes(UART_NUM_1, buf, sizeof(buf) - 1, pdMS_TO_TICKS(1500));
    printf("PROBE rx=%d tx=%d boot=%d rst=%d bootpin=%d -> %d bytes: ", rx, tx, boot_level, reset_pin, boot_pin, n);
    for (int i = 0; i < n && i < 200; i++) putchar(isprint(buf[i]) ? buf[i] : '.');
    printf("\n");
    uart_driver_delete(UART_NUM_1);
}

void app_main(void) {
    vTaskDelay(pdMS_TO_TICKS(300));
    try_cfg(15, 16, 0, 12, 13);
    try_cfg(16, 15, 0, 12, 13);
    try_cfg(15, 16, 1, 12, 13);
    try_cfg(16, 15, 1, 12, 13);
    try_cfg(15, 16, 1, 13, 12);
    try_cfg(16, 15, 1, 13, 12);
    printf("PROBE DONE\n");
}
