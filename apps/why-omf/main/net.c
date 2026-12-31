// Network play: OpenOMF's ENet needs lwIP with a network. The WiFi (the ESP32-C6, the networks saved in the launcher)
// is started the first time the game makes an ENet host, so it costs nothing until then: enet_host_create is wrapped
// (-Wl,--wrap in CMakeLists.txt).
#include <stdbool.h>
#include "bsp/power.h"
#include "enet/enet.h"
#include "esp_log.h"
#include "wifi_connection.h"
#include "wifi_remote.h"

static const char* TAG = "net";

static bool net_up(void) {
    static bool stack_ok, radio_failed;
    if (radio_failed) return false;
    if (!stack_ok) {
        ESP_LOGI(TAG, "starting WiFi for network play");
        bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_APPLICATION);
        if (wifi_remote_initialize() != ESP_OK || wifi_connection_init_stack() != ESP_OK) {
            ESP_LOGE(TAG, "radio not responding");
            radio_failed = true;
            return false;
        }
        stack_ok = true;
    }
    if (wifi_connection_is_connected()) return true;
    if (wifi_connect_try_all() != ESP_OK) {
        ESP_LOGW(TAG, "no WiFi network (set one up in the launcher)");
        return false;
    }
    ESP_LOGI(TAG, "WiFi connected");
    return true;
}

ENetHost* __real_enet_host_create(const ENetAddress*, size_t, size_t, enet_uint32, enet_uint32);

ENetHost* __wrap_enet_host_create(const ENetAddress* address, size_t peers, size_t channels, enet_uint32 in,
                                  enet_uint32 out) {
    if (!net_up()) return NULL;  // the game then says it could not connect
    return __real_enet_host_create(address, peers, channels, in, out);
}

