#pragma once
// Bosch BME680 on the BSP's I2C bus, address 0x76 (the WHY2025 badge's own) or 0x77 (most breakout boards): temperature, humidity, pressure and gas resistance.
// Forced mode, one measurement per call; the formulas are the floating point ones of the BME680 datasheet.
#include <stdbool.h>
#include "esp_err.h"

typedef struct {
    float temperature;  // °C, as measured (the badge warms the sensor: see the offset in main.c)
    float humidity;     // %RH
    float pressure;     // hPa
    float gas;          // kOhm, 0 when the heater was not stable
    bool  gas_valid;
} bme680_reading_t;

esp_err_t bme680_init(void);
esp_err_t bme680_measure(bme680_reading_t* out);  // takes about 200 ms (heater 150 ms)
