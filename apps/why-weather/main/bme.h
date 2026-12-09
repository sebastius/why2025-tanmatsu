#pragma once
// Bosch BME680, BME688 or BME690 on the BSP's I2C bus, address 0x76 (the WHY2025 badge's own sensor) or 0x77
// (most breakout boards): temperature, humidity, pressure and gas resistance.
// The WHY2025 badge has a BME690: its schematic draws it with a BME680 symbol, but the sheet is called BME690. All
// three have chip id 0x61; the variant register tells them apart, and the BME690 has a different calibration layout
// and different formulas. Forced mode, one measurement per call.
#include <stdbool.h>
#include "esp_err.h"

typedef struct {
    float temperature;  // °C, as measured (the badge warms the sensor: see the offset in main.c)
    float humidity;     // %RH
    float pressure;     // hPa
    float gas;          // kOhm, 0 when the heater was not stable
    bool  gas_valid;
} bme_reading_t;

typedef enum { BME_NONE, BME680, BME688, BME690 } bme_model_t;

esp_err_t   bme_init(void);
bme_model_t bme_model(void);
const char* bme_name(void);  // "BME690" etc.
esp_err_t   bme_measure(bme_reading_t* out);  // takes about 200 ms (heater 150 ms)
