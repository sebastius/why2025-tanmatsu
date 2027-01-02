// Radio bring-up: the ESP32-C6 runs ESP-Hosted with its BLE controller shared over SDIO
// (c6-hosted/fork/slave/sdkconfig: CONFIG_ESP_HOSTED_CP_BT=y, CONFIG_BT_CONTROLLER_ONLY=y). On the P4 the
// NimBLE host talks to it through ESP-Hosted's VHCI transport, as in ESP-Hosted's
// examples/host_nimble_bleprph_host_only_vhci. Nothing on the C6 is changed or flashed.
//
// 0.1.1: the sequence (btstate.c) runs in its own task, never in the UI task, so the screen always shows which
// step is running and for how long; a hanging step can no longer freeze the screen. Bluetooth can be switched
// off and on: off stops the NimBLE host and disables/deinitialises the C6's BLE controller (its RPCs), and
// leaves the ESP-Hosted link itself (also used for WiFi) alone. Each step's result decides what is shown.
#include <string.h>
#include "bsp/power.h"
#include "esp_hosted.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "wifi_remote.h"

#include "app.h"
#include "ble.h"
#include "btstate.h"
#include "store.h"

static const char* TAG = "cpc-ble";
static uint8_t     own_addr_type;
static ble_role_t  role;
static volatile bool synced;
static SemaphoreHandle_t host_exited;
static QueueHandle_t     requests;

uint8_t ble_own_addr_type(void) { return own_addr_type; }

bool ble_ready(void) {
    app_lock();
    bool r = app.bt.power == BT_ON && app.bt.synced && synced;
    app_unlock();
    return r;
}

bool ble_host_synced(void) { return synced; }

static void on_sync(void) {
    int rc = ble_hs_util_ensure_addr(0);
    if (rc == 0) rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "no BLE address (%d)", rc);
        app_message("BLE: no address (%d)", rc);
    } else {
        uint8_t addr[6] = {0};
        ble_hs_id_copy_addr(own_addr_type, addr, NULL);
        ESP_LOGI(TAG, "BLE ready, address %02x:%02x:%02x:%02x:%02x:%02x", addr[5], addr[4], addr[3], addr[2],
                 addr[1], addr[0]);
        app_lock();
        memcpy(app.bt.addr, addr, 6);
        app.bt.have_addr = true;
        app_unlock();
    }
    synced = true;
    app_lock();
    void (*cb)(void) = role.on_sync;  // NULL until a role is chosen: Bluetooth on, idle
    app_unlock();
    if (cb) cb();  // e.g. the beacon starts advertising at once (ble_host_synced is true)
}

static void on_reset(int reason) {
    ESP_LOGW(TAG, "NimBLE host reset, reason %d", reason);
    synced = false;
    app_lock();
    app.bt.synced = false;
    app_unlock();
}

static void host_task(void* arg) {
    nimble_port_run();  // returns only after nimble_port_stop()
    xSemaphoreGive(host_exited);
    nimble_port_freertos_deinit();  // deletes this task
}

// ---------------------------------------------------------------- platform calls for btstate.c
// WHY2025: the BSP has no radio power switch (weak stub returns ESP_ERR_NOT_SUPPORTED); the C6 is always
// powered and ESP-Hosted resets it via GPIO12. Same as why-fetch, which ignores this result.
static int p_radio_on(void) {
    esp_err_t e = bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_APPLICATION);
    return e == ESP_ERR_NOT_SUPPORTED ? ESP_OK : e;
}
static int p_hosted_init(void) { return wifi_remote_initialize(); }
static int p_hosted_link(void) { return esp_hosted_connect_to_slave(); }  // waits (bounded) for the C6
static int p_ctrl_init(void) { return esp_hosted_bt_controller_init(); }  // fails until the link is reported up
static int p_ctrl_enable(void) { return esp_hosted_bt_controller_enable(); }
static int p_ctrl_disable(void) { return esp_hosted_bt_controller_disable(); }
static int p_ctrl_deinit(void) { return esp_hosted_bt_controller_deinit(false); }

static int p_host_init(void) {
    esp_err_t e = nimble_port_init();
    if (e != ESP_OK) return e;
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb  = on_sync;
    // No pairing/bonding: CPC authenticates in its own protocol, so the OS never shows pairing prompts and
    // nothing is written to the launcher's NVS by the BLE stack.
    ble_hs_cfg.sm_bonding = 0;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    return 0;
}

// The beacon's GATT service, whatever the role (0.2.1): NimBLE only accepts services before the host starts, and
// Bluetooth may be switched on before the role is chosen. A painter never advertises, so nobody can reach it there.
static int p_services(void) { return beacon_register_services(); }

