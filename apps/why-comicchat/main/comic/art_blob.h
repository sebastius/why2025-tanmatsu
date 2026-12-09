#pragma once
// The art's byte arrays, loaded from art.bin (see tools/split_art.py).
#include <stdint.h>
#include "esp_attr.h"

extern const uint32_t ART_BLOB_SIZE, ART_BLOB_CRC;
extern uint8_t ART_BLOB[];

// Load art.bin from the app's directory on the SD card or /int. On failure, returns
// false with a message in err; *missing tells whether there was no art.bin at all.
bool artBlobLoad(char *err, int errLen, bool *missing);

// Fetch this version's art.bin from the web flasher's site (ART_URL) into ART_BLOB and keep
// a copy (on the SD card if there is one, else /int). progress: 0..100.
bool artBlobDownload(void (*progress)(int percent), char *err, int errLen);

// Where art.bin of this version is published (%08x: ART_BLOB_CRC)
#define ART_URL "https://sebastius.github.io/why2025-tanmatsu/firmware/comicchat/art-%08x.bin"
