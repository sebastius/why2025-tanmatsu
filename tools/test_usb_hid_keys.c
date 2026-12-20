// Test of components/badge-bsp/targets/why2025/usb_hid_keys.h on a PC:
//   cc -Wall -Wextra -fsanitize=address,undefined -o /tmp/t tools/test_usb_hid_keys.c && /tmp/t
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../components/badge-bsp/targets/why2025/usb_hid_keys.h"

#define DOWN(d, u) ((d)[(u) / 8] >> ((u) % 8) & 1)
static int count(const uint8_t* d) {
    int n = 0;
    for (int i = 0; i < 256; i++) n += DOWN(d, i);
    return n;
}

// The HID specification's boot keyboard (modifiers, reserved, LEDs out, 6-key array)
#define KBD(...) 0x05, 1, 0x09, 6, 0xa1, 1, __VA_ARGS__ 0x05, 7, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0, 0x25, 1, 0x75, 1, \
    0x95, 8, 0x81, 2, 0x95, 1, 0x75, 8, 0x81, 1, 0x95, 5, 0x75, 1, 0x05, 8, 0x19, 1, 0x29, 5, 0x91, 2, 0x95, 1, 0x75, \
    3, 0x91, 1, 0x95, 6, 0x75, 8, 0x15, 0, 0x26, 0xff, 0, 0x05, 7, 0x19, 0, 0x2a, 0xff, 0, 0x81, 0, 0xc0
static const uint8_t plain[] = {KBD()};
static const uint8_t mouse[] = {0x05, 1, 9, 2, 0xa1, 1, 9, 1, 0xa1, 0, 5, 9, 0x19, 1, 0x29, 3, 0x15, 0, 0x25, 1, 0x95, 3,
    0x75, 1, 0x81, 2, 0x95, 1, 0x75, 5, 0x81, 1, 5, 1, 9, 0x30, 9, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 8, 0x95, 2, 0x81,
    6, 0xc0, 0xc0};
// Keyboard with report ID 1, consumer keys with ID 3
static const uint8_t with_id[] = {KBD(0x85, 1,), 5, 0x0c, 9, 1, 0xa1, 1, 0x85, 3, 0x15, 0, 0x26, 0xff, 3, 0x19, 0, 0x2a,
    0xff, 3, 0x75, 16, 0x95, 1, 0x81, 0, 0xc0};
// n-key rollover: modifiers, then a bit for every usage 0-0x77
static const uint8_t nkro[] = {5, 1, 9, 6, 0xa1, 1, 0x85, 2, 5, 7, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0, 0x25, 1, 0x75, 1,
    0x95, 8, 0x81, 2, 0x19, 0, 0x29, 0x77, 0x95, 0x78, 0x81, 2, 0xc0};

int main(void) {
    hid_keys_t k;
    uint8_t    d[32] = {0};
    assert(hid_keys_parse(plain, sizeof(plain), &k) && k.bytes == 8);
    assert(hid_keys_read(&k, (uint8_t[]){2, 0, 4, 5, 0, 0, 0, 0}, 8, d));
    assert(DOWN(d, 0xe1) && DOWN(d, 4) && DOWN(d, 5) && count(d) == 3);
    assert(!hid_keys_read(&k, (uint8_t[]){2, 0, 1, 1, 1, 1, 1, 1}, 8, d) && count(d) == 3);  // rollover
    assert(!hid_keys_read(&k, (uint8_t[]){0, 0}, 0, d));
    assert(hid_keys_read(&k, (uint8_t[]){0, 0, 5, 0, 0, 0, 0, 0}, 8, d) && DOWN(d, 5) && count(d) == 1);

    assert(!k.pad && !hid_keys_parse(mouse, sizeof(mouse), &k) && !k.pad);
    // A gamepad with a keyboard in the same interface
    uint8_t both[sizeof(plain) + 15] = {5, 1, 9, 5, 0xa1, 1, 5, 9, 0x75, 8, 0x95, 1, 0x81, 2, 0xc0};
    memcpy(both + 15, plain, sizeof(plain));
    assert(hid_keys_parse(both, sizeof(both), &k) && k.pad);

    memset(d, 0, 32);
    assert(hid_keys_parse(with_id, sizeof(with_id), &k) && k.bytes == 9);
    assert(hid_keys_read(&k, (uint8_t[]){1, 1, 0, 0x28, 0, 0, 0, 0, 0}, 9, d) && DOWN(d, 0xe0) && DOWN(d, 0x28));
    assert(!hid_keys_read(&k, (uint8_t[]){3, 0xe9, 0}, 3, d) && count(d) == 2);  // volume key: no change
    assert(hid_keys_read(&k, (uint8_t[]){1, 0, 0, 0, 0, 0, 0, 0, 0}, 9, d) && count(d) == 0);

    assert(hid_keys_parse(nkro, sizeof(nkro), &k) && k.bytes == 17);
    uint8_t r[17] = {2, 0x80};
    for (int u = 4; u < 20; u++) r[2 + u / 8] |= 1 << (u % 8);
    assert(hid_keys_read(&k, r, 17, d) && count(d) == 17 && DOWN(d, 0xe7) && DOWN(d, 19));

    srand(1);  // damaged descriptors and reports: no crash, no read outside
    for (int i = 0; i < 2000000; i++) {
        size_t   n = rand() % 80, m = rand() % 65;
        uint8_t *x = malloc(n + 1), *y = malloc(m + 1);
        const uint8_t* src = i % 2 ? with_id : nkro;
        for (size_t j = 0; j < n; j++) x[j] = rand() % 12 && j < (i % 2 ? sizeof(with_id) : sizeof(nkro)) ? src[j] : rand();
        for (size_t j = 0; j < m; j++) y[j] = rand() % 4;
        x = realloc(x, n ? n : 1);
        y = realloc(y, m ? m : 1);
        if (hid_keys_parse(x, n, &k)) hid_keys_read(&k, y, m, d);
        free(x);
        free(y);
    }
    puts("ok");
}
