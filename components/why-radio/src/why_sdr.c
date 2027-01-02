#include "why_sdr.h"
#include "why_radio.h"

#define MSG_ID 0x57485944  // "WHYD", see c6-hosted/fork/slave/main/why2025_sdr.c
enum { BOOT_SDR = 1 };

static void             on_message(uint32_t msg_id, const uint8_t* data, size_t len);
static why_radio_link_t link = {.msg_id = MSG_ID, .on_message = on_message};

static void on_message(uint32_t msg_id, const uint8_t* data, size_t len) {
    if (len >= 2 && data[0] == WHY_RADIO_VERSION) why_radio_answer(&link, data, len);
}

esp_err_t why_sdr_boot(void) {
    const uint8_t m[] = {WHY_RADIO_VERSION, BOOT_SDR};
    return why_radio_request(&link, m, sizeof(m));
}
