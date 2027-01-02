// WHY2025 badge: receive-only LoRa test on the ESP32-C6 with the RA-01SH (SX1262). See README.md.
// SAFETY: this program never puts the SX1262 in TX mode. There is no SetTx, SetTxContinuousWave or
// SetTxInfinitePreamble in it; keep it that way while the board has no antenna.
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char* TAG = "lora_rx";

#define PIN_SCK   6
#define PIN_MOSI  7
#define PIN_MISO  2
#define PIN_NSS   4
#define PIN_RESET 1
#define PIN_BUSY  11  // only with the mod's wire; the code waits fixed times and does not need it

#define FREQ_HZ   869525000UL  // Meshtastic EU_868 LongFast
#define SF        11
#define BW_CODE   0x05  // 250 kHz
#define CR_CODE   0x01  // 4/5
#define SYNC_WORD 0x2B  // Meshtastic

static spi_device_handle_t dev;

static void wait_ready(int ms) {
    vTaskDelay(pdMS_TO_TICKS(ms));
}

static void xfer(const uint8_t* tx, uint8_t* rx, size_t n) {
    spi_transaction_t t = {.length = n * 8, .tx_buffer = tx, .rx_buffer = rx};
    ESP_ERROR_CHECK(spi_device_polling_transmit(dev, &t));
    esp_rom_delay_us(200);
}

static void cmd(uint8_t op, const uint8_t* args, size_t n) {
    uint8_t b[16] = {op};
    memcpy(b + 1, args, n);
    xfer(b, NULL, n + 1);
    wait_ready(2);
}

// op, NOP (status), then n bytes of answer
static void cmd_read(uint8_t op, uint8_t* out, size_t n) {
    uint8_t tx[20] = {op}, rx[20] = {0};
    xfer(tx, rx, n + 2);
    memcpy(out, rx + 2, n);
}

static void read_reg(uint16_t addr, uint8_t* out, size_t n) {
    uint8_t tx[32] = {0x1D, addr >> 8, addr & 0xFF}, rx[32] = {0};
    xfer(tx, rx, n + 4);
    memcpy(out, rx + 4, n);
}

static void write_reg(uint16_t addr, const uint8_t* data, size_t n) {
    uint8_t tx[16] = {0x0D, addr >> 8, addr & 0xFF};
    memcpy(tx + 3, data, n);
    xfer(tx, NULL, n + 3);
    wait_ready(1);
}

static uint16_t device_errors(void) {
    uint8_t e[2];
    cmd_read(0x17, e, 2);
    return (e[0] << 8) | e[1];
}

