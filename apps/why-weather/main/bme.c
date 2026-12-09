// BME680/BME688/BME690 driver.
// BME690: the calibration layout and the compensation formulas are those of Bosch Sensortec's BME690 SensorAPI
// (github.com/boschsensortec/BME690_SensorAPI, bme69x.c, floating point variant),
// under this licence:
//
// Copyright (c) 2024 Bosch Sensortec GmbH. All rights reserved.
//
// BSD-3-Clause
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// 1. Redistributions of source code must retain the above copyright
//     notice, this list of conditions and the following disclaimer.
//
// 2. Redistributions in binary form must reproduce the above copyright
//     notice, this list of conditions and the following disclaimer in the
//     documentation and/or other materials provided with the distribution.
//
// 3. Neither the name of the copyright holder nor the names of its
//     contributors may be used to endorse or promote products derived from
//     this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
// FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
// COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
// INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
// (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
// SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
// HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
// STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
// IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
#include "bme.h"
#include <math.h>
#include <string.h>
#include "bsp/i2c.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char* TAG = "bme";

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
#define REG_FIELD0    0x1D  // 17 bytes of results
#define REG_VARIANT   0xF0  // 0: BME680, 1: BME688, 2: BME690

#define HEATER_TEMP 320  // °C
#define HEATER_MS   150

static i2c_master_dev_handle_t dev;
static bme_model_t             model = BME_NONE;

static struct {
    double t1, t2, t3;
    double p1, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11;
    double h1, h2, h3, h4, h5, h6, h7;
    float  g1, g2, g3;
    int    res_heat_range, res_heat_val, range_sw_err;
} cal;

bme_model_t bme_model(void) { return model; }
const char* bme_name(void) { return model == BME680 ? "BME680" : model == BME688 ? "BME688" : model == BME690 ? "BME690" : "none"; }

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

esp_err_t bme_init(void) {
    i2c_master_bus_handle_t bus;
    esp_err_t               e = bsp_i2c_primary_bus_get_handle(&bus);
    if (e != ESP_OK) return e;
    // 0x76: the WHY2025 badge's own sensor; 0x77: the default of most breakout boards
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
            uint8_t variant = 0;
            rd(REG_VARIANT, &variant, 1);
            model = variant == 0 ? BME680 : variant == 1 ? BME688 : BME690;
            ESP_LOGI(TAG, "%s (variant %d) at 0x%02x", bme_name(), variant, addrs[i]);
            break;
        }
        ESP_LOGW(TAG, "0x%02x: chip id 0x%02x, not a BME68x/69x", addrs[i], id);
        i2c_master_bus_rm_device(dev);
    }
    wr(REG_RESET, 0xB6);
    // After the soft reset the chip copies its calibration from NVM: read too early and it is all zeros (seen on
    // the WHY2025 badge: 0.00 °C, -1135 hPa). Wait for it, and read again while T1/T2 are still empty.
    uint8_t c[42];
    for (int tries = 0;; tries++) {
        vTaskDelay(pdMS_TO_TICKS(10));
        if ((e = rd(REG_COEFF1, c, 23)) != ESP_OK) return e;
        if ((e = rd(REG_COEFF2, c + 23, 14)) != ESP_OK) return e;
        if ((e = rd(REG_COEFF3, c + 37, 5)) != ESP_OK) return e;
        bool empty = (c[0] | c[1] | c[31] | c[32]) == 0;  // T2 and T1
        if (!empty) {
            ESP_LOGI(TAG, "calibration read after %d ms", (tries + 1) * 10);
            break;
        }
        if (tries == 20) {
            ESP_LOGE(TAG, "calibration still empty after %d ms", (tries + 1) * 10);
            return ESP_ERR_INVALID_STATE;
        }
    }
