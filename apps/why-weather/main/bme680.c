#include "bme680.h"
#include <math.h>
#include <string.h>
#include "bsp/i2c.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char* TAG = "bme680";

#define REG_CHIP_ID   0xD0
#define CHIP_ID       0x61
#define REG_RESET     0xE0
#define REG_COEFF1    0x8A  // 23 bytes
#define REG_COEFF2    0xE1  // 14 bytes
#define REG_COEFF3    0x00  // 5 bytes
#define REG_CTRL_HUM  0x72
#define REG_CTRL_MEAS 0x74
#define REG_CONFIG    0x75
#define REG_CTRL_GAS1 0x71
#define REG_RES_HEAT0 0x5A
#define REG_GAS_WAIT0 0x64
#define REG_FIELD0    0x1D  // 15 bytes of results

#define HEATER_TEMP 320  // °C
#define HEATER_MS   150

static i2c_master_dev_handle_t dev;

static struct {
    float t1, t2, t3;
    float p1, p2, p3, p4, p5, p6, p7, p8, p9, p10;
    float h1, h2, h3, h4, h5, h6, h7;
    float g1, g2, g3;
    int   res_heat_range, res_heat_val, range_sw_err;
} cal;

static esp_err_t rd(uint8_t reg, uint8_t* buf, size_t n) {
    bsp_i2c_primary_bus_claim();
    esp_err_t e = i2c_master_transmit_receive(dev, &reg, 1, buf, n, 100);
    bsp_i2c_primary_bus_release();
    return e;
}

static esp_err_t wr(uint8_t reg, uint8_t v) {
    uint8_t b[2] = {reg, v};
    bsp_i2c_primary_bus_claim();
    esp_err_t e = i2c_master_transmit(dev, b, 2, 100);
    bsp_i2c_primary_bus_release();
    return e;
}

esp_err_t bme680_init(void) {
    i2c_master_bus_handle_t bus;
    esp_err_t               e = bsp_i2c_primary_bus_get_handle(&bus);
    if (e != ESP_OK) return e;
    // 0x76: the WHY2025 badge's own sensor; 0x77: the default of most BME680 breakout boards
    static const uint8_t addrs[] = {0x76, 0x77};
    for (int i = 0;; i++) {
        if (i == sizeof(addrs)) return ESP_ERR_NOT_FOUND;
        bsp_i2c_primary_bus_claim();
        e = i2c_master_probe(bus, addrs[i], 100);
        bsp_i2c_primary_bus_release();
        if (e != ESP_OK) continue;
        i2c_device_config_t dc = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addrs[i], .scl_speed_hz = 400000};
        if ((e = i2c_master_bus_add_device(bus, &dc, &dev)) != ESP_OK) return e;
        uint8_t id = 0;
        if (rd(REG_CHIP_ID, &id, 1) == ESP_OK && id == CHIP_ID) {
            ESP_LOGI(TAG, "BME680 at 0x%02x", addrs[i]);
            break;
        }
        ESP_LOGW(TAG, "0x%02x: chip id 0x%02x, not a BME680", addrs[i], id);
        i2c_master_bus_rm_device(dev);
    }
    wr(REG_RESET, 0xB6);
    vTaskDelay(pdMS_TO_TICKS(10));

    uint8_t c[42];
    if ((e = rd(REG_COEFF1, c, 23)) != ESP_OK) return e;
    if ((e = rd(REG_COEFF2, c + 23, 14)) != ESP_OK) return e;
    if ((e = rd(REG_COEFF3, c + 37, 5)) != ESP_OK) return e;
#define U16(m, l) ((uint16_t)((c[m] << 8) | c[l]))
#define S16(m, l) ((int16_t)((c[m] << 8) | c[l]))
    cal.t2  = S16(1, 0);
    cal.t3  = (int8_t)c[2];
    cal.p1  = U16(5, 4);
    cal.p2  = S16(7, 6);
    cal.p3  = (int8_t)c[8];
    cal.p4  = S16(11, 10);
    cal.p5  = S16(13, 12);
    cal.p7  = (int8_t)c[14];
    cal.p6  = (int8_t)c[15];
    cal.p8  = S16(19, 18);
    cal.p9  = S16(21, 20);
    cal.p10 = c[22];
    cal.h2  = (uint16_t)((c[23] << 4) | (c[24] >> 4));
    cal.h1  = (uint16_t)((c[25] << 4) | (c[24] & 0x0F));
    cal.h3  = (int8_t)c[26];
    cal.h4  = (int8_t)c[27];
    cal.h5  = (int8_t)c[28];
    cal.h6  = c[29];
    cal.h7  = (int8_t)c[30];
    cal.t1  = U16(32, 31);
    cal.g2  = S16(34, 33);
    cal.g1  = (int8_t)c[35];
    cal.g3  = (int8_t)c[36];
    cal.res_heat_val   = (int8_t)c[37];
    cal.res_heat_range = (c[39] & 0x30) >> 4;
    cal.range_sw_err   = ((int8_t)c[41] & 0xF0) / 16;
