#pragma once
// ESP-NOW from the P4: the C6 runs it (c6-hosted/fork/slave/main/why2025_espnow.c) and passes it on over
// ESP-Hosted. Start Wi-Fi first (esp_wifi_start() through esp_wifi_remote). Needs the WHY2025 C6 firmware with
// ESP-NOW; with other C6 firmware every call returns ESP_ERR_NOT_SUPPORTED.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    uint8_t        src[6], dst[6];
    int8_t         rssi;
    uint8_t        channel;
    const uint8_t* data;
    size_t         len;
} why_espnow_packet_t;

// Called in ESP-Hosted's event task: keep them short, copy what you need
typedef void (*why_espnow_recv_cb_t)(const why_espnow_packet_t* packet, void* arg);
typedef void (*why_espnow_sent_cb_t)(const uint8_t mac[6], bool delivered, void* arg);

esp_err_t why_espnow_init(why_espnow_recv_cb_t recv, why_espnow_sent_cb_t sent, void* arg);  // broadcast peer added
esp_err_t why_espnow_deinit(void);
esp_err_t why_espnow_add_peer(const uint8_t mac[6], uint8_t channel, const uint8_t lmk[16]);  // lmk NULL: no encryption
esp_err_t why_espnow_del_peer(const uint8_t mac[6]);
esp_err_t why_espnow_send(const uint8_t mac[6], const void* data, size_t len);  // mac NULL: broadcast; up to 1470 bytes
esp_err_t why_espnow_set_pmk(const uint8_t pmk[16]);
esp_err_t why_espnow_set_channel(uint8_t channel);  // only while not connected to an access point