static void setup_radio(bool tcxo) {
    cmd(0x80, (uint8_t[]){0x00}, 1);  // SetStandby(STDBY_RC)
    if (tcxo) cmd(0x97, (uint8_t[]){0x02, 0x00, 0x01, 0x40}, 4);  // DIO3 TCXO 1.8 V, 5 ms
    cmd(0x96, (uint8_t[]){0x01}, 1);  // SetRegulatorMode(DC-DC)
    cmd(0x07, (uint8_t[]){0x00, 0x00}, 2);  // ClearDeviceErrors
    cmd(0x89, (uint8_t[]){0x7F}, 1);  // Calibrate(all)
    wait_ready(10);
    cmd(0x98, (uint8_t[]){0xD7, 0xDB}, 2);  // CalibrateImage 863-870 MHz
    wait_ready(10);
    cmd(0x9D, (uint8_t[]){0x01}, 1);  // DIO2 as RF switch (goes to TX only in TX, which we never use)
    cmd(0x8A, (uint8_t[]){0x01}, 1);  // SetPacketType(LoRa)
    uint32_t f = (uint32_t)(((uint64_t)FREQ_HZ << 25) / 32000000ULL);
    cmd(0x86, (uint8_t[]){f >> 24, f >> 16, f >> 8, f}, 4);  // SetRfFrequency
    cmd(0x8F, (uint8_t[]){0x00, 0x00}, 2);  // SetBufferBaseAddress
    cmd(0x8B, (uint8_t[]){SF, BW_CODE, CR_CODE, 0x00}, 4);  // SetModulationParams, LDRO off
    cmd(0x8C, (uint8_t[]){0x00, 0x10, 0x00, 0xFF, 0x01, 0x00}, 6);  // preamble 16, explicit, 255, CRC, IQ std
    write_reg(0x0740, (uint8_t[]){(SYNC_WORD & 0xF0) | 0x04, ((SYNC_WORD & 0x0F) << 4) | 0x04}, 2);
    // IRQ: RxDone, HeaderErr, CrcErr to nothing (we poll)
    cmd(0x08, (uint8_t[]){0x00, 0x62, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, 8);
    cmd(0x02, (uint8_t[]){0xFF, 0xFF}, 2);  // ClearIrqStatus
    cmd(0x82, (uint8_t[]){0xFF, 0xFF, 0xFF}, 3);  // SetRx(continuous)
}

void app_main(void) {
    gpio_config_t out = {.pin_bit_mask = 1ULL << PIN_RESET, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&out);
    gpio_set_level(PIN_RESET, 0);
    vTaskDelay(pdMS_TO_TICKS(5));
    gpio_set_level(PIN_RESET, 1);
    vTaskDelay(pdMS_TO_TICKS(50));

    spi_bus_config_t bus = {.sclk_io_num = PIN_SCK, .mosi_io_num = PIN_MOSI, .miso_io_num = PIN_MISO,
                            .quadwp_io_num = -1, .quadhd_io_num = -1};
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));
    spi_device_interface_config_t dc = {.clock_speed_hz = 2000000, .mode = 0, .spics_io_num = PIN_NSS, .queue_size = 1};
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &dc, &dev));

    char ver[17] = {0};
    read_reg(0x0320, (uint8_t*)ver, 16);
    ESP_LOGI(TAG, "SX126x version string: \"%s\"", ver);

    setup_radio(false);
    uint16_t err = device_errors();
    ESP_LOGI(TAG, "device errors without TCXO: 0x%04x", err);
    if (err & 0x0020) {  // XOSC_START_ERR: the module has a TCXO on DIO3
        setup_radio(true);
        ESP_LOGI(TAG, "device errors with TCXO: 0x%04x", device_errors());
    }
    uint8_t st[1];
    cmd_read(0xC0, st, 0);
    uint8_t tx[2] = {0xC0, 0}, rx[2];
    xfer(tx, rx, 2);
    ESP_LOGI(TAG, "status 0x%02x (chip mode %d: 5 = RX), listening on %lu Hz SF%d BW250", rx[1], (rx[1] >> 4) & 7,
             (unsigned long)FREQ_HZ, SF);

    int packets = 0, crc_errors = 0, header_errors = 0;
    int64_t rssi_sum = 0;
    int     rssi_n = 0, rssi_min = 0, rssi_max = -200;
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        uint8_t irq[2];
        cmd_read(0x12, irq, 2);
        uint16_t flags = (irq[0] << 8) | irq[1];
        if (flags) {
            if (flags & 0x0002) {  // RxDone
                uint8_t ps[3], bs[2];
                cmd_read(0x14, ps, 3);
                cmd_read(0x13, bs, 2);
                if (flags & 0x0040) {
                    crc_errors++;
                    ESP_LOGI(TAG, "packet with CRC error: %d bytes, rssi %d dBm", bs[0], -ps[0] / 2);
                } else {
                    packets++;
                    ESP_LOGI(TAG, "packet %d: %d bytes, rssi %d dBm, snr %.1f dB", packets, bs[0], -ps[0] / 2,
                             (int8_t)ps[1] / 4.0);
                }
            } else if (flags & 0x0020) {
                header_errors++;
            }
            cmd(0x02, (uint8_t[]){0xFF, 0xFF}, 2);
        }
        uint8_t r[1];
        cmd_read(0x15, r, 1);  // GetRssiInst: the noise floor
        int rssi = -r[0] / 2;
        rssi_sum += rssi;
        rssi_n++;
        if (rssi < rssi_min || rssi_n == 1) rssi_min = rssi;
        if (rssi > rssi_max) rssi_max = rssi;
        if (xTaskGetTickCount() - last >= pdMS_TO_TICKS(10000)) {
            ESP_LOGI(TAG, "10 s: %d packets, %d CRC errors, %d header errors, rssi avg %d min %d max %d dBm", packets,
                     crc_errors, header_errors, (int)(rssi_sum / rssi_n), rssi_min, rssi_max);
            rssi_sum = rssi_n = 0;
            rssi_max = -200;
            last = xTaskGetTickCount();
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
