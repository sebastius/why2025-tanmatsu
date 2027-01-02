// Zigbee test for the WHY2025 badge: a Zigbee coordinator on the P4, with the C6 as 802.15.4 radio
// (Espressif's OpenThread RCP, see c6-hosted/fork/slave/main/why2025_thread.c) on P4 GPIO15/16.
// Based on esp-zigbee-sdk examples/zigbee_gateway, without the light, Wi-Fi/Ethernet and RCP update parts.
// Coordinator (default build): forms a network, keeps it open for joining, logs only counts and short
// addresses of the devices that join (no names or long addresses of other people's devices), and toggles
// every joined device's on/off endpoint 10 every 3 s.
// Lamp (build with WHY_ZB_ROUTER): a router with a ZHA on/off light on endpoint 10 that joins an open
// network; the screen is yellow when the light is on and dark when it is off.
#include <stdio.h>
#include <string.h>
#include "bsp/device.h"
#include "bsp/display.h"
#include "esp_heap_caps.h"
#include "bsp/power.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_zigbee.h"
#include "ezbee/zha.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "nvs_flash.h"

static const char* TAG = "zigbeetest";

#define GATEWAY_EP   10
#ifdef WHY_ZB_ROUTER
#define CHANNEL_MASK 0x07FFF800U  // the lamp joins on any channel (11-26)
#else
#define CHANNEL_MASK (1U << 15)  // the coordinator forms on channel 15; all channels as secondary
#endif
#define OPEN_SECONDS 180

// Build with -DWHY_ZB_ROUTER (see build.sh) for a router that joins an open network instead of forming one
#ifdef WHY_ZB_ROUTER
#define ROLE_NAME "router"
#else
#define ROLE_NAME "coordinator"
#endif

static int joined = 0;

#ifdef WHY_ZB_ROUTER
// The lamp: the whole screen in one colour
static uint8_t* fb = NULL;
static size_t   fb_w, fb_h, fb_bpp;

static void lamp_show(bool on) {
    if (!fb) return;
    uint8_t r = on ? 255 : 20, g = on ? 200 : 20, b = on ? 0 : 30;
    size_t  n = fb_w * fb_h;
    if (fb_bpp == 3) {
        for (size_t i = 0; i < n; i++) {
            fb[i * 3] = b;
            fb[i * 3 + 1] = g;
            fb[i * 3 + 2] = r;
        }
    } else {
        uint16_t c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
        for (size_t i = 0; i < n; i++) ((uint16_t*)fb)[i] = c;
    }
    bsp_display_blit(0, 0, fb_w, fb_h, fb);
}

static void scan_cb(ezb_nwk_active_scan_result_t* r, void* ctx) {
    if (!r) {
        ESP_LOGI(TAG, "scan done");
        return;
    }
    ESP_LOGI(TAG, "beacon: channel %d, PAN 0x%04hx, rssi %d, lqa %d, permit join %d, router room %d, profile %d",
             r->channel_number, r->panid, r->rssi, r->lqa, r->permit_join, r->router_capacity, r->stack_profile);
}

static void scan_now(void) {
    ezb_nwk_scan_req_t req = {
        .scan_type = EZB_NWK_SCAN_TYPE_ACTIVE, .scan_duration = 5, .scan_channels = 0x07FFF800U, .active_scan_cb = scan_cb};
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_err_t err = ezb_nwk_scan(&req);
    esp_zigbee_lock_release();
    ESP_LOGI(TAG, "scan started: %d", (int)err);
}

