// WHY2025 badge: ESP-NOW for the P4. ESP-Hosted does not forward ESP-NOW, so the C6 runs Espressif's own esp_now_*
// here and passes it on over ESP-Hosted's custom messages. Everything of ours for it is in this file; ESP-Hosted
// itself only gets the call in app_main() and the line in CMakeLists.txt.
//
// The P4 side is components/why-radio (why_espnow.h). Messages, all starting with VERSION:
//   P4 -> C6  {1, START}                                    esp_now_init(), adds the broadcast peer
//             {1, STOP}                                     esp_now_deinit()
//             {1, ADD_PEER, mac[6], channel, ifidx, encrypt, lmk[16]}   lmk only when encrypt
//             {1, DEL_PEER, mac[6]}
//             {1, SEND, mac[6], data...}                    up to ESP_NOW_MAX_DATA_LEN_V2 bytes
//             {1, SET_PMK, pmk[16]}
//             {1, SET_CHANNEL, channel}                     esp_wifi_set_channel(); only when not connected to an AP
//   C6 -> P4  {1, RESULT, command, esp_err_t (4 bytes, little-endian)}    the answer to every command
//             {1, RECEIVED, src[6], dst[6], rssi, channel, data...}
//             {1, SENT, mac[6], status}                     status 0 = delivered (unicast: acknowledged)
// ESP-NOW needs Wi-Fi started (the app's esp_wifi_start() over ESP-Hosted); START fails before that.
#include "why2025_espnow.h"
#include <string.h>
#include "esp_hosted_peer_data.h"
#include "esp_log.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#define MSG_ID  0x5748594E  // "WHYN"
#define VERSION 1

enum { START = 1, STOP, ADD_PEER, DEL_PEER, SEND, SET_PMK, SET_CHANNEL };
enum { RESULT = 0x81, RECEIVED, SENT };

static const char* const TAG = "why_espnow";
static QueueHandle_t     events;  // of malloc'ed messages: ESP-NOW's callbacks run in the Wi-Fi task and must not wait

typedef struct {
    size_t  len;
    uint8_t data[];
} event_t;

static void queue_event(const uint8_t* head, size_t head_len, const uint8_t* data, size_t data_len) {
    event_t* e = malloc(sizeof(event_t) + head_len + data_len);
    if (!e) return;
    e->len = head_len + data_len;
    memcpy(e->data, head, head_len);
    if (data_len) memcpy(e->data + head_len, data, data_len);
    if (xQueueSend(events, &e, 0) != pdTRUE) free(e);  // the P4 is not keeping up: drop it
}

static void on_receive(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    uint8_t head[2 + 6 + 6 + 2] = {VERSION, RECEIVED};
    memcpy(head + 2, info->src_addr, 6);
    memcpy(head + 8, info->des_addr, 6);
    head[14] = (uint8_t)info->rx_ctrl->rssi;
    head[15] = info->rx_ctrl->channel;
    queue_event(head, sizeof(head), data, len > 0 ? len : 0);
}

static void on_sent(const esp_now_send_info_t* info, esp_now_send_status_t status) {
    uint8_t head[2 + 6 + 1] = {VERSION, SENT};
    if (info && info->des_addr) memcpy(head + 2, info->des_addr, 6);
    head[8] = status == ESP_NOW_SEND_SUCCESS ? 0 : 1;
    queue_event(head, sizeof(head), NULL, 0);
}

static void sender(void* arg) {
    event_t* e;
    for (;;) {
        if (xQueueReceive(events, &e, portMAX_DELAY) == pdTRUE) {
            esp_hosted_send_custom_data(MSG_ID, e->data, e->len);
            free(e);
        }
    }
}

static esp_err_t start(void) {
    esp_err_t res = esp_now_init();
    if (res != ESP_OK) return res;
    esp_now_register_recv_cb(on_receive);
    esp_now_register_send_cb(on_sent);
    esp_now_peer_info_t peer = {.channel = 0, .ifidx = WIFI_IF_STA, .encrypt = false};
    memset(peer.peer_addr, 0xFF, 6);
    res = esp_now_add_peer(&peer);
    return res == ESP_ERR_ESPNOW_EXIST ? ESP_OK : res;
}

static esp_err_t command(const uint8_t* m, size_t len) {
    switch (m[1]) {
        case START:
            return start();
        case STOP:
            return esp_now_deinit();
        case ADD_PEER: {
            if (len < 2 + 6 + 3) return ESP_ERR_INVALID_SIZE;
            esp_now_peer_info_t peer = {.channel = m[8], .ifidx = m[9] ? WIFI_IF_AP : WIFI_IF_STA, .encrypt = m[10]};
            memcpy(peer.peer_addr, m + 2, 6);
            if (peer.encrypt) {
                if (len < 2 + 6 + 3 + 16) return ESP_ERR_INVALID_SIZE;
                memcpy(peer.lmk, m + 11, 16);
            }
            esp_err_t res = esp_now_add_peer(&peer);
            return res == ESP_ERR_ESPNOW_EXIST ? esp_now_mod_peer(&peer) : res;
        }
        case DEL_PEER:
            return len < 2 + 6 ? ESP_ERR_INVALID_SIZE : esp_now_del_peer(m + 2);
        case SEND:
            return len < 2 + 6 ? ESP_ERR_INVALID_SIZE : esp_now_send(m + 2, m + 8, len - 8);
        case SET_PMK:
            return len < 2 + 16 ? ESP_ERR_INVALID_SIZE : esp_now_set_pmk(m + 2);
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

void why2025_espnow_start(void) {
    events = xQueueCreate(16, sizeof(event_t*));
    if (!events || xTaskCreate(sender, "why_espnow", 3072, NULL, 5, NULL) != pdPASS ||
        esp_hosted_register_custom_callback(MSG_ID, on_message) != ESP_OK) {
        ESP_LOGE(TAG, "no ESP-NOW for the P4");
    }
}
