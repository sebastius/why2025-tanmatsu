#pragma once
// A Wi-Fi sniffer from the P4: the C6 runs promiscuous mode (c6-hosted/fork/slave/main/why2025_sniffer.c) and
// sends every frame, whole or cut to snaplen bytes, batched. Start Wi-Fi first (esp_wifi_start() through esp_wifi_remote). Needs the
// WHY2025 C6 firmware with the sniffer; with other C6 firmware every call returns ESP_ERR_NOT_SUPPORTED.
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Same values as wifi_promiscuous_pkt_type_t and WIFI_PROMIS_FILTER_MASK_*
enum { WHY_SNIFFER_MGMT = 0, WHY_SNIFFER_CTRL, WHY_SNIFFER_DATA, WHY_SNIFFER_MISC };
#define WHY_SNIFFER_FILTER_ALL  0xFFFFFFFF
#define WHY_SNIFFER_FILTER_MGMT (1 << 0)
#define WHY_SNIFFER_FILTER_CTRL (1 << 1)
#define WHY_SNIFFER_FILTER_DATA (1 << 2)

typedef struct {
    uint8_t        type;      // WHY_SNIFFER_*
    uint8_t        channel;
    int8_t         rssi;      // dBm
    uint16_t       length;    // of the whole frame, with its 4-byte FCS at the end
    uint32_t       timestamp; // us, the C6's clock
    uint16_t       caplen;    // bytes in data, from the start of the 802.11 header (0 for MISC frames)
    const uint8_t* data;
} why_sniffer_frame_t;

// Called in ESP-Hosted's event task: keep it short, copy what you need
typedef void (*why_sniffer_cb_t)(const why_sniffer_frame_t* frame, void* arg);

// snaplen: bytes per frame, WHY_SNIFFER_WHOLE_FRAMES for whole frames. C6 firmware from before 2027-01-02 gives at
// most 128. channel 0: stay on the current one
#define WHY_SNIFFER_WHOLE_FRAMES 4096
esp_err_t why_sniffer_start(uint32_t filter, uint16_t snaplen, uint8_t channel, why_sniffer_cb_t cb, void* arg);
esp_err_t why_sniffer_stop(void);
esp_err_t why_sniffer_set_channel(uint8_t channel);
uint32_t  why_sniffer_lost(void);  // frames the C6 could not pass on since the last call
