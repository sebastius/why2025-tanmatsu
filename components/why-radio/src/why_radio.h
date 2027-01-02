#pragma once
// Shared by why_espnow.c and why_sniffer.c: one request at a time per message ID, answered by the C6 with
// {VERSION, RESULT, command, esp_err_t}
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define WHY_RADIO_VERSION 1
#define WHY_RADIO_RESULT  0x81

typedef struct {
    uint32_t          msg_id;
    void (*on_message)(uint32_t msg_id, const uint8_t* data, size_t len);  // the module's own; passes answers on
    SemaphoreHandle_t lock, answered;
    volatile int32_t  result;
    volatile uint8_t  waiting_for;
} why_radio_link_t;

esp_err_t why_radio_request(why_radio_link_t* link, const uint8_t* message, size_t len);
// From the module's on_message: true when it was the answer to a request
bool      why_radio_answer(why_radio_link_t* link, const uint8_t* data, size_t len);
