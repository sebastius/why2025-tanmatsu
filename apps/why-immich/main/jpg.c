// JPEG decoding with the ESP32-P4's hardware decoder, to RGB565 for the PPA and the canvas
#include "jpg.h"
#include <stdlib.h>
#include <string.h>
#include "driver/jpeg_decode.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char*           TAG = "jpg";
static jpeg_decoder_handle_t engine;
static SemaphoreHandle_t     mx;

bool jpg_decode(const uint8_t* data, size_t len, picture_t* out) {
    memset(out, 0, sizeof(*out));
    if (!mx) mx = xSemaphoreCreateMutex();
    xSemaphoreTake(mx, portMAX_DELAY);
    bool ok = false;
    if (!engine) {
        jpeg_decode_engine_cfg_t cfg = {.timeout_ms = 500};
        if (jpeg_new_decoder_engine(&cfg, &engine) != ESP_OK) engine = NULL;
    }
    jpeg_decode_picture_info_t info;
    // the engine takes only sizes divisible by 8 (Immich's 250 x 250 faces go to the software decoder in pic.c)
    if (engine && jpeg_decoder_get_info(data, len, &info) == ESP_OK && info.width && info.height &&
        info.width % 8 == 0 && info.height % 8 == 0) {
        int    sw = (info.width + 15) & ~15, sh = (info.height + 15) & ~15;
        size_t size = (size_t)sw * sh * 2, got = 0;
        // the input must be in a DMA-capable, cache-aligned buffer too
        jpeg_decode_memory_alloc_cfg_t in_cfg = {.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER};
        jpeg_decode_memory_alloc_cfg_t out_cfg = {.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER};
        size_t   in_size = 0;
        uint8_t* in      = jpeg_alloc_decoder_mem(len, &in_cfg, &in_size);
        uint16_t* px     = jpeg_alloc_decoder_mem(size, &out_cfg, &got);
        if (in && px) {
            memcpy(in, data, len);
            jpeg_decode_cfg_t dc = {.output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
                                    .rgb_order     = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
                                    .conv_std      = JPEG_YUV_RGB_CONV_STD_BT601};
            uint32_t n = 0;
            if (jpeg_decoder_process(engine, &dc, in, len, (uint8_t*)px, got, &n) == ESP_OK) {
                out->px     = px;
                out->w      = info.width;
                out->h      = info.height;
                out->stride = sw;
                out->rows   = sh;
                ok          = true;
                px          = NULL;
            } else {
                ESP_LOGW(TAG, "decode failed (%ux%u)", (unsigned)info.width, (unsigned)info.height);
            }
        }
        free(in);
        free(px);
    }
    xSemaphoreGive(mx);
    return ok;
}

void picture_free(picture_t* p) {
    free(p->px);
    memset(p, 0, sizeof(*p));
}
