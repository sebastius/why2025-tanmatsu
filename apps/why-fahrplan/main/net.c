// WiFi through the ESP32-C6 (ESP-Hosted), using the networks saved in the launcher.
#include "net.h"
#include <stdio.h>
#include "bsp/power.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "wifi_connection.h"
#include "wifi_remote.h"

static const char*   TAG = "net";
static volatile int  state;  // 0 starting, 1 connecting, 2 connected, 3 failed / no networks, 4 no radio
static char          status[48] = "WiFi: starting";

static void update_status(void) {
    switch (state) {
        case 0: snprintf(status, sizeof(status), "WiFi: starting"); break;
        case 1: snprintf(status, sizeof(status), "WiFi: connecting"); break;
        case 2: {
            esp_netif_ip_info_t ip = {0};
            esp_netif_t*        n  = wifi_get_netif();
            if (n) esp_netif_get_ip_info(n, &ip);
            snprintf(status, sizeof(status), "WiFi " IPSTR, IP2STR(&ip.ip));
            break;
        }
        case 3: snprintf(status, sizeof(status), "WiFi: not connected"); break;
        default: snprintf(status, sizeof(status), "WiFi: no radio"); break;
    }
}

static void net_task(void* arg) {
    bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_APPLICATION);
    if (wifi_remote_initialize() != ESP_OK || wifi_connection_init_stack() != ESP_OK) {
        ESP_LOGE(TAG, "radio not responding");
        state = 4;
        update_status();
        vTaskDelete(NULL);
        return;
    }
    for (;;) {
        if (!wifi_connection_is_connected()) {
            state = 1;
            update_status();
            if (wifi_connect_try_all() == ESP_OK) {
                state = 2;
                static bool sntp_started;
                if (!sntp_started) {  // the clock, for "now" in the Fahrplan
                    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
                    sntp_started           = esp_netif_sntp_init(&sntp) == ESP_OK;
                }
            } else {
                state = 3;
            }
            update_status();
            if (state != 2) {
                vTaskDelay(pdMS_TO_TICKS(10000));
                continue;
            }
        } else if (state != 2) {
            state = 2;
            update_status();
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

void net_start(void) { xTaskCreatePinnedToCore(net_task, "net", 6144, NULL, 5, NULL, 1); }
bool net_is_connected(void) { return state == 2; }

bool net_wait_connected(int timeout_ms) {
    for (int t = 0; t < timeout_ms && state != 2; t += 100) {
        if (state == 4) return false;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return state == 2;
}

const char* net_status(void) { return status; }
