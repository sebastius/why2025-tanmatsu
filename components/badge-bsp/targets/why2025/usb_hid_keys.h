// SPDX-FileCopyrightText: 2026 why2025-tanmatsu contributors
// SPDX-License-Identifier: MIT
//
// Keyboard keys in USB HID reports: hid_keys_parse() finds the keyboard fields (usage page 7) in a report
// descriptor, hid_keys_read() turns a report into a bitmap of the usages that are down. For keyboards without the
// boot protocol (home-made ones on a Pico, n-key rollover). Plain C without ESP-IDF: tested on a PC
// (tools/test_usb_hid_keys.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define HID_KEYS_FIELDS 16
#define HID_KEYS_IDS    8

typedef struct {
    uint8_t  id;      // report ID, 0 = the device uses none
    bool     array;   // each element holds a usage (6-key arrays), else one bit per usage
    uint8_t  size;    // bits per element
    uint16_t count;   // elements
    uint16_t bit;     // position in the report, the ID byte included
    int32_t  usage;   // usage of element 0 (bits), or of value 0 (arrays)
} hid_keys_field_t;

typedef struct {
    uint8_t          fields;
    uint16_t         bytes;  // the longest report with keys
    bool             pad;    // the interface is a gamepad or joystick as well
    hid_keys_field_t field[HID_KEYS_FIELDS];
} hid_keys_t;

typedef struct {
    uint16_t page;
    int32_t  logical_min;
    uint32_t size, count;
    uint8_t  id;
} hid_keys_globals_t;

static inline void hid_keys_add(hid_keys_t* k, uint8_t id, bool array, uint32_t size, uint32_t count, uint32_t bit,
                                int32_t usage) {
    if (k->fields >= HID_KEYS_FIELDS || !count || !size || size > 16 || bit + size * count > 8 * 1024) return;
    k->field[k->fields++] = (hid_keys_field_t){id, array, (uint8_t)size, (uint16_t)count, (uint16_t)bit, usage};
    uint32_t bytes = (bit + size * count + 7) / 8;
    if (bytes > k->bytes) k->bytes = (uint16_t)bytes;
}

// true: the interface has keyboard keys.
static inline bool hid_keys_parse(const uint8_t* d, size_t len, hid_keys_t* k) {
    memset(k, 0, sizeof(*k));
    hid_keys_globals_t g = {0}, saved[2];
    int                depth = 0, ids = 0, listed = 0;
    struct {
        uint8_t  id;
        uint32_t bits;
    } pos[HID_KEYS_IDS] = {0};
    uint32_t usages[16], usage_min = 0;
    bool     have_min = false;
    for (size_t i = 0; i < len;) {
        uint8_t item = d[i++];
        if (item == 0xfe) {  // long item
            if (i + 2 > len) break;
            i += 2u + d[i];
            continue;
        }
        size_t n = (item & 3) == 3 ? 4 : (item & 3);
        if (i + n > len) break;
        uint32_t u = 0;
        for (size_t b = 0; b < n; b++) u |= (uint32_t)d[i + b] << (8 * b);
        int32_t s = n == 1 ? (int8_t)u : n == 2 ? (int16_t)u : (int32_t)u;
        i += n;
        uint32_t usage = n == 4 ? u : ((uint32_t)g.page << 16 | u);  // 4 bytes: with its own page
        switch (item & 0xfc) {
            case 0x04: g.page = (uint16_t)u; break;
            case 0x14: g.logical_min = s; break;
            case 0x74: g.size = u; break;
            case 0x94: g.count = u; break;
            case 0x84: g.id = (uint8_t)u; break;
            case 0xa4:  // push
                if (depth < 2) saved[depth++] = g;
                break;
            case 0xb4:  // pop
                if (depth > 0) g = saved[--depth];
                break;
            case 0x08:
                if (listed < 16) usages[listed++] = usage;
                break;
            case 0x18:
                usage_min = usage;
                have_min  = true;
                break;
            case 0x80: {  // input
                int p = 0;
                while (p < ids && pos[p].id != g.id) p++;
                if (p == ids) {
                    if (ids == HID_KEYS_IDS) return k->fields > 0;
                    pos[ids].id     = g.id;
                    pos[ids++].bits = g.id ? 8 : 0;
                }
                if (g.size > 32 || g.count > 8192) return k->fields > 0;  // nonsense
                uint32_t bit   = pos[p].bits;
                uint32_t first = have_min ? usage_min : listed ? usages[0] : 0;
                bool     keys  = (first >> 16) == 7 && !(u & 1);  // keyboard page, not constant
                if (keys && !(u & 2)) {
                    hid_keys_add(k, g.id, true, g.size, g.count, bit, (int32_t)(first & 0xffff) - g.logical_min);
                } else if (keys && have_min) {
                    hid_keys_add(k, g.id, false, g.size, g.count, bit, first & 0xffff);
                } else if (keys) {
                    for (uint32_t e = 0; e < g.count && e < (uint32_t)listed; e++) {
                        if ((usages[e] >> 16) == 7)
                            hid_keys_add(k, g.id, false, g.size, 1, bit + e * g.size, usages[e] & 0xffff);
                    }
                }
                pos[p].bits = bit + g.size * g.count;
            }
            // fall through
            case 0x90:  // output
            case 0xb0:  // feature
            case 0xa0:  // collection
                if ((item & 0xfc) == 0xa0 && u == 1 && listed &&
                    (usages[0] == 0x10004 || usages[0] == 0x10005 || usages[0] == 0x10008)) {
                    k->pad = true;  // application collection: joystick, gamepad, multi-axis controller
                }
                // fall through
            case 0xc0:  // end collection: the local items end
                listed   = 0;
                have_min = false;
                break;
            default: break;
        }
    }
    return k->fields > 0;
}

static inline uint32_t hid_keys_bits(const uint8_t* r, uint32_t bit, uint32_t size) {
    uint32_t v = 0;
    for (uint32_t b = 0; b < size; b++) v |= (uint32_t)(r[(bit + b) / 8] >> ((bit + b) % 8) & 1) << b;
    return v;
}

// The usages (0-255) that are down, as bits in `down`. A report ID only speaks for its own fields, so `down` comes in
// with the old state. false: not a report with keys, or too many keys at once (rollover); `down` is then unchanged.
static inline bool hid_keys_read(const hid_keys_t* k, const uint8_t* r, size_t len, uint8_t down[32]) {
    uint8_t now[32];
    bool    any = false;
    memcpy(now, down, sizeof(now));
    for (int pass = 0; pass < 2; pass++) {  // first clear every key this report can tell about, then set
        for (int f = 0; f < k->fields; f++) {
            const hid_keys_field_t* x = &k->field[f];
            if ((x->id && (!len || r[0] != x->id)) || (x->bit + (uint32_t)x->size * x->count + 7) / 8 > len) continue;
            any = true;
            if (x->array && pass == 0) {  // an array can name any key up to the modifiers
                memset(now, 0, 0xe0 / 8);
                continue;
            }
            for (uint32_t e = 0; e < x->count; e++) {
                uint32_t v = hid_keys_bits(r, x->bit + e * x->size, x->size);
                int32_t  u = x->usage + (int32_t)(x->array ? v : e);
                if (x->array && u >= 1 && u <= 3) return false;
                if (u < 4 || u > 255) continue;
                if (pass == 0) now[u / 8] &= (uint8_t)~(1 << (u % 8));
                else if (v) now[u / 8] |= (uint8_t)(1 << (u % 8));
            }
        }
    }
    if (any) memcpy(down, now, sizeof(now));
    return any;
}