// "s" on the serial console: scan all channels for Zigbee networks and log what answers
// "r" on the serial console: forget the network and look for a new one (to pair with another hub)
static void console_task(void* arg) {
    for (;;) {
        int c = getchar();
        if (c == 'r') {
            ESP_LOGI(TAG, "factory reset: forgetting the network");
            esp_zigbee_factory_reset();
        } else if (c == 's') {
            scan_now();
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static void lamp_init(void) {
    bsp_display_color_format_t format;
    bsp_display_endianness_t   endian;
    if (bsp_display_get_parameters(&fb_w, &fb_h, &format, &endian) != ESP_OK) return;
    fb_bpp = format == BSP_DISPLAY_COLOR_FORMAT_24_888RGB ? 3 : 2;
    fb     = heap_caps_malloc(fb_w * fb_h * fb_bpp, MALLOC_CAP_SPIRAM);
    bsp_display_set_backlight_brightness(100);
    lamp_show(false);
}

static void zcl_action_handler(ezb_zcl_core_action_callback_id_t id, void* message) {
    if (id != EZB_ZCL_CORE_SET_ATTR_VALUE_CB_ID) return;
    ezb_zcl_set_attr_value_message_t* m = message;
    if (m->info.cluster_id == EZB_ZCL_CLUSTER_ID_ON_OFF) {
        bool on = *(uint8_t*)m->in.attribute.data.value;
        ESP_LOGI(TAG, "lamp %s", on ? "ON" : "off");
        lamp_show(on);
    }
}
#else
// The coordinator: toggle the lamps that joined
#define MAX_LAMPS 10
static uint16_t lamps[MAX_LAMPS];
static int      lamp_count = 0;

static void add_lamp(uint16_t short_addr) {
    for (int i = 0; i < lamp_count; i++)
        if (lamps[i] == short_addr) return;
    if (lamp_count < MAX_LAMPS) lamps[lamp_count++] = short_addr;
}

static void toggle_cb(TimerHandle_t t) {
    esp_zigbee_lock_acquire(portMAX_DELAY);
    for (int i = 0; i < lamp_count; i++) {
        ezb_zcl_on_off_cmd_t cmd = {
            .cmd_ctrl =
                {
                    .dst_addr = {.addr_mode = EZB_ADDR_MODE_SHORT, .u.short_addr = lamps[i]},
                    .dst_ep   = GATEWAY_EP,
                    .src_ep   = GATEWAY_EP,
                },
        };
        ezb_err_t err = ezb_zcl_on_off_toggle_cmd_req(&cmd);
        ESP_LOGI(TAG, "toggle -> 0x%04hx: %d", lamps[i], (int)err);
    }
    esp_zigbee_lock_release();
}
#endif

static void retry_cb(TimerHandle_t t) {
    uint8_t mode = (uint8_t)(uintptr_t)pvTimerGetTimerID(t);
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_bdb_start_top_level_commissioning(mode);
    esp_zigbee_lock_release();
    xTimerDelete(t, 0);
}

static void retry_later(uint8_t mode) {
    TimerHandle_t t = xTimerCreate("zb_retry", pdMS_TO_TICKS(1000), pdFALSE, (void*)(uintptr_t)mode, retry_cb);
    if (t) xTimerStart(t, 0);
}

static bool signal_handler(const ezb_app_signal_t* sig) {
    ezb_app_signal_type_t type = ezb_app_signal_get_type(sig);
    switch (type) {
        case EZB_ZDO_SIGNAL_SKIP_STARTUP:
            ESP_LOGI(TAG, "Zigbee stack up, the C6 answers as radio");
            ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_INITIALIZATION);
            break;
        case EZB_BDB_SIGNAL_DEVICE_FIRST_START:
        case EZB_BDB_SIGNAL_DEVICE_REBOOT: {
            ezb_bdb_comm_status_t status = *((ezb_bdb_comm_status_t*)ezb_app_signal_get_params(sig));
            if (status != EZB_BDB_STATUS_SUCCESS) {
                ESP_LOGW(TAG, "%s failed (0x%02x), retrying", ezb_app_signal_to_string(type), status);
                retry_later(EZB_BDB_MODE_INITIALIZATION);
            } else if (ezb_bdb_is_factory_new()) {
#ifdef WHY_ZB_ROUTER
                ESP_LOGI(TAG, "factory new: looking for an open network to join");
                ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
#else
                ESP_LOGI(TAG, "factory new: forming a network");
                ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_FORMATION);
#endif
            } else {
                ESP_LOGI(TAG, "network from the last start, opening it for %d s", OPEN_SECONDS);
                ezb_bdb_open_network(OPEN_SECONDS);
            }
        } break;
        case EZB_BDB_SIGNAL_FORMATION: {
            ezb_bdb_comm_status_t status = *((ezb_bdb_comm_status_t*)ezb_app_signal_get_params(sig));
            if (status == EZB_BDB_STATUS_SUCCESS) {
                ESP_LOGI(TAG, "formed network: PAN 0x%04hx, channel %d, short address 0x%04hx", ezb_nwk_get_panid(),
                         ezb_nwk_get_current_channel(), ezb_nwk_get_short_address());
                ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
            } else {
                ESP_LOGW(TAG, "formation failed (0x%02x), retrying", status);
                retry_later(EZB_BDB_MODE_NETWORK_FORMATION);
            }
        } break;
        case EZB_BDB_SIGNAL_STEERING: {
            ezb_bdb_comm_status_t status = *((ezb_bdb_comm_status_t*)ezb_app_signal_get_params(sig));
#ifdef WHY_ZB_ROUTER
            if (status == EZB_BDB_STATUS_SUCCESS) {
                ESP_LOGI(TAG, "joined network: PAN 0x%04hx, channel %d, short address 0x%04hx", ezb_nwk_get_panid(),
                         ezb_nwk_get_current_channel(), ezb_nwk_get_short_address());
            } else {
                ESP_LOGW(TAG, "no open network found (0x%02x), retrying", status);
                retry_later(EZB_BDB_MODE_NETWORK_STEERING);
            }
#else
            ESP_LOGI(TAG, "network open for joining (0x%02x)", status);
#endif
        } break;
        case EZB_ZDO_SIGNAL_DEVICE_ANNCE: {
            const ezb_zdo_signal_device_annce_params_t* p = ezb_app_signal_get_params(sig);
            joined++;
#ifndef WHY_ZB_ROUTER
            add_lamp(p->short_addr);
#endif
            ESP_LOGI(TAG, "device joined or rejoined: short 0x%04hx (%d so far)", p->short_addr, joined);
        } break;
        case EZB_ZDO_SIGNAL_LEAVE_INDICATION:
            ESP_LOGI(TAG, "a device left the network");
            break;
        case EZB_NWK_SIGNAL_PERMIT_JOIN_STATUS: {
            uint8_t duration = *(uint8_t*)ezb_app_signal_get_params(sig);
            ESP_LOGI(TAG, "permit join: %d s", duration);
        } break;
        default:
            ESP_LOGI(TAG, "signal %s (0x%02x)", ezb_app_signal_to_string(type), type);
            break;
    }
    return true;
}

static void zigbee_task(void* arg) {
    esp_zigbee_config_t config = {
        .device_config =
            {
#ifdef WHY_ZB_ROUTER
                .device_type         = EZB_NWK_DEVICE_TYPE_ROUTER,
#else
                .device_type         = EZB_NWK_DEVICE_TYPE_COORDINATOR,
#endif
                .install_code_policy = false,
                .zczr_config         = {.max_children = 10},
            },
        .platform_config =
            {
                .storage_partition_name = "nvs",
                .radio_config =
                    {
                        .radio_mode = ESP_ZIGBEE_RADIO_MODE_UART_RCP,
                        .radio_uart_config =
                            {
                                .port = 1,
                                .uart_config =
                                    {
                                        .baud_rate  = 460800,
                                        .data_bits  = UART_DATA_8_BITS,
                                        .parity     = UART_PARITY_DISABLE,
                                        .stop_bits  = UART_STOP_BITS_1,
                                        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
                                        .source_clk = UART_SCLK_DEFAULT,
                                    },
                                .rx_pin = 15,  // from the C6 U0TXD
                                .tx_pin = 16,  // to the C6 U0RXD
                            },
                    },
            },
    };
    ESP_ERROR_CHECK(esp_zigbee_init(&config));

    ezb_aps_secur_enable_distributed_security(false);
    ESP_ERROR_CHECK(ezb_bdb_set_primary_channel_set(CHANNEL_MASK));
    ESP_ERROR_CHECK(ezb_bdb_set_secondary_channel_set(0x07FFF800U));
    ESP_ERROR_CHECK(ezb_app_signal_add_handler(signal_handler));
#ifdef WHY_ZB_ROUTER
    // The C6 RCP reports low LQI values (44 at -58 dBm): the default minimum LQI for joining skips every router
    ESP_LOGI(TAG, "minimum join LQI was %d, now 0", ezb_nwk_get_min_join_lqi());
    ezb_nwk_set_min_join_lqi(0);
#endif

    ezb_af_device_desc_t dev_desc = ezb_af_create_device_desc();
#ifdef WHY_ZB_ROUTER
    ezb_zha_on_off_light_config_t light_cfg = EZB_ZHA_ON_OFF_LIGHT_CONFIG();
    ezb_af_ep_desc_t              ep_desc   = ezb_zha_create_on_off_light(GATEWAY_EP, &light_cfg);
#else
    ezb_zha_custom_gateway_config_t gw_cfg  = EZB_ZHA_CUSTOM_GATEWAY_CONFIG();
    ezb_af_ep_desc_t                ep_desc = ezb_zha_create_custom_gateway(GATEWAY_EP, &gw_cfg);
    ezb_af_endpoint_add_cluster_desc(ep_desc, ezb_zcl_on_off_create_cluster_desc(NULL, EZB_ZCL_CLUSTER_CLIENT));
#endif
    ezb_zcl_cluster_desc_t basic = ezb_af_endpoint_get_cluster_desc(ep_desc, EZB_ZCL_CLUSTER_ID_BASIC, EZB_ZCL_CLUSTER_SERVER);
    ezb_zcl_basic_cluster_desc_add_attr(basic, EZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, (void*)"\x07" "WHY2025");
    ezb_zcl_basic_cluster_desc_add_attr(basic, EZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, (void*)"\x0a" "zigbeetest");
    ESP_ERROR_CHECK(ezb_af_device_add_endpoint_desc(dev_desc, ep_desc));
    ESP_ERROR_CHECK(ezb_af_device_desc_register(dev_desc));
#ifdef WHY_ZB_ROUTER
    ezb_zcl_core_action_handler_register(zcl_action_handler);
#else
    xTimerStart(xTimerCreate("toggle", pdMS_TO_TICKS(3000), pdTRUE, NULL, toggle_cb), 0);
#endif

    ESP_ERROR_CHECK(esp_zigbee_start(false));
    esp_zigbee_launch_mainloop();
    esp_zigbee_deinit();
    vTaskDelete(NULL);
}

void app_main(void) {
    // The BSP powers the C6, which is the 802.15.4 radio
    bsp_configuration_t bsp = {.display = {.requested_color_format = BSP_DISPLAY_COLOR_FORMAT_24_888RGB, .num_fbs = 1}};
    bsp_device_initialize(&bsp);
#ifdef WHY_ZB_ROUTER
    lamp_init();
    xTaskCreate(console_task, "console", 3072, NULL, 2, NULL);
#endif
    bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_APPLICATION);
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_LOGI(TAG, "starting Zigbee " ROLE_NAME);
    xTaskCreate(zigbee_task, "zigbee", 8192, NULL, 5, NULL);
}
