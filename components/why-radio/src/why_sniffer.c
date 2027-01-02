#include "why_sniffer.h"
#include <string.h>
#include "why_radio.h"

#define MSG_ID 0x57485953  // "WHYS", see c6-hosted/fork/slave/main/why2025_sniffer.c
enum { START = 1, STOP, SET_CHANNEL, START2 };
enum { FRAMES = 0x82, FRAMES2 = 0x84 };

static void             on_message(uint32_t msg_id, const uint8_t* data, size_t len);
static why_radio_link_t link = {.msg_id = MSG_ID, .on_message = on_message};
static why_sniffer_cb_t frame_cb;
static void*            cb_arg;
static volatile uint32_t lost;

static void on_message(uint32_t msg_id, const uint8_t* data, size_t len) {
    if (len < 2 || data[0] != WHY_RADIO_VERSION || why_radio_answer(&link, data, len)) return;
    if ((data[1] != FRAMES && data[1] != FRAMES2) || len < 5) return;
    size_t head = data[1] == FRAMES2 ? 11 : 10;
    lost += data[2] | data[3] << 8;
    const uint8_t* p   = data + 5;
    const uint8_t* end = data + len;
    for (int i = 0; i < data[4] && p + head <= end; i++) {
        why_sniffer_frame_t f = {
            .type    = p[0],
            .channel = p[1],
            .rssi    = (int8_t)p[2],
            .length  = p[3] | p[4] << 8,
            .caplen  = head == 11 ? (p[9] | p[10] << 8) : p[9],
            .data    = p + head,
        };
        memcpy(&f.timestamp, p + 5, 4);
        if (p + head + f.caplen > end) break;
        if (frame_cb) frame_cb(&f, cb_arg);
        p += head + f.caplen;
    }
}

esp_err_t why_sniffer_start(uint32_t filter, uint16_t snaplen, uint8_t channel, why_sniffer_cb_t cb, void* arg) {
    frame_cb = cb, cb_arg = arg;
    if (filter == WHY_SNIFFER_FILTER_ALL) filter = 0;
    const uint8_t m2[] = {WHY_RADIO_VERSION, START2, filter & 0xFF, (filter >> 8) & 0xFF, (filter >> 16) & 0xFF,
                          (filter >> 24) & 0xFF, snaplen & 0xFF, snaplen >> 8, channel};
    esp_err_t res = why_radio_request(&link, m2, sizeof(m2));
    if (res != ESP_ERR_NOT_SUPPORTED) return res;
    // older C6 firmware: START, at most 128 bytes per frame
    const uint8_t m[] = {WHY_RADIO_VERSION, START, filter & 0xFF, (filter >> 8) & 0xFF, (filter >> 16) & 0xFF,
                         (filter >> 24) & 0xFF, snaplen > 128 ? 128 : snaplen, channel};
    return why_radio_request(&link, m, sizeof(m));
}

esp_err_t why_sniffer_stop(void) {
    const uint8_t m[] = {WHY_RADIO_VERSION, STOP};
    return why_radio_request(&link, m, sizeof(m));
}

esp_err_t why_sniffer_set_channel(uint8_t channel) {
    const uint8_t m[] = {WHY_RADIO_VERSION, SET_CHANNEL, channel};
    return why_radio_request(&link, m, sizeof(m));
}

uint32_t why_sniffer_lost(void) {
    uint32_t l = lost;
    lost       = 0;
    return l;
}
