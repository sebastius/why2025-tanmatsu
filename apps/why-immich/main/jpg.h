#pragma once
#include <stddef.h>
#include <stdint.h>

// A decoded picture, RGB565, in DMA-capable PSRAM. stride >= w (the decoder pads to whole 16 x 16 blocks).
typedef struct {
    uint16_t* px;
    int       w, h, stride, rows;
} picture_t;

// Decode a JPEG with the P4's JPEG engine. false on failure.
bool jpg_decode(const uint8_t* data, size_t len, picture_t* out);
void picture_free(picture_t* p);
