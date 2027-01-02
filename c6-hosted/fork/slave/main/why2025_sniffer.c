// WHY2025 badge: a Wi-Fi sniffer for the P4. ESP-Hosted does not forward promiscuous mode, so the C6 runs Espressif's
// own esp_wifi_set_promiscuous() here and passes the frames on over ESP-Hosted's custom messages, batched, and cut
// to the first SNAPLEN bytes: the link cannot carry every frame of a busy channel. Everything of ours for it is in
// this file; ESP-Hosted itself only gets the call in app_main() and the line in CMakeLists.txt.
//
// The P4 side is components/why-radio (why_sniffer.h). Messages, all starting with VERSION:
//   P4 -> C6  {1, START, filter (4 bytes LE, WIFI_PROMIS_FILTER_MASK_*; 0 = all), snaplen, channel (0 = keep)}
//             {1, STOP}
//             {1, SET_CHANNEL, channel}
//   C6 -> P4  {1, RESULT, command, esp_err_t (4 bytes LE)}    the answer to every command
//             {1, FRAMES, lost (2 bytes LE), count, frames...}   each frame:
//                 type (wifi_promiscuous_pkt_type_t), channel, rssi, length (2 bytes LE, whole frame),
//                 timestamp (4 bytes LE, us), caplen, caplen bytes from the start of the 802.11 header
// Wi-Fi must be started (the app's esp_wifi_start()); when connected to an AP the channel is the AP's.
#include "why2025_sniffer.h"
#include <string.h>
#include "esp_hosted_peer_data.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#define MSG_ID      0x57485953  // "WHYS"
#define VERSION     1
#define MAX_SNAPLEN 128
#define BATCH       1400        // bytes per message to the P4
#define FLUSH_MS    50

enum { START = 1, STOP, SET_CHANNEL };
enum { RESULT = 0x81, FRAMES };

typedef struct {
    uint8_t  type, channel, caplen;
    int8_t   rssi;
    uint16_t length;
    uint32_t timestamp;
    uint8_t  data[MAX_SNAPLEN];
} frame_t;

static const char* const TAG = "why_sniffer";
static QueueHandle_t     frames;
static volatile uint8_t  snaplen = 64;
static volatile uint32_t lost;

// In the Wi-Fi task: copy and go
static void on_frame(void* buf, wifi_promiscuous_pkt_type_t type) {
    const wifi_promiscuous_pkt_t* pkt = buf;
    frame_t                       f   = {
                                  .type      = type,
                                  .channel   = pkt->rx_ctrl.channel,
                                  .rssi      = pkt->rx_ctrl.rssi,
                                  .length    = pkt->rx_ctrl.sig_len,
                                  .timestamp = pkt->rx_ctrl.timestamp,
    };
    f.caplen = f.length < snaplen ? f.length : snaplen;
    memcpy(f.data, pkt->payload, f.caplen);
    if (xQueueSend(frames, &f, 0) != pdTRUE) lost++;
}

static void sender(void* arg) {
    static uint8_t batch[BATCH];
    size_t         used = 0, count = 0;
    frame_t        f;
    for (;;) {
        bool got = xQueueReceive(frames, &f, pdMS_TO_TICKS(FLUSH_MS)) == pdTRUE;
        size_t need = got ? 10 + f.caplen : 0;
        if (count && (!got || used + need > BATCH || count == 255)) {
            uint32_t l = lost;
            lost       = 0;
            batch[0] = VERSION, batch[1] = FRAMES, batch[2] = l > 0xFFFF ? 0xFF : l & 0xFF;
            batch[3] = l > 0xFFFF ? 0xFF : (l >> 8) & 0xFF, batch[4] = count;
            esp_hosted_send_custom_data(MSG_ID, batch, used);
            count = 0;
        }
        if (!got) continue;
        if (!count) used = 5;
        uint8_t* p = batch + used;
        p[0] = f.type, p[1] = f.channel, p[2] = (uint8_t)f.rssi;
        p[3] = f.length & 0xFF, p[4] = f.length >> 8;
        memcpy(p + 5, &f.timestamp, 4);
        p[9] = f.caplen;
        memcpy(p + 10, f.data, f.caplen);
        used += 10 + f.caplen;
        count++;
    }
}

static esp_err_t command(const uint8_t* m, size_t len) {
    switch (m[1]) {
        case START: {
            if (len < 8) return ESP_ERR_INVALID_SIZE;
            uint32_t mask = m[2] | m[3] << 8 | m[4] << 16 | (uint32_t)m[5] << 24;
            snaplen       = m[6] > MAX_SNAPLEN ? MAX_SNAPLEN : m[6];
            wifi_promiscuous_filter_t filter = {.filter_mask = mask ? mask : WIFI_PROMIS_FILTER_MASK_ALL};
            esp_err_t res = esp_wifi_set_promiscuous_filter(&filter);
            if (res == ESP_OK) res = esp_wifi_set_promiscuous_rx_cb(on_frame);
            if (res == ESP_OK) res = esp_wifi_set_promiscuous(true);
            if (res == ESP_OK && m[7]) res = esp_wifi_set_channel(m[7], WIFI_SECOND_CHAN_NONE);
            return res;
        }
        case STOP:
            return esp_wifi_set_promiscuous(false);
        case SET_CHANNEL:
            return len < 3 ? ESP_ERR_INVALID_SIZE : esp_wifi_set_channel(m[2], WIFI_SECOND_CHAN_NONE);
        default:
            return ESP_ERR_NOT_SUPPORTED;
    }
}

static void on_message(uint32_t msg_id, const uint8_t* data, size_t len) {
    if (len < 2 || data[0] != VERSION) return;
    int32_t res      = command(data, len);
    uint8_t answer[] = {VERSION, RESULT, data[1], res & 0xFF, (res >> 8) & 0xFF, (res >> 16) & 0xFF, (res >> 24) & 0xFF};
    esp_hosted_send_custom_data(MSG_ID, answer, sizeof(answer));
}

void why2025_sniffer_start(void) {
    frames = xQueueCreate(48, sizeof(frame_t));
    if (!frames || xTaskCreate(sender, "why_sniffer", 3072, NULL, 4, NULL) != pdPASS ||
        esp_hosted_register_custom_callback(MSG_ID, on_message) != ESP_OK) {
        ESP_LOGE(TAG, "no sniffer for the P4");
    }
}