static int p_host_start(void) {
    synced = false;
    xSemaphoreTake(host_exited, 0);
    nimble_port_freertos_init(host_task);
    return 0;
}

static int p_host_stop(void) {
    app_lock();
    void (*stop_cb)(void) = role.on_stop;
    app_unlock();
    if (stop_cb) stop_cb();  // the role forgets its links before the host ends them
    synced = false;
    int rc = nimble_port_stop();
    if (rc != 0) return rc;
    if (xSemaphoreTake(host_exited, pdMS_TO_TICKS(3000)) != pdTRUE) return -2;  // host task did not end
    vTaskDelay(pdMS_TO_TICKS(50));  // let it delete itself
    return 0;
}

static int p_host_deinit(void) { return nimble_port_deinit(); }

static void p_fw(char* out, int len) {
    esp_hosted_coprocessor_fwver_t fw;
    if (esp_hosted_get_coprocessor_fwversion(&fw) == ESP_OK)
        snprintf(out, len, "%lu.%lu.%lu", (unsigned long)fw.major1, (unsigned long)fw.minor1, (unsigned long)fw.patch1);
}

static bool     p_synced(void) { return synced; }
static uint32_t p_now(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static void     p_sleep(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }
static void     p_trace(const char* line) {
    ESP_LOGI(TAG, "bt: %s", line);
    store_bt_trace(line);
}

static const bt_ops_t ops = {
    .radio_on = p_radio_on, .hosted_init = p_hosted_init, .hosted_link = p_hosted_link, .ctrl_init = p_ctrl_init,
    .ctrl_enable = p_ctrl_enable, .host_init = p_host_init, .services = p_services, .host_start = p_host_start,
    .host_stop = p_host_stop, .host_deinit = p_host_deinit, .ctrl_disable = p_ctrl_disable,
    .ctrl_deinit = p_ctrl_deinit, .fw_version = p_fw, .synced = p_synced, .now_ms = p_now, .sleep_ms = p_sleep,
    .lock = app_lock, .unlock = app_unlock, .trace = p_trace,
};

// ---------------------------------------------------------------- worker: one request at a time
// Requests are serialised here; the UI only sends one while app.bt.pending is false (bt_switch_action), so a
// start and a stop can never overlap, and a second press while busy is answered with "please wait".
static void bt_task(void* arg) {
    for (;;) {
        bool on;
        if (xQueueReceive(requests, &on, portMAX_DELAY) != pdTRUE) continue;
        app_lock();
        bt_power_t p = app.bt.power;
        app_unlock();
        if (on && p != BT_ON) {
            if (!bt_bringup(&app.bt, &ops)) {
                app_lock();
                ESP_LOGE(TAG, "%s", app.bt.error);
                app_unlock();
                app_message("Bluetooth: %s failed (B: try again)", bt_step_name(app.bt.step));
            } else {
                app_message("Bluetooth is on");
            }
        } else if (!on && p != BT_OFF) {
            if (bt_teardown(&app.bt, &ops)) app_message("Bluetooth is off");
            else app_message("Bluetooth could not be switched off cleanly (B: try again)");
        }
        app_lock();
        app.bt.pending = uxQueueMessagesWaiting(requests) > 0;
        app_unlock();
    }
}

void ble_init(void) {
    if (requests) return;  // once
    host_exited = xSemaphoreCreateBinary();
    requests    = xQueueCreate(4, sizeof(bool));
    if (!host_exited || !requests || xTaskCreatePinnedToCore(bt_task, "cpc-bt", 6144, NULL, 4, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "BLE task could not be created");
        app_lock();
        app.bt.power = BT_FAILED;
        snprintf(app.bt.error, sizeof(app.bt.error), "out of memory: BLE task not created");
        app_unlock();
    }
}

void ble_set_role(const ble_role_t* r) {
    app_lock();
    role        = *r;
    bool in_sync = synced;
    app_unlock();
    // Bluetooth was switched on before the role was chosen: the host is already in sync, so the sync callback
    // will not come again. Start the role now (painter: may scan; beacon: advertise). Both are idempotent.
    if (in_sync && r->on_sync) r->on_sync();
}

void ble_request(bool on) {
    if (!requests) return;
    app_lock();
    app.bt.pending = true;
    app_unlock();
    if (xQueueSend(requests, &on, 0) != pdTRUE) {
        app_lock();
        app.bt.pending = false;
        app_unlock();
        app_message("Bluetooth is busy, try again");
    }
}
