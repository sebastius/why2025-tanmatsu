// WiFi through the ESP32-C6: the networks saved in the launcher, or a network of the badge itself. And HTTP.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/power.h"
#include "bsp/rtc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "plat.h"
#include "wifi_connection.h"
#include "wifi_remote.h"
#include "wifi_settings.h"

static const char*           TAG = "net";
static volatile net_state_t  state;
static volatile bool         want_own, lost, running;
static esp_netif_t*          own_netif;
static char                  ssid[24], password[12], address[20];
static SemaphoreHandle_t     radio_lock;

net_state_t net_state(void) { return state; }
const char* net_own_ssid(void) { return ssid; }
const char* net_own_password(void) { return password; }

const char* net_address(void) {
    esp_netif_ip_info_t ip = {0};
    esp_netif_t*        n  = state == NET_OWN ? own_netif : wifi_get_netif();
    if (n) esp_netif_get_ip_info(n, &ip);
    snprintf(address, sizeof(address), IPSTR, IP2STR(&ip.ip));
    return address;
}

static void on_wifi(void* arg, esp_event_base_t base, int32_t id, void* data) {
    if (id == WIFI_EVENT_STA_DISCONNECTED && state == NET_CONNECTED) lost = true;
}

static bool radio(void) {  // once; also for the brightness
    static int ready;      // 1 = yes, -1 = no
    xSemaphoreTake(radio_lock, portMAX_DELAY);
    if (!ready) {
        bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_APPLICATION);
        ready = wifi_remote_initialize() == ESP_OK && wifi_connection_init_stack() == ESP_OK ? 1 : -1;
        if (ready > 0) esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_wifi, NULL);
        else ESP_LOGE(TAG, "the radio does not answer");
    }
    xSemaphoreGive(radio_lock);
    return ready > 0;
}

static void lock_init(void) {
    if (!radio_lock) radio_lock = xSemaphoreCreateMutex();
}

void plat_brightness_prepare(void) {
    lock_init();
    radio();
}

static void clock_synced(struct timeval* tv) { bsp_rtc_set_time(tv->tv_sec); }

static bool join(void) {
    if (lost) {  // wifi_connect_try_all() would think it still is connected
        lost = false;
        for (int i = 0; i < WIFI_SETTINGS_MAX && !want_own; i++)
            if (wifi_connection_connect(i, 1) == ESP_OK && wifi_connection_await(5000)) return true;
        return false;
    }
    return wifi_connect_try_all() == ESP_OK;
}

static bool own_up(void) {
    wifi_connection_disconnect();
    if (!own_netif) own_netif = esp_netif_create_default_wifi_ap();
    wifi_config_t c = {.ap = {.max_connection = 4, .authmode = WIFI_AUTH_WPA2_PSK, .channel = 6}};
    c.ap.ssid_len   = strlen(ssid);
    memcpy(c.ap.ssid, ssid, strlen(ssid));
    memcpy(c.ap.password, password, strlen(password));
    return own_netif && esp_wifi_set_mode(WIFI_MODE_AP) == ESP_OK && esp_wifi_set_config(WIFI_IF_AP, &c) == ESP_OK &&
           esp_wifi_start() == ESP_OK;
}

static void task(void* arg) {
    if (!radio()) {
        state   = NET_NO_RADIO;
        running = false;
        vTaskDelete(NULL);
        return;
    }
    int64_t retry = 0;
    for (;; vTaskDelay(pdMS_TO_TICKS(200))) {
        if (want_own) {
            if (state == NET_OWN) continue;
            state = NET_STARTING;
            if (own_up()) state = NET_OWN;
            else {
                ESP_LOGE(TAG, "no network of our own");
                state    = NET_FAILED;
                want_own = false;
            }
            continue;
        }
        if (state == NET_OWN) {
            esp_wifi_stop();
            state = NET_CONNECTING;
            retry = 0;
            lost  = true;
        }
        if (state == NET_CONNECTED && !lost) continue;
        if (plat_ms() < retry) continue;
        state = NET_CONNECTING;
        if (join()) {
            static bool sntp;
            state = NET_CONNECTED;
            if (!sntp) {
                esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
                cfg.sync_cb           = clock_synced;
                sntp                  = esp_netif_sntp_init(&cfg) == ESP_OK;
            }
        } else if (!want_own) {
            state = NET_FAILED;
            retry = plat_ms() + 15000;
        }
    }
}

