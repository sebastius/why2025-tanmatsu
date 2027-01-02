// WHY2025 badge: start ESPARGOS esp-sdr (tools/c6-sdr) once, from the C6's ota_1. esp-sdr sets ota_0 (ESP-Hosted)
// as the next boot itself, so a reset brings ESP-Hosted back. The P4 side is apps/why-sdr. Everything of ours for
// it is in this file; ESP-Hosted itself only gets the call in app_main() and the line in CMakeLists.txt.
// Messages: P4 -> C6 {1, BOOT_SDR}; C6 -> P4 {1, RESULT, BOOT_SDR, esp_err_t (4 bytes LE)}, then the C6 restarts.
#include "why2025_sdr.h"
#include <string.h>
#include "esp_app_desc.h"
#include "esp_hosted_peer_data.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define MSG_ID  0x57485944  // "WHYD"
#define VERSION 1
enum { BOOT_SDR = 1 };
enum { RESULT = 0x81 };

static const char* const TAG = "why_sdr";

static void restart_task(void* arg) {
    vTaskDelay(pdMS_TO_TICKS(200));  // let the answer go out first
    esp_restart();
}

static esp_err_t boot_sdr(void) {
    const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);
    if (!p) return ESP_ERR_NOT_FOUND;
    esp_app_desc_t desc;
    if (esp_ota_get_partition_description(p, &desc) != ESP_OK || strcmp(desc.project_name, "esp_sdr") != 0) {
        return ESP_ERR_NOT_FOUND;  // no esp-sdr there (or an ESP-Hosted OTA image): stay
    }
    esp_err_t res = esp_ota_set_boot_partition(p);
    if (res == ESP_OK) xTaskCreate(restart_task, "why_sdr", 2048, NULL, 5, NULL);
    return res;
}

static void on_message(uint32_t msg_id, const uint8_t* data, size_t len) {
    if (len < 2 || data[0] != VERSION) return;
    int32_t res      = data[1] == BOOT_SDR ? boot_sdr() : ESP_ERR_NOT_SUPPORTED;
    uint8_t answer[] = {VERSION, RESULT, data[1], res & 0xFF, (res >> 8) & 0xFF, (res >> 16) & 0xFF, (res >> 24) & 0xFF};
    esp_hosted_send_custom_data(MSG_ID, answer, sizeof(answer));
    ESP_LOGI(TAG, "boot esp-sdr: %s", esp_err_to_name(res));
}

void why2025_sdr_start(void) {
    if (esp_hosted_register_custom_callback(MSG_ID, on_message) != ESP_OK) ESP_LOGE(TAG, "no SDR switch for the P4");
}
