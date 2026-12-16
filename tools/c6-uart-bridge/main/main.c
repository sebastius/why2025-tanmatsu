// WHY2025 badge: resets the ESP32-C6 into ROM download mode and bridges the P4's
// console UART0 (CH340, side USB-C port) to the C6's UART0, so esptool on the
// host can flash the C6 at 115200 baud with --before no-reset.
// Pins (verified with tools/c6-probe): P4 GPIO12 = C6 CHIP_PU, GPIO13 = C6 BOOT,
// GPIO15 = P4 RX (from C6 TX), GPIO16 = P4 TX (to C6 RX).
// When the host sends EXIT_MAGIC, the P4 restarts into its own ROM download mode, so the host can
// flash the P4 next without relying on the DTR/RTS reset (the web flasher sends it after the C6).
#include <stdio.h>
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_system.h"
#include "soc/lp_system_reg.h"
#include "soc/soc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define C6_CHIP_PU 12
#define C6_BOOT    13
#define C6_RXD_PIN 15
#define C6_TXD_PIN 16
#define HOST_UART  UART_NUM_0
#define C6_UART    UART_NUM_1

#define EXIT_MAGIC "WHY2025-C6-BRIDGE-EXIT-TO-P4-ROM"

static uint8_t buf[1024];
static size_t  magic_pos;

// Looks for EXIT_MAGIC in the bytes from the host (it may arrive in pieces). Contains no SLIP end
// byte (0xC0), so the C6's loader, which gets it too, ignores it.
static void check_exit(const uint8_t* data, int n) {
    static const char magic[] = EXIT_MAGIC;
    for (int i = 0; i < n; i++) {
        if (data[i] == (uint8_t)magic[magic_pos]) {
            if (++magic_pos == sizeof(magic) - 1) {
                uart_wait_tx_done(UART_NUM_1, pdMS_TO_TICKS(100));
                REG_SET_BIT(LP_SYSTEM_REG_SYS_CTRL_REG, LP_SYSTEM_REG_FORCE_DOWNLOAD_BOOT);
                esp_restart();
            }
        } else {
            magic_pos = data[i] == (uint8_t)magic[0] ? 1 : 0;
        }
    }
}

static void forward(uart_port_t from, uart_port_t to) {
    size_t avail = 0;
    uart_get_buffered_data_len(from, &avail);
    if (avail == 0) return;
    if (avail > sizeof(buf)) avail = sizeof(buf);
    int n = uart_read_bytes(from, buf, avail, 0);
    if (n > 0) uart_write_bytes(to, buf, n);
    if (n > 0 && from == UART_NUM_0) check_exit(buf, n);
}

void app_main(void) {
    uart_config_t uc = {.baud_rate = 115200, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
                        .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
                        .source_clk = UART_SCLK_DEFAULT};
    uart_driver_install(C6_UART, 8192, 8192, 0, NULL, 0);
    uart_param_config(C6_UART, &uc);
    uart_set_pin(C6_UART, C6_TXD_PIN, C6_RXD_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);

    printf("C6-BRIDGE-READY\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(20));
    uart_driver_install(HOST_UART, 8192, 8192, 0, NULL, 0);
    uart_param_config(HOST_UART, &uc);

    gpio_reset_pin(C6_CHIP_PU);
    gpio_reset_pin(C6_BOOT);
    gpio_set_direction(C6_CHIP_PU, GPIO_MODE_OUTPUT);
    gpio_set_direction(C6_BOOT, GPIO_MODE_OUTPUT);
    gpio_set_level(C6_BOOT, 0);
    gpio_set_level(C6_CHIP_PU, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    uart_flush_input(C6_UART);
    gpio_set_level(C6_CHIP_PU, 1);

    while (1) {
        forward(HOST_UART, C6_UART);
        forward(C6_UART, HOST_UART);
        vTaskDelay(1);
    }
}
