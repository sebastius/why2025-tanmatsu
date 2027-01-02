#include "why_espnow.h"
#include <stdlib.h>
#include <string.h>
#include "why_radio.h"

#define MSG_ID 0x5748594E  // "WHYN", see c6-hosted/fork/slave/main/why2025_espnow.c
enum { START = 1, STOP, ADD_PEER, DEL_PEER, SEND, SET_PMK, SET_CHANNEL };
enum { RECEIVED = 0x82, SENT };

static void                 on_message(uint32_t msg_id, const uint8_t* data, size_t len);
static why_radio_link_t     link = {.msg_id = MSG_ID, .on_message = on_message};
static why_espnow_recv_cb_t recv_cb;
static why_espnow_sent_cb_t sent_cb;
static void*                cb_arg;

static void on_message(uint32_t msg_id, const uint8_t* data, size_t len) {
    if (len < 2 || data[0] != WHY_RADIO_VERSION || why_radio_answer(&link, data, len)) return;
    if (data[1] == RECEIVED && len >= 16 && recv_cb) {
        why_espnow_packet_t p = {.rssi = (int8_t)data[14], .channel = data[15], .data = data + 16, .len = len - 16};
        memcpy(p.src, data + 2, 6);
        memcpy(p.dst, data + 8, 6);
        recv_cb(&p, cb_arg);
    } else if (data[1] == SENT && len >= 9 && sent_cb) {
        sent_cb(data + 2, data[8] == 0, cb_arg);
    }
}

static esp_err_t simple(uint8_t command) {
    const uint8_t m[] = {WHY_RADIO_VERSION, command};
    return why_radio_request(&link, m, sizeof(m));
}

esp_err_t why_espnow_init(why_espnow_recv_cb_t recv, why_espnow_sent_cb_t sent, void* arg) {
    recv_cb = recv, sent_cb = sent, cb_arg = arg;
    return simple(START);
}

esp_err_t why_espnow_deinit(void) { return simple(STOP); }

esp_err_t why_espnow_add_peer(const uint8_t mac[6], uint8_t channel, const uint8_t lmk[16]) {
    uint8_t m[2 + 6 + 3 + 16] = {WHY_RADIO_VERSION, ADD_PEER};
    memcpy(m + 2, mac, 6);
    m[8] = channel, m[9] = 0, m[10] = lmk != NULL;
    if (lmk) memcpy(m + 11, lmk, 16);
    return why_radio_request(&link, m, lmk ? sizeof(m) : 11);
}

esp_err_t why_espnow_del_peer(const uint8_t mac[6]) {
    uint8_t m[8] = {WHY_RADIO_VERSION, DEL_PEER};
    memcpy(m + 2, mac, 6);
    return why_radio_request(&link, m, sizeof(m));
}

esp_err_t why_espnow_send(const uint8_t mac[6], const void* data, size_t len) {
    if (!data || !len || len > 1470) return ESP_ERR_INVALID_ARG;
    uint8_t* m = malloc(8 + len);
    if (!m) return ESP_ERR_NO_MEM;
    m[0] = WHY_RADIO_VERSION, m[1] = SEND;
    if (mac) memcpy(m + 2, mac, 6);
    else memset(m + 2, 0xFF, 6);
    memcpy(m + 8, data, len);
    esp_err_t res = why_radio_request(&link, m, 8 + len);
    free(m);
    return res;
}

esp_err_t why_espnow_set_pmk(const uint8_t pmk[16]) {
    uint8_t m[18] = {WHY_RADIO_VERSION, SET_PMK};
    memcpy(m + 2, pmk, 16);
    return why_radio_request(&link, m, sizeof(m));
}

esp_err_t why_espnow_set_channel(uint8_t channel) {
    const uint8_t m[] = {WHY_RADIO_VERSION, SET_CHANNEL, channel};
    return why_radio_request(&link, m, sizeof(m));
}