#undef U16
#undef S16

    // oversampling: humidity x2, temperature x8, pressure x4; IIR filter coefficient 3
    wr(REG_CTRL_HUM, 0x02);
    wr(REG_CONFIG, 0x02 << 2);
    wr(REG_CTRL_MEAS, (0x04 << 5) | (0x03 << 2));
    // heater: 150 ms (factor 4: 37 x 4 = 148 ms) at the target temperature, set before each measurement
    wr(REG_GAS_WAIT0, (1 << 6) | 37);
    wr(REG_CTRL_GAS1, 0x10);  // run_gas, heater profile 0
    return ESP_OK;
}

static uint8_t heater_code(float ambient) {
    float var1 = cal.g1 / 16.0f + 49.0f;
    float var2 = (cal.g2 / 32768.0f) * 0.0005f + 0.00235f;
    float var3 = cal.g3 / 1024.0f;
    float var4 = var1 * (1.0f + var2 * HEATER_TEMP);
    float var5 = var4 + var3 * ambient;
    float r    = 3.4f * (var5 * (4.0f / (4.0f + cal.res_heat_range)) * (1.0f / (1.0f + cal.res_heat_val * 0.002f)) - 25);
    return r < 0 ? 0 : r > 255 ? 255 : (uint8_t)r;
}

esp_err_t bme680_measure(bme680_reading_t* out) {
    static float ambient = 25;
    wr(REG_RES_HEAT0, heater_code(ambient));
    esp_err_t e = wr(REG_CTRL_MEAS, (0x04 << 5) | (0x03 << 2) | 0x01);  // forced mode
    if (e != ESP_OK) return e;
    vTaskDelay(pdMS_TO_TICKS(HEATER_MS + 60));
    uint8_t b[15];
    for (int tries = 0;; tries++) {
        if ((e = rd(REG_FIELD0, b, sizeof(b))) != ESP_OK) return e;
        if (b[0] & 0x80) break;  // new data
        if (tries > 20) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    uint32_t adc_p = ((uint32_t)b[2] << 12) | ((uint32_t)b[3] << 4) | (b[4] >> 4);
    uint32_t adc_t = ((uint32_t)b[5] << 12) | ((uint32_t)b[6] << 4) | (b[7] >> 4);
    uint32_t adc_h = ((uint32_t)b[8] << 8) | b[9];
    uint32_t adc_g = ((uint32_t)b[13] << 2) | (b[14] >> 6);
    int      range = b[14] & 0x0F;

    // temperature
    float v1     = (adc_t / 16384.0f - cal.t1 / 1024.0f) * cal.t2;
    float v2     = (adc_t / 131072.0f - cal.t1 / 8192.0f);
    v2           = v2 * v2 * cal.t3 * 16.0f;
    float t_fine = v1 + v2;
    float t      = t_fine / 5120.0f;

    // pressure
    v1      = t_fine / 2.0f - 64000.0f;
    v2      = v1 * v1 * (cal.p6 / 131072.0f);
    v2      = v2 + v1 * cal.p5 * 2.0f;
    v2      = v2 / 4.0f + cal.p4 * 65536.0f;
    v1      = ((cal.p3 * v1 * v1) / 16384.0f + cal.p2 * v1) / 524288.0f;
    v1      = (1.0f + v1 / 32768.0f) * cal.p1;
    float p = 1048576.0f - adc_p;
    if (v1 != 0) {
        p        = ((p - v2 / 4096.0f) * 6250.0f) / v1;
        v1       = (cal.p9 * p * p) / 2147483648.0f;
        v2       = p * (cal.p8 / 32768.0f);
        float v3 = (p / 256.0f) * (p / 256.0f) * (p / 256.0f) * (cal.p10 / 131072.0f);
        p        = p + (v1 + v2 + v3 + cal.p7 * 128.0f) / 16.0f;
    } else {
        p = 0;
    }

    // humidity
    v1       = adc_h - (cal.h1 * 16.0f + (cal.h3 / 2.0f) * t);
    v2       = v1 * ((cal.h2 / 262144.0f) * (1.0f + (cal.h4 / 16384.0f) * t + (cal.h5 / 1048576.0f) * t * t));
    float v3 = cal.h6 / 16384.0f, v4 = cal.h7 / 2097152.0f;
    float h  = v2 + (v3 + v4 * t) * v2 * v2;
    if (h > 100) h = 100;
    if (h < 0) h = 0;

    // gas resistance
    static const float k1[16] = {1, 1, 1, 1, 1, 0.99f, 1, 0.992f, 1, 1, 0.998f, 0.995f, 1, 0.99f, 1, 1};
    static const float k2[16] = {8000000.0f, 4000000.0f, 2000000.0f, 1000000.0f, 499500.4995f, 248262.1648f,
                                 125000.0f,  63004.03226f, 31281.28128f, 15625.0f, 7812.5f, 3906.25f,
                                 1953.125f,  976.5625f,    488.28125f,   244.140625f};
    float              g1    = (1340.0f + 5.0f * cal.range_sw_err) * k1[range];
    float              gas   = g1 * k2[range] / (adc_g - 512.0f + g1);
    bool               valid = (b[14] & 0x20) && (b[14] & 0x10);  // gas_valid and heat_stab

    ambient          = t;
    out->temperature = t;
    out->humidity    = h;
    out->pressure    = p / 100.0f;
    out->gas         = valid ? gas / 1000.0f : 0;
    out->gas_valid   = valid;
    return ESP_OK;
}
