#include "why_radio.h"
#include <stdbool.h>

// Weak: an app without ESP-Hosted still links, and every call returns ESP_ERR_NOT_SUPPORTED
extern esp_err_t esp_hosted_send_custom_data(uint32_t msg_id, const uint8_t* data, size_t len) __attribute__((weak));
extern esp_err_t esp_hosted_register_custom_callback(uint32_t msg_id,
                                                     void (*callback)(uint32_t, const uint8_t*, size_t))
    __attribute__((weak));

static portMUX_TYPE setup = portMUX_INITIALIZER_UNLOCKED;

static esp_err_t connect(why_radio_link_t* link) {
    if (link->lock) return ESP_OK;
    SemaphoreHandle_t lock = xSemaphoreCreateMutex(), answered = xSemaphoreCreateBinary();
    if (!lock || !answered) {
        if (lock) vSemaphoreDelete(lock);
        if (answered) vSemaphoreDelete(answered);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t res = esp_hosted_register_custom_callback(link->msg_id, link->on_message);
    if (res != ESP_OK) {
        vSemaphoreDelete(lock);
        vSemaphoreDelete(answered);
        return res;
    }
    taskENTER_CRITICAL(&setup);
    link->answered = answered;
    link->lock     = lock;
    taskEXIT_CRITICAL(&setup);
    return ESP_OK;
}

esp_err_t why_radio_request(why_radio_link_t* link, const uint8_t* message, size_t len) {
    if (!esp_hosted_send_custom_data || !esp_hosted_register_custom_callback) return ESP_ERR_NOT_SUPPORTED;
    esp_err_t res = connect(link);
    if (res != ESP_OK) return res;
    xSemaphoreTake(link->lock, portMAX_DELAY);
    xSemaphoreTake(link->answered, 0);
    link->waiting_for = message[1];
    res               = esp_hosted_send_custom_data(link->msg_id, message, len);
    if (res == ESP_OK) {
        // No answer: C6 firmware without this feature
        res = xSemaphoreTake(link->answered, pdMS_TO_TICKS(500)) == pdTRUE ? link->result : ESP_ERR_NOT_SUPPORTED;
    }
    link->waiting_for = 0;
    xSemaphoreGive(link->lock);
    return res;
}

bool why_radio_answer(why_radio_link_t* link, const uint8_t* data, size_t len) {
    if (len < 7 || data[1] != WHY_RADIO_RESULT) return false;
    if (link->answered && data[2] == link->waiting_for) {
        link->result = (int32_t)(data[3] | data[4] << 8 | data[5] << 16 | (uint32_t)data[6] << 24);
        xSemaphoreGive(link->answered);
    }
    return true;
}
