// WHY2025 badge: the C6 as 802.15.4 radio (OpenThread RCP) for Thread and Zigbee stacks on the P4. This is
// Espressif's own RCP (as examples/openthread/ot_rcp) on the C6's UART0: the P4 talks spinel to it on its
// GPIO15 (from the C6's TX) and GPIO16 (to the C6's RX), the lines tools/c6-uart-bridge uses to flash the C6.
// Wi-Fi and Bluetooth keep going over ESP-Hosted; the three share the C6's radio (RF coexistence).
// Everything of ours for it is in this file; ESP-Hosted itself only gets the call in app_main() and the
// line in CMakeLists.txt. Without CONFIG_OPENTHREAD_RADIO the function does nothing.
#include "why2025_thread.h"
#include "sdkconfig.h"

#if CONFIG_OPENTHREAD_RADIO
#include "esp_log.h"
#include "esp_openthread.h"
#include "esp_openthread_types.h"
#include "esp_vfs_eventfd.h"

static const char* const TAG = "why_thread";

void why2025_thread_start(void) {
    // eventfds: the OpenThread task queue and the radio driver
    const esp_vfs_eventfd_config_t eventfd = {.max_fds = 2};
    esp_err_t                      res     = esp_vfs_eventfd_register(&eventfd);
    if (res != ESP_OK && res != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "eventfd: %s", esp_err_to_name(res));
        return;
    }
    static esp_openthread_config_t config = {
        .platform_config =
            {
                .radio_config = {.radio_mode = RADIO_MODE_NATIVE},
                .host_config =
                    {
                        .host_connection_mode = HOST_CONNECTION_MODE_RCP_UART,
                        .host_uart_config =
                            {
                                .port = 0,
                                .uart_config =
                                    {
                                        .baud_rate  = 460800,
                                        .data_bits  = UART_DATA_8_BITS,
                                        .parity     = UART_PARITY_DISABLE,
                                        .stop_bits  = UART_STOP_BITS_1,
                                        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
                                        .source_clk = UART_SCLK_DEFAULT,
                                    },
                                .rx_pin = 17,  // U0RXD, from P4 GPIO16
                                .tx_pin = 16,  // U0TXD, to P4 GPIO15
                            },
                    },
                .port_config = {.storage_partition_name = "nvs", .netif_queue_size = 10, .task_queue_size = 10},
            },
    };
    res = esp_openthread_start(&config);
    if (res != ESP_OK) ESP_LOGE(TAG, "802.15.4 radio for the P4: %s", esp_err_to_name(res));
}
#else
void why2025_thread_start(void) {}
#endif
