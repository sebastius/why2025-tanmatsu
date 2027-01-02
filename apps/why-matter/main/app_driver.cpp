/*
   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#include <esp_log.h>
#include <stdlib.h>

#include <app_priv.h>
#include <common_macros.h>
#include <esp_check.h>
#include <esp_matter.h>

#include "lamp.h"

using namespace chip::app::Clusters;
using namespace chip::app::Clusters::ColorControl::Attributes;
using namespace esp_matter;

static const char *TAG = "app_driver";
extern uint16_t light_endpoint_id;

// Global variables to store current XY color coordinates
static uint16_t current_x = 0;
static uint16_t current_y = 0;

/* Do any conversions/remapping for the actual value here */
static esp_err_t app_driver_light_set_power(led_driver_handle_t handle, const esp_matter_attr_val_t *val)
{
    return led_driver_set_power(handle, val->val.b);
}

static esp_err_t app_driver_light_set_brightness(led_driver_handle_t handle, const esp_matter_attr_val_t *val)
{
    int value = REMAP_TO_RANGE(val->val.u8, MATTER_BRIGHTNESS, STANDARD_BRIGHTNESS);
    return led_driver_set_brightness(handle, value);
}

static esp_err_t app_driver_light_set_hue(led_driver_handle_t handle, const esp_matter_attr_val_t *val)
{
    int value = REMAP_TO_RANGE(val->val.u8, MATTER_HUE, STANDARD_HUE);
    return led_driver_set_hue(handle, value);
}

static esp_err_t app_driver_light_set_saturation(led_driver_handle_t handle, const esp_matter_attr_val_t *val)
{
    int value = REMAP_TO_RANGE(val->val.u8, MATTER_SATURATION, STANDARD_SATURATION);
    return led_driver_set_saturation(handle, value);
}

static esp_err_t app_driver_light_set_temperature(led_driver_handle_t handle, const esp_matter_attr_val_t *val)
{
    uint32_t value = REMAP_TO_RANGE_INVERSE(val->val.u16, STANDARD_TEMPERATURE_FACTOR);
    return led_driver_set_temperature(handle, value);
}

static esp_err_t app_driver_light_set_xy(led_driver_handle_t handle, uint16_t x, uint16_t y)
{
    return led_driver_set_xy(handle, x, y);
}

static esp_err_t app_driver_light_apply_color_mode(led_driver_handle_t handle, uint8_t color_mode)
{
    esp_err_t err = ESP_OK;
    esp_matter_attr_val_t val = {};

    switch ((ColorControl::ColorMode)color_mode) {
    case ColorControl::ColorMode::kCurrentHueAndCurrentSaturation: {
        err = attribute::get_val(light_endpoint_id, ColorControl::Id, CurrentHue::Id, &val);
        if (err != ESP_OK) {
            return err;
        }
        err |= app_driver_light_set_hue(handle, &val);

        val = {};
        err |= attribute::get_val(light_endpoint_id, ColorControl::Id, CurrentSaturation::Id, &val);
        if (err != ESP_OK) {
            return err;
        }
        err |= app_driver_light_set_saturation(handle, &val);
        return err;
    }
    case ColorControl::ColorMode::kColorTemperature: {
        err = attribute::get_val(light_endpoint_id, ColorControl::Id, ColorTemperatureMireds::Id, &val);
        if (err != ESP_OK) {
            return err;
        }
        return app_driver_light_set_temperature(handle, &val);
    }
    case ColorControl::ColorMode::kCurrentXAndCurrentY: {
        err = attribute::get_val(light_endpoint_id, ColorControl::Id, CurrentX::Id, &val);
        if (err != ESP_OK) {
            return err;
        }
        current_x = val.val.u16;

        val = {};
        err = attribute::get_val(light_endpoint_id, ColorControl::Id, CurrentY::Id, &val);
        if (err != ESP_OK) {
            return err;
        }
        current_y = val.val.u16;
        return app_driver_light_set_xy(handle, current_x, current_y);
    }
    default: {
        ESP_LOGE(TAG, "Color mode %u is not supported", color_mode);
        return ESP_ERR_NOT_SUPPORTED;
    }
    }
}

static void app_driver_button_toggle_cb(void *arg, void *data)
{
    ESP_LOGI(TAG, "Toggle button pressed");
    uint16_t endpoint_id = light_endpoint_id;
    uint32_t cluster_id = OnOff::Id;
    uint32_t attribute_id = OnOff::Attributes::OnOff::Id;

    attribute_t *attribute = attribute::get(endpoint_id, cluster_id, attribute_id);

    esp_matter_attr_val_t val = {};
    if (attribute::get_val(attribute, &val) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get OnOff attribute value");
        return;
    }
    val.val.b = !val.val.b;
    attribute::update(endpoint_id, cluster_id, attribute_id, &val);
}

