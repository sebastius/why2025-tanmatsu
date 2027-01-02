#pragma once
// Start ESPARGOS esp-sdr on the C6 (tools/c6-sdr), once: the C6 restarts into it and its UART0 speaks esp-sdr's
// protocol (1 Mbaud, on the P4's GPIO15/16). The next reset of the C6 brings ESP-Hosted back. Needs the WHY2025
// C6 firmware with esp-sdr in ota_1 (web flasher); otherwise ESP_ERR_NOT_FOUND or ESP_ERR_NOT_SUPPORTED.
#include "esp_err.h"

esp_err_t why_sdr_boot(void);