void net_start(void) {
    lock_init();
    if (running || state == NET_NO_RADIO) return;
    esp_netif_init();  // here, not in the task: the web page opens its socket right after this
    running = true;
    state   = NET_STARTING;
    if (xTaskCreatePinnedToCore(task, "net", 6144, NULL, 5, NULL, 1) != pdPASS) running = false, state = NET_NO_RADIO;
}

bool net_wait(int timeout_ms) {
    for (int64_t end = plat_ms() + timeout_ms; plat_ms() < end && state != NET_CONNECTED; plat_sleep(100))
        if (state == NET_NO_RADIO || state == NET_OWN) return false;
    return state == NET_CONNECTED;
}

bool net_own_start(void) {  // comes up in the background: see net_state()
    if (state == NET_NO_RADIO) return false;
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_BASE);
    snprintf(ssid, sizeof(ssid), "logbook-%02x%02x", mac[4], mac[5]);
    static const char letters[] = "abcdefghjkmnpqrstuvwxyz23456789";  // none that look alike
    for (int i = 0; i < 10; i++) password[i] = letters[esp_random() % (sizeof(letters) - 1)];
    password[10] = 0;
    want_own     = true;
    net_start();
    return true;
}

void net_own_stop(void) { want_own = false; }

// ---- HTTP ----

static esp_err_t on_http(esp_http_client_event_t* e) {
    http_req_t* r = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(e->header_key, "ETag")) snprintf(r->etag, sizeof(r->etag), "%s", e->header_value);
    return ESP_OK;
}

int http_request(http_req_t* r) {
    static const struct {
        const char*              name;
        esp_http_client_method_t m;
    } methods[] = {{"GET", HTTP_METHOD_GET}, {"PUT", HTTP_METHOD_PUT}, {"DELETE", HTTP_METHOD_DELETE},
                   {"PROPFIND", HTTP_METHOD_PROPFIND}, {"MKCOL", HTTP_METHOD_MKCOL}};
    r->reply     = NULL;
    r->reply_len = 0;
    r->etag[0]   = 0;
    esp_http_client_config_t cfg = {.url = r->url, .timeout_ms = 15000, .crt_bundle_attach = esp_crt_bundle_attach,
                                    .event_handler = on_http, .user_data = r, .buffer_size = 4096, .buffer_size_tx = 2048,
                                    .disable_auto_redirect = true, .user_agent = "Logbook"};
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    for (int i = 0; i < 5; i++)
        if (!strcmp(methods[i].name, r->method)) esp_http_client_set_method(c, methods[i].m);
    for (int i = 0; i < 6 && r->headers[i]; i += 2) esp_http_client_set_header(c, r->headers[i], r->headers[i + 1]);
    int  status = -1;
    bool ok     = esp_http_client_open(c, r->body_len) == ESP_OK;
    for (size_t at = 0; ok && at < r->body_len;) {
        int k = esp_http_client_write(c, r->body + at, r->body_len - at > 4096 ? 4096 : r->body_len - at);
        ok    = k > 0;
        at += ok ? k : 0;
    }
    if (ok && esp_http_client_fetch_headers(c) >= 0) {
        status     = esp_http_client_get_status_code(c);
        size_t cap = 0;
        for (;;) {
            if (r->reply_len + 4097 > cap) {
                cap = cap ? cap * 2 : 16384;
                char* p = cap > 2 * r->max_reply + 32768 ? NULL : plat_realloc(r->reply, cap);
                if (!p) {
                    status = -2;
                    break;
                }
                r->reply = p;
            }
            int k = esp_http_client_read(c, r->reply + r->reply_len, 4096);
            if (k < 0) status = -1;  // half an answer is none
            if (k <= 0) break;
            r->reply_len += k;
        }
        if (status > 0 && !esp_http_client_is_complete_data_received(c)) status = -1;
        if (r->reply) r->reply[r->reply_len] = 0;
    }
    esp_http_client_cleanup(c);
    if (status < 0) free(r->reply), r->reply = NULL, r->reply_len = 0;
    return status;
}
