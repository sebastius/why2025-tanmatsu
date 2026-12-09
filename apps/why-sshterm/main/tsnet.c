// Tailscale for the SSH terminal, on top of MicroLink (components/microlink).
// The node keys live in NVS (namespaces "microlink", "ml_peers", "ml_config");
// the launcher's own NVS data is never touched.
#include "tsnet.h"
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "microlink.h"
#include "net.h"
#include "store.h"

static const char*       TAG = "tsnet";
static microlink_t*      ml;
static SemaphoreHandle_t lock;
static volatile bool     task_running, stop_requested;
static volatile int      ml_state = -1;  // last microlink_state_t, -1 = not started
static char              text[48]  = "Tailscale: off";

static void on_state(microlink_t* m, microlink_state_t state, void* user) {
    ml_state = state;
    ESP_LOGI(TAG, "state %d", state);
}

static void ensure_lock(void) {
    if (!lock) lock = xSemaphoreCreateMutex();
}

static void ts_task(void* arg) {
    while (!stop_requested && !net_is_connected()) vTaskDelay(pdMS_TO_TICKS(500));
    if (!stop_requested) {
        microlink_config_t cfg = {
            .auth_key     = NULL,  // interactive login (QR code), keys are kept in NVS afterwards
            .device_name  = settings.ts_name[0] ? settings.ts_name : "why2025-badge",
            .enable_derp  = true,
            .enable_stun  = true,
            .enable_disco = true,
            .max_peers    = CONFIG_ML_MAX_PEERS,
        };
        xSemaphoreTake(lock, portMAX_DELAY);
        ml = microlink_init(&cfg);
        if (ml) {
            microlink_set_state_callback(ml, on_state, NULL);
            if (microlink_start(ml) != ESP_OK) {
                ESP_LOGE(TAG, "microlink_start failed");
                microlink_destroy(ml);
                ml       = NULL;
                ml_state = ML_STATE_ERROR;
            } else {
                ml_state = microlink_get_state(ml);
            }
        } else {
            ESP_LOGE(TAG, "microlink_init failed");
            ml_state = ML_STATE_ERROR;
        }
        xSemaphoreGive(lock);
    }
    task_running = false;
    vTaskDelete(NULL);
}

void tsnet_start(void) {
    ensure_lock();
    if (!settings.tailscale || ml || task_running) return;
    stop_requested = false;
    task_running   = true;
    ml_state       = -1;
    xTaskCreatePinnedToCore(ts_task, "tsnet", 8192, NULL, 5, NULL, 1);
}

void tsnet_stop(void) {
    ensure_lock();
    stop_requested = true;
    while (task_running) vTaskDelay(pdMS_TO_TICKS(50));
    xSemaphoreTake(lock, portMAX_DELAY);
    if (ml) {
        microlink_stop(ml);
        microlink_destroy(ml);
        ml = NULL;
    }
    ml_state = -1;
    xSemaphoreGive(lock);
}

void tsnet_logout(void) {
    tsnet_stop();
    microlink_factory_reset();
}

ts_state_t tsnet_state(void) {
    if (!settings.tailscale) return TS_OFF;
    switch (ml_state) {
        case -1:
        case ML_STATE_IDLE:
        case ML_STATE_WIFI_WAIT: return net_is_connected() && ml ? TS_STARTING : TS_WAITING;
        case ML_STATE_CONNECTING:
        case ML_STATE_REGISTERING:
        case ML_STATE_RECONNECTING: return TS_STARTING;
        case ML_STATE_CONNECTED: return TS_CONNECTED;
        case ML_STATE_NEEDS_LOGIN: return TS_NEEDS_LOGIN;
        default: return TS_ERROR;
    }
}

const char* tsnet_state_text(void) {
    switch (tsnet_state()) {
        case TS_OFF: return "off";
        case TS_WAITING: return "waiting for WiFi";
        case TS_STARTING: return "connecting";
        case TS_NEEDS_LOGIN: return "login needed";
        case TS_CONNECTED: {
            char ip[16];
            tsnet_ip_str(tsnet_my_ip(), ip);
            snprintf(text, sizeof(text), "connected, %s", ip);
            return text;
        }
        default: return ml_state == ML_STATE_AUTH_FAILED ? "login rejected or expired" : "error";
    }
}

bool tsnet_login_url(char* buf, size_t len) {
    ensure_lock();
    xSemaphoreTake(lock, portMAX_DELAY);
    bool ok = ml && microlink_get_auth_url(ml, buf, len) == ESP_OK;
    xSemaphoreGive(lock);
    return ok;
}

uint32_t tsnet_my_ip(void) { return ml ? microlink_get_vpn_ip(ml) : 0; }

void tsnet_ip_str(uint32_t ip, char* buf) { microlink_ip_to_str(ip, buf); }

uint32_t tsnet_lookup(const char* host) {
    if (!settings.tailscale || !host || !host[0]) return 0;
    struct in_addr a;
    if (inet_aton(host, &a)) {
        uint32_t ip = ntohl(a.s_addr);
        return (ip & 0xFFC00000u) == 0x64400000u ? ip : 0;  // 100.64.0.0/10
    }
    if (!ml) return 0;
    uint32_t ip = microlink_resolve(ml, host);
    if (!ip) {  // "name.tailnet.ts.net." with a trailing dot
        char tmp[80];
        strlcpy(tmp, host, sizeof(tmp));
        size_t n = strlen(tmp);
        if (n && tmp[n - 1] == '.') {
            tmp[n - 1] = 0;
            ip         = microlink_resolve(ml, tmp);
        }
    }
    return ip;
}

int tsnet_connect(uint32_t ip, int port, int timeout_ms, char* err, size_t err_len) {
    if (!ml || ml_state != ML_STATE_CONNECTED) {
        snprintf(err, err_len, "Tailscale is not connected (%s).", tsnet_state_text());
        return -1;
    }
    microlink_tcp_socket_t* s = microlink_tcp_connect(ml, ip, (uint16_t)port, timeout_ms);
    if (!s) {
        char a[16];
        tsnet_ip_str(ip, a);
        snprintf(err, err_len, "No TCP connection to %s:%d over the tailnet.", a, port);
        return -1;
    }
    int fd = microlink_tcp_detach_fd(s);
    // libssh does its own polling; drop the receive timeout MicroLink set.
    struct timeval tv = {0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

int tsnet_peer_count(void) { return ml ? microlink_get_peer_count(ml) : 0; }

bool tsnet_peer(int index, char* name, size_t name_len, uint32_t* ip, bool* online, bool* direct) {
    microlink_peer_info_t p;
    if (!ml || microlink_get_peer_info(ml, index, &p) != ESP_OK) return false;
    strlcpy(name, p.hostname, name_len);
    *ip     = p.vpn_ip;
    *online = p.online;
    *direct = p.direct_path;
    return true;
}