#define U16(m, l) ((uint16_t)((c[m] << 8) | c[l]))
#define S16(m, l) ((int16_t)((c[m] << 8) | c[l]))
    if (model == BME690) {
        // indices and types as in bme69x.c get_calib_data()
        cal.t1  = U16(32, 31);
        cal.t2  = U16(1, 0);
        cal.t3  = (int8_t)c[2];
        cal.p5  = S16(5, 4);
        cal.p6  = S16(7, 6);
        cal.p7  = (int8_t)c[8];
        cal.p8  = (int8_t)c[9];
        cal.p1  = U16(11, 10);
        cal.p2  = U16(13, 12);
        cal.p3  = (int8_t)c[14];
        cal.p4  = (int8_t)c[15];
        cal.p9  = S16(19, 18);
        cal.p10 = (int8_t)c[20];
        cal.p11 = (int8_t)c[21];
        int h5  = (c[23] << 4) | (c[24] >> 4);
        int h1  = (c[25] << 4) | (c[24] & 0x0F);
        cal.h5  = h5 > 2047 ? h5 - 4096 : h5;
        cal.h1  = h1 > 2047 ? h1 - 4096 : h1;
        cal.h2  = (int8_t)c[26];
        cal.h4  = (int8_t)c[27];
        cal.h3  = c[28];
        cal.h6  = c[29];
    } else {
        // BME680/BME688: the BME680 datasheet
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
    }
    cal.g2             = S16(34, 33);
    cal.g1             = (int8_t)c[35];
    cal.g3             = (int8_t)c[36];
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
    // run_gas, heater profile 0: bit 4 on the BME680, bit 5 on the BME688 and BME690
    wr(REG_CTRL_GAS1, model == BME680 ? 0x10 : 0x20);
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

