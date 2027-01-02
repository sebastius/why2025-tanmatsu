// Radio test for the WHY2025 badge: ESP-NOW between badges and the Wi-Fi sniffer, both through the C6
// (components/why-radio). Output on the serial log only. Round: 20 s ESP-NOW on channel 1, then the sniffer
// hopping channels 1-13, one second each, counting beacons and the network names seen.
#include <stdio.h>
#include <string.h>
#include "bsp/device.h"
#include "bsp/power.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "why_espnow.h"
#include "why_sniffer.h"
#include "wifi_connection.h"
#include "wifi_remote.h"

static const char* TAG = "radiotest";

static void on_packet(const why_espnow_packet_t* p, void* arg) {
    ESP_LOGI(TAG, "ESP-NOW from " MACSTR " rssi %d ch %u: %.*s", MAC2STR(p->src), p->rssi, p->channel, (int)p->len,
             (const char*)p->data);
}

static volatile int sent_ok, sent_fail;
static void         on_sent(const uint8_t mac[6], bool delivered, void* arg) { delivered ? sent_ok++ : sent_fail++; }

static volatile int frames[4], beacons;
static char         names[32][33];
static volatile int name_count;

static void on_frame(const why_sniffer_frame_t* f, void* arg) {
    if (f->type < 4) frames[f->type]++;
    // Beacon: frame control 0x80, then 24 bytes header, 12 bytes fixed fields, then IEs; IE 0 is the SSID
    if (f->type == WHY_SNIFFER_MGMT && f->caplen > 38 && f->data[0] == 0x80) {
        beacons++;
        uint8_t len = f->data[37];
        if (f->data[36] != 0 || len == 0 || len > 32 || 38 + len > f->caplen) return;
        for (int i = 0; i < name_count; i++) {
            if (strlen(names[i]) == len && !memcmp(names[i], f->data + 38, len)) return;
        }
        if (name_count < 32) {
            memcpy(names[name_count], f->data + 38, len);
            names[name_count][len] = 0;
            name_count++;
        }
    }
}

void app_main(void) {
    bsp_configuration_t config = {0};
    bsp_device_initialize(&config);
    nvs_flash_init();
    bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_APPLICATION);
    if (wifi_remote_initialize() != ESP_OK || wifi_connection_init_stack() != ESP_OK) {
        ESP_LOGE(TAG, "radio not responding");
        return;
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    uint8_t mac[6] = {0};
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    ESP_LOGI(TAG, "Wi-Fi started, C6 STA MAC " MACSTR, MAC2STR(mac));

    for (int round = 1;; round++) {
        ESP_LOGI(TAG, "round %d: ESP-NOW on channel 1", round);
        esp_err_t res = why_espnow_set_channel(1);
        ESP_LOGI(TAG, "set channel: %s", esp_err_to_name(res));
        res = why_espnow_init(on_packet, on_sent, NULL);
        ESP_LOGI(TAG, "ESP-NOW init: %s", esp_err_to_name(res));
        for (int i = 0; i < 10 && res == ESP_OK; i++) {
            char text[48];
            int  n = snprintf(text, sizeof(text), "hello from " MACSTR " #%d", MAC2STR(mac), i);
            esp_err_t r = why_espnow_send(NULL, text, n);
            if (r != ESP_OK) ESP_LOGW(TAG, "send: %s", esp_err_to_name(r));
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
        ESP_LOGI(TAG, "ESP-NOW sent ok %d, failed %d", sent_ok, sent_fail);
        why_espnow_deinit();

        memset((void*)frames, 0, sizeof(frames));
        beacons = name_count = 0;
        res = why_sniffer_start(WHY_SNIFFER_FILTER_MGMT | WHY_SNIFFER_FILTER_DATA, 80, 1, on_frame, NULL);
        ESP_LOGI(TAG, "sniffer start: %s", esp_err_to_name(res));
        for (int ch = 1; ch <= 13 && res == ESP_OK; ch++) {
            why_sniffer_set_channel(ch);
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        why_sniffer_stop();
        ESP_LOGI(TAG, "sniffer: mgmt %d ctrl %d data %d misc %d, beacons %d, lost %lu, networks %d", frames[0],
                 frames[1], frames[2], frames[3], beacons, (unsigned long)why_sniffer_lost(), name_count);
        // Only counts: the names are other people's networks and stay out of the log
    }
}