esp_err_t app_driver_attribute_update(app_driver_handle_t driver_handle, uint16_t endpoint_id, uint32_t cluster_id,
                                      uint32_t attribute_id, const esp_matter_attr_val_t *val)
{
    esp_err_t err = ESP_OK;
    if (!val) {
        ESP_LOGE(TAG, "val cannot be NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (endpoint_id == light_endpoint_id) {
        led_driver_handle_t handle = (led_driver_handle_t)driver_handle;
        if (cluster_id == OnOff::Id) {
            if (attribute_id == OnOff::Attributes::OnOff::Id) {
                err = app_driver_light_set_power(handle, val);
            }
        } else if (cluster_id == LevelControl::Id) {
            if (attribute_id == LevelControl::Attributes::CurrentLevel::Id) {
                err = app_driver_light_set_brightness(handle, val);
            }
        } else if (cluster_id == ColorControl::Id) {
            // Reapply cached color attributes because a mode switch may not change
            // their values.
            if (attribute_id == ColorControl::Attributes::ColorMode::Id) {
                err = app_driver_light_apply_color_mode(handle, val->val.u8);
            } else if (attribute_id == ColorControl::Attributes::CurrentHue::Id) {
                err = app_driver_light_set_hue(handle, val);
            } else if (attribute_id == ColorControl::Attributes::CurrentSaturation::Id) {
                err = app_driver_light_set_saturation(handle, val);
            } else if (attribute_id == ColorControl::Attributes::ColorTemperatureMireds::Id) {
                err = app_driver_light_set_temperature(handle, val);
            } else if (attribute_id == ColorControl::Attributes::CurrentX::Id) {
                current_x = val->val.u16;
                err = app_driver_light_set_xy(handle, current_x, current_y);
            } else if (attribute_id == ColorControl::Attributes::CurrentY::Id) {
                current_y = val->val.u16;
                err = app_driver_light_set_xy(handle, current_x, current_y);
            }
        }
    }
    return err;
}

esp_err_t app_driver_light_set_defaults(uint16_t endpoint_id)
{
    esp_err_t err = ESP_OK;
    void *priv_data = endpoint::get_priv_data(endpoint_id);
    led_driver_handle_t handle = (led_driver_handle_t)priv_data;
    esp_matter_attr_val_t val = {};

    /* Setting brightness */
    attribute_t *attribute = attribute::get(endpoint_id, LevelControl::Id, LevelControl::Attributes::CurrentLevel::Id);
    ESP_RETURN_ON_ERROR(attribute::get_val(attribute, &val), TAG, "Failed to get CurrentLevel");
    err |= app_driver_light_set_brightness(handle, &val);

    /* Setting color */
    attribute = attribute::get(endpoint_id, ColorControl::Id, ColorControl::Attributes::ColorMode::Id);
    ESP_RETURN_ON_ERROR(attribute::get_val(attribute, &val), TAG, "Failed to get ColorMode");
    err |= app_driver_light_apply_color_mode(handle, val.val.u8);

    /* Setting power */
    attribute = attribute::get(endpoint_id, OnOff::Id, OnOff::Attributes::OnOff::Id);
    ESP_RETURN_ON_ERROR(attribute::get_val(attribute, &val), TAG, "Failed to get OnOff");
    err |= app_driver_light_set_power(handle, &val);

    return err;
}

app_driver_handle_t app_driver_light_init()
{
    lamp_init();
    return (app_driver_handle_t)1;
}

void app_driver_toggle()
{
    app_driver_button_toggle_cb(NULL, NULL);
}

// Push the colour attributes to the lamp when they changed
void app_driver_poll_colour()
{
    static uint32_t last = 0xFFFFFFFF;
    esp_matter_attr_val_t m = {}, a = {}, b = {};
    if (attribute::get_val(light_endpoint_id, ColorControl::Id, ColorMode::Id, &m) != ESP_OK) {
        return;
    }
    uint32_t key = m.val.u8;
    switch ((ColorControl::ColorMode)m.val.u8) {
    case ColorControl::ColorMode::kCurrentHueAndCurrentSaturation:
        attribute::get_val(light_endpoint_id, ColorControl::Id, CurrentHue::Id, &a);
        attribute::get_val(light_endpoint_id, ColorControl::Id, CurrentSaturation::Id, &b);
        key |= a.val.u8 << 8 | b.val.u8 << 16;
        break;
    case ColorControl::ColorMode::kColorTemperature:
        attribute::get_val(light_endpoint_id, ColorControl::Id, ColorTemperatureMireds::Id, &a);
        key |= a.val.u16 << 8;
        break;
    default:
        attribute::get_val(light_endpoint_id, ColorControl::Id, CurrentX::Id, &a);
        attribute::get_val(light_endpoint_id, ColorControl::Id, CurrentY::Id, &b);
        key ^= (uint32_t)a.val.u16 << 8 ^ (uint32_t)b.val.u16 << 16;
        break;
    }
    if (key != last) {
        last = key;
        app_driver_light_apply_color_mode(endpoint::get_priv_data(light_endpoint_id), m.val.u8);
    }
}