esp_err_t bme_measure(bme_reading_t* out) {
    static float ambient = 25;
    wr(REG_RES_HEAT0, heater_code(ambient));
    esp_err_t e = wr(REG_CTRL_MEAS, (0x04 << 5) | (0x03 << 2) | 0x01);  // forced mode
    if (e != ESP_OK) return e;
    vTaskDelay(pdMS_TO_TICKS(HEATER_MS + 60));
    uint8_t b[17];
    double  t, p, h;
    for (int tries = 0;; tries++) {
        if ((e = rd(REG_FIELD0, b, sizeof(b))) != ESP_OK) return e;
        if (b[0] & 0x80) break;  // new data
        if (tries > 20) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (model == BME690) {
        double adc_p = ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 8) | b[4];
        double adc_t = ((uint32_t)b[5] << 16) | ((uint32_t)b[6] << 8) | b[7];
        double adc_h = ((uint32_t)b[8] << 8) | b[9];
        // temperature
        double cf = adc_t - cal.t1 * 256.0;
        t         = cf * (cal.t2 / 1073741824.0) + cf * cf * (cal.t3 / 281474976710656.0);
        // pressure (Pa)
        double o    = cal.p1 * 8.0;
        double tk10 = cal.p2 / 64.0, tk20 = cal.p3 / 256.0, tk30 = cal.p4 / 32768.0;
        double s    = (cal.p5 - 16384.0) / 1048576.0;
        double tk1s = (cal.p6 - 16384.0) / 536870912.0;
        double tk2s = cal.p7 / 4294967296.0, tk3s = cal.p8 / 137438953472.0;
        double nls = cal.p9 / 281474976710656.0, tknls = cal.p10 / 281474976710656.0;
        double nls3 = cal.p11 / (34359738368.0 * 1073741824.0);
        p = o + tk10 * t + tk20 * t * t + tk30 * t * t * t + adc_p * (s + tk1s * t + tk2s * t * t + tk3s * t * t * t) +
            adc_p * adc_p * (nls + tknls * t) + adc_p * adc_p * adc_p * nls3;
        // humidity
        double tc    = t * 5120 - 76800;
        double hoff  = adc_h - (cal.h1 * 64.0 + cal.h2 / 16384.0 * tc);
        double tk1sh = cal.h4 / 67108864.0, tk2sh = cal.h3 / 67108864.0;
        double hs    = hoff * (cal.h5 / 65536.0) * (1 + tk1sh * tc + tk1sh * tk2sh * tc * tc);
        h            = hs * (1 - cal.h6 / 524288.0 * hs);
    } else {
        double adc_p = ((uint32_t)b[2] << 12) | ((uint32_t)b[3] << 4) | (b[4] >> 4);
        double adc_t = ((uint32_t)b[5] << 12) | ((uint32_t)b[6] << 4) | (b[7] >> 4);
        double adc_h = ((uint32_t)b[8] << 8) | b[9];
        // temperature
        double v1     = (adc_t / 16384.0 - cal.t1 / 1024.0) * cal.t2;
        double v2     = (adc_t / 131072.0 - cal.t1 / 8192.0);
        v2            = v2 * v2 * cal.t3 * 16.0;
        double t_fine = v1 + v2;
        t             = t_fine / 5120.0;
        // pressure (Pa)
        v1 = t_fine / 2.0 - 64000.0;
        v2 = v1 * v1 * (cal.p6 / 131072.0);
        v2 = v2 + v1 * cal.p5 * 2.0;
        v2 = v2 / 4.0 + cal.p4 * 65536.0;
        v1 = ((cal.p3 * v1 * v1) / 16384.0 + cal.p2 * v1) / 524288.0;
        v1 = (1.0 + v1 / 32768.0) * cal.p1;
        p  = 1048576.0 - adc_p;
        if (v1 != 0) {
            p         = ((p - v2 / 4096.0) * 6250.0) / v1;
            v1        = (cal.p9 * p * p) / 2147483648.0;
            v2        = p * (cal.p8 / 32768.0);
            double v3 = (p / 256.0) * (p / 256.0) * (p / 256.0) * (cal.p10 / 131072.0);
            p         = p + (v1 + v2 + v3 + cal.p7 * 128.0) / 16.0;
        } else {
            p = 0;
        }
        // humidity
        v1        = adc_h - (cal.h1 * 16.0 + (cal.h3 / 2.0) * t);
        v2        = v1 * ((cal.h2 / 262144.0) * (1.0 + (cal.h4 / 16384.0) * t + (cal.h5 / 1048576.0) * t * t));
        double v3 = cal.h6 / 16384.0, v4 = cal.h7 / 2097152.0;
        h         = v2 + (v3 + v4 * t) * v2 * v2;
    }
    if (h < 0) h = 0;
    if (h > 100) h = 100;

    // gas resistance (ohm)
    double gas;
    bool   valid;
    if (model == BME680) {  // gas_r in 0x2A/0x2B, the "low" formula with its range tables
        static const float k1[16] = {1, 1, 1, 1, 1, 0.99f, 1, 0.992f, 1, 1, 0.998f, 0.995f, 1, 0.99f, 1, 1};
        static const float k2[16] = {8000000.0f, 4000000.0f, 2000000.0f, 1000000.0f, 499500.4995f, 248262.1648f,
                                     125000.0f,  63004.03226f, 31281.28128f, 15625.0f, 7812.5f, 3906.25f,
                                     1953.125f,  976.5625f,    488.28125f,   244.140625f};
        int   adc_g = (b[13] << 2) | (b[14] >> 6);
        int   range = b[14] & 0x0F;
        float g1    = (1340.0f + 5.0f * cal.range_sw_err) * k1[range];
        gas         = g1 * k2[range] / (adc_g - 512.0f + g1);
        valid       = (b[14] & 0x20) && (b[14] & 0x10);
    } else {  // BME688/BME690: gas_r in 0x2C/0x2D, the "high" formula
        int adc_g = (b[15] << 2) | (b[16] >> 6);
        int range = b[16] & 0x0F;
        gas       = 1000000.0 * (262144 >> range) / (4096 + 3 * (adc_g - 512));
        valid     = (b[16] & 0x20) && (b[16] & 0x10);  // gas_valid and heat_stab
    }

    ambient          = t;
    out->temperature = t;
    out->humidity    = h;
    out->pressure    = p / 100.0;
    out->gas         = valid ? gas / 1000.0 : 0;
    out->gas_valid   = valid;
    return ESP_OK;
}
