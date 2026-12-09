#pragma once
// Flashing another badge through this badge's main USB-C port (USB host) and the other badge's
// side port (CH340 on its P4's UART0, with DTR/RTS auto-reset), with esp-serial-flasher.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "fw.h"

typedef enum { FL_P4, FL_C6 } fl_chip_t;

// One region to write: a file of the manifest (read from the SD card) or data in memory.
typedef struct {
    uint32_t         address;
    const fw_file_t* file;
    const uint8_t*   data;
    uint32_t         size;
    const char*      label;
} fl_item_t;

// Progress of the running step: state text, and how far (0..1, or < 0 for no bar).
typedef void (*fl_status_t)(const char* state, float frac);
// For writes that depend on what is on the other badge: called once connected, with a way to read its flash.
typedef bool (*fl_read_t)(uint32_t address, uint8_t* buf, uint32_t len);
typedef int (*fl_plan_t)(fl_read_t read, fl_item_t* items, int max, char* err, size_t err_len);

bool fl_usb_start(void);  // the main port to the P4's USB host
void fl_usb_stop(void);   // before leaving the app
bool fl_connected(void);  // a CH340 is plugged in (the other badge's side port)
uint32_t fl_last_baud(void);

// One session: connect (reset into the loader, or not for the C6 behind the helper), write the items that
// differ (MD5 check first), then restart the other badge (reset_after). On write errors at a high baud rate
// the session is tried again slower. plan (may be NULL) adds items after connecting.
bool fl_session(fl_chip_t chip, bool reset_into_loader, bool reset_after, const fl_item_t* items, int n,
                fl_plan_t plan, fl_status_t status, char* err, size_t err_len);

// The port on this device that becomes the USB host, for the instructions on screen
#include "device.h"
#if CC_TANMATSU
#define FL_HERE "the USB host port of this Tanmatsu"
#else
#define FL_HERE "the bottom port of this badge"
#endif
