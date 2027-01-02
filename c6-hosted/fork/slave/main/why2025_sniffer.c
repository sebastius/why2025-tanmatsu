// WHY2025 badge: a Wi-Fi sniffer for the P4. ESP-Hosted does not forward promiscuous mode, so the C6 runs Espressif's
// own esp_wifi_set_promiscuous() here and passes the frames on over ESP-Hosted's custom messages, batched, and cut
// to the first snaplen bytes (up to whole frames): on a busy channel the link and the buffer cannot keep every frame,
// and the frames that do not fit are counted as lost. Everything of ours for it is in this file; ESP-Hosted itself
// only gets the call in app_main() and the line in CMakeLists.txt.
//
// The P4 side is components/why-radio (why_sniffer.h). Messages, all starting with VERSION:
//   P4 -> C6  {1, START, filter (4 bytes LE, WIFI_PROMIS_FILTER_MASK_*; 0 = all), snaplen, channel (0 = keep)}
//             {1, START2, filter (4 bytes LE), snaplen (2 bytes LE, up to whole frames), channel}
//             {1, STOP}
//             {1, SET_CHANNEL, channel}
//   C6 -> P4  {1, RESULT, command, esp_err_t (4 bytes LE)}    the answer to every command
//             after START: {1, FRAMES, lost (2 bytes LE), count, frames...}, each frame:
//                 type (wifi_promiscuous_pkt_type_t), channel, rssi, length (2 bytes LE, whole frame with FCS),
//                 timestamp (4 bytes LE, us), caplen (at most 128), caplen bytes from the start of the 802.11 header
//             after START2: {1, FRAMES2, lost (2 bytes LE), count, frames...}, the same but caplen is 2 bytes LE
// MISC frames (MIMO and such) come without content from Espressif's driver: caplen 0.
// Wi-Fi must be started (the app's esp_wifi_start()); when connected to an AP the channel is the AP's.
#include "why2025_sniffer.h"
#include <string.h>
#include "esp_hosted_peer_data.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"

#define MSG_ID       0x57485953  // "WHYS"
#define VERSION      1
#define OLD_SNAPLEN  128         // the most START (one byte) may ask for
#define BATCH        4096        // send when a batch reaches this; one frame alone may go up to MAX_MESSAGE
#define MAX_MESSAGE  (5 + 12 + 4096)
#define FLUSH_MS     50
#define RING_BYTES   (40 * 1024)

enum { START = 1, STOP, SET_CHANNEL, START2 };
enum { RESULT = 0x81, FRAMES, FRAMES2 = 0x84 };

typedef struct {
    uint8_t  type, channel;
    int8_t   rssi;
    uint16_t length, caplen;
    uint32_t timestamp;
} frame_head_t;

static const char* const TAG = "why_sniffer";
static RingbufHandle_t   ring;
static volatile uint16_t snaplen = 64;
static volatile bool     wide;  // START2: FRAMES2 with two-byte caplen
static volatile uint32_t lost;

// In the Wi-Fi task: copy and go
static void on_frame(void* buf, wifi_promiscuous_pkt_type_t type) {
    const wifi_promiscuous_pkt_t* pkt = buf;
    frame_head_t                  h   = {
                                   .type      = type,
                                   .channel   = pkt->rx_ctrl.channel,
                                   .rssi      = pkt->rx_ctrl.rssi,
                                   .length    = pkt->rx_ctrl.sig_len,
                                   .timestamp = pkt->rx_ctrl.timestamp,
    };
    h.caplen = type == WIFI_PKT_MISC ? 0 : (h.length < snaplen ? h.length : snaplen);
    void* item;
    if (xRingbufferSendAcquire(ring, &item, sizeof(h) + h.caplen, 0) != pdTRUE) {
        lost++;
        return;
    }
    memcpy(item, &h, sizeof(h));
    memcpy((uint8_t*)item + sizeof(h), pkt->payload, h.caplen);
    xRingbufferSendComplete(ring, item);
}

static void send_batch(uint8_t* batch, size_t used, size_t count) {
    uint32_t l = lost;
    lost       = 0;
    batch[0] = VERSION, batch[1] = wide ? FRAMES2 : FRAMES;
    batch[2] = l > 0xFFFF ? 0xFF : l & 0xFF, batch[3] = l > 0xFFFF ? 0xFF : (l >> 8) & 0xFF, batch[4] = count;
    esp_hosted_send_custom_data(MSG_ID, batch, used);
}

static void sender(void* arg) {
    static uint8_t batch[MAX_MESSAGE];
    size_t         used = 5, count = 0;
    for (;;) {
        size_t              size;
        const frame_head_t* h = xRingbufferReceive(ring, &size, pdMS_TO_TICKS(FLUSH_MS));
        if (!h) {
            if (count) send_batch(batch, used, count), used = 5, count = 0;
            continue;
        }
        size_t need = (wide ? 11 : 10) + h->caplen;
        if (count && (used + need > BATCH || count == 255)) send_batch(batch, used, count), used = 5, count = 0;
        if (5 + need <= MAX_MESSAGE) {
            uint8_t* p = batch + used;
            p[0] = h->type, p[1] = h->channel, p[2] = (uint8_t)h->rssi;
            p[3] = h->length & 0xFF, p[4] = h->length >> 8;
            memcpy(p + 5, &h->timestamp, 4);
            p[9] = h->caplen & 0xFF;
            if (wide) p[10] = h->caplen >> 8;
            memcpy(p + (wide ? 11 : 10), h + 1, h->caplen);
            used += need;
            count++;
        }
        vRingbufferReturnItem(ring, (void*)h);
        if (used >= BATCH) send_batch(batch, used, count), used = 5, count = 0;
    }
}

static esp_err_t start(uint32_t mask, uint16_t len, uint8_t channel, bool two_bytes) {
    snaplen                          = len;
    wide                             = two_bytes;
    wifi_promiscuous_filter_t filter = {.filter_mask = mask ? mask : WIFI_PROMIS_FILTER_MASK_ALL};
    esp_err_t                 res    = esp_wifi_set_promiscuous_filter(&filter);
    if (res == ESP_OK) res = esp_wifi_set_promiscuous_rx_cb(on_frame);
    if (res == ESP_OK) res = esp_wifi_set_promiscuous(true);
    if (res == ESP_OK && channel) res = esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    return res;
}

static esp_err_t command(const uint8_t* m, size_t len) {
    switch (m[1]) {
        case START:
            if (len < 8) return ESP_ERR_INVALID_SIZE;
            return start(m[2] | m[3] << 8 | m[4] << 16 | (uint32_t)m[5] << 24, m[6] > OLD_SNAPLEN ? OLD_SNAPLEN : m[6],
                         m[7], false);
        case START2: {
            if (len < 9) return ESP_ERR_INVALID_SIZE;
            uint16_t s = m[6] | m[7] << 8;
            return start(m[2] | m[3] << 8 | m[4] << 16 | (uint32_t)m[5] << 24, s > 4096 ? 4096 : s, m[8], true);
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
    ring = xRingbufferCreate(RING_BYTES, RINGBUF_TYPE_NOSPLIT);
    if (!ring || xTaskCreate(sender, "why_sniffer", 3072, NULL, 4, NULL) != pdPASS ||
        esp_hosted_register_custom_callback(MSG_ID, on_message) != ESP_OK) {
        ESP_LOGE(TAG, "no sniffer for the P4");
    }
}
