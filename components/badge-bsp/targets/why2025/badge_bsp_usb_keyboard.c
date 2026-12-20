// SPDX-FileCopyrightText: 2026 why2025-tanmatsu contributors
// SPDX-License-Identifier: MIT
//
// A USB keyboard on the bottom USB-C port, in every app: its keys go through the same code as the badge's own
// keys (why2025_input_key() in badge_bsp_input.c), so they make the same navigation, scancode and text events,
// with the same modifiers and Fn combinations. Keys the badge does not have (F7-F12, Home, End, Page Up/Down,
// Insert, Delete) give their scancode and, where there is one, their navigation event. The Menu key is Fn.
//
// A keyboard is read in boot protocol (8-byte reports, the same for every keyboard) when it has it. Others, like
// home-made ones on a Raspberry Pi Pico, are read by their HID report descriptor (usb_hid_keys.h). That is done by
// a USB client of the BSP's own on the BSP's USB host (badge_bsp_usb_audio.c). The USB hardware polls the keyboard;
// the CPU only runs when the keyboard reports something.
//
// Apps with their own USB keyboard code (the game ports, Theme Hospital) go first: the BSP claims a keyboard
// only 1.5 s after it is connected, and leaves it alone when an app has claimed it by then. With the BSP's host
// the app's devices are connected anew once its USB clients are registered (the replug in badge_bsp_usb_audio.c),
// so the app gets the keyboard back. A key then never arrives twice.
//
// The games' HID code takes every HID interface, but reads only boot keyboards. So the BSP keeps the others from it
// (the hid_host_install() wrapper below): the game does not see them, and the BSP reads them.
//
// Low-speed keyboards behind a hub (also a hub inside the keyboard, as in Apple's) do not enumerate with
// ESP-IDF 6.0.2 on the P4's USB: "CHECK_SHORT_DEV_DESC FAILED". Full-speed keyboards and wireless receivers work.

#include <stdlib.h>
#include <string.h>
#include "bsp/input.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"
#include "usb_hid_keys.h"

static char const TAG[] = "BSP USB keyboard";

#define MAX_KEYBOARDS 2
#define MAX_PENDING   8
#define CLAIM_DELAY_US (1500 * 1000)  // the app's own USB keyboard code goes first

esp_err_t why2025_usb_host_start(void);               // badge_bsp_usb_audio.c
void      why2025_usb_bsp_registering(bool on);       // badge_bsp_usb_audio.c
void      why2025_input_key(uint8_t code, bool pressed);                                  // badge_bsp_input.c
void      why2025_input_extra_key(uint32_t scancode, int navigation_key, bool pressed);   // badge_bsp_input.c
void      why2025_input_text(char ascii);                                                 // badge_bsp_input.c

typedef struct {
    bool                used, gone, in_flight;
    uint8_t             addr;
    usb_device_handle_t dev;
    uint8_t             iface;
    usb_transfer_t*     xfer;
    uint8_t             down[32];  // the usages that are down, one bit each
    hid_keys_t*         keys;      // where the keys are in a report (PSRAM)
} keyboard_t;

typedef struct {
    uint8_t addr;
    int64_t due;
} pending_t;

static usb_host_client_handle_t client;
static keyboard_t               keyboards[MAX_KEYBOARDS];
static pending_t                pending[MAX_PENDING];
static volatile int64_t         last_new_device;  // when a device was last found
static volatile int             new_devices;      // how many were found (hubs do not count)

// ---- From USB usage to the badge's keys ----

// HID usage (keyboard page) -> WHY2025 matrix code (WHY2025_keys_t in badge_bsp_input.c), 0 = none.
static const uint8_t usage_to_key[0x66] = {
    [0x04] = 32, [0x05] = 46, [0x06] = 44, [0x07] = 34, [0x08] = 24, [0x09] = 35, [0x0a] = 36,  // a-g
    [0x0b] = 37, [0x0c] = 29, [0x0d] = 38, [0x0e] = 39, [0x0f] = 40, [0x10] = 48, [0x11] = 47,  // h-n
    [0x12] = 30, [0x13] = 69, [0x14] = 22, [0x15] = 25, [0x16] = 33, [0x17] = 26, [0x18] = 28,  // o-u
    [0x19] = 45, [0x1a] = 23, [0x1b] = 43, [0x1c] = 27, [0x1d] = 42,                            // v-z
    [0x1e] = 12, [0x1f] = 13, [0x20] = 14, [0x21] = 15, [0x22] = 16, [0x23] = 17, [0x24] = 18,  // 1-7
    [0x25] = 19, [0x26] = 20, [0x27] = 9,                                                       // 8 9 0
    [0x28] = 59,  // Enter
    [0x29] = 1,   // Esc
    [0x2a] = 8,   // Backspace
    [0x2b] = 21,  // Tab
    [0x2c] = 66,  // Space: the middle switch of the badge's space bar
    [0x2d] = 10, [0x2e] = 60, [0x2f] = 70, [0x30] = 80, [0x31] = 64, [0x32] = 64,  // - = [ ] \ (non-US #)
    [0x33] = 57, [0x34] = 58, [0x35] = 11, [0x36] = 49, [0x37] = 50, [0x38] = 54,  // ; ' ` , . /
    [0x3a] = 4, [0x3b] = 3, [0x3c] = 2, [0x3d] = 5, [0x3e] = 6, [0x3f] = 7,       // F1-F6
    [0x4f] = 53, [0x50] = 51, [0x51] = 52, [0x52] = 55,                            // right left down up
    [0x54] = 54, [0x56] = 10, [0x58] = 59,                                         // keypad / - Enter
    [0x59] = 12, [0x5a] = 13, [0x5b] = 14, [0x5c] = 15, [0x5d] = 16, [0x5e] = 17,  // keypad 1-6
    [0x5f] = 18, [0x60] = 19, [0x61] = 20, [0x62] = 9, [0x63] = 50,                // keypad 7-9 0 .
    [0x64] = 64,  // non-US backslash
    [0x65] = 31,  // Menu (Application) key: Fn
};

// Modifier bits of a boot report -> WHY2025 matrix code
static const uint8_t modifier_key[8] = {61, 41, 63, 62, 61, 56, 68, 62};  // LCtrl LShift LAlt LGUI, R...

static void usage_event(uint8_t usage, bool pressed) {
    if (usage < sizeof(usage_to_key) && usage_to_key[usage]) {
        why2025_input_key(usage_to_key[usage], pressed);
        return;
    }
    switch (usage) {
        case 0x40: why2025_input_extra_key(BSP_INPUT_SCANCODE_F7, BSP_INPUT_NAVIGATION_KEY_F7, pressed); break;
        case 0x41: why2025_input_extra_key(BSP_INPUT_SCANCODE_F8, BSP_INPUT_NAVIGATION_KEY_F8, pressed); break;
        case 0x42: why2025_input_extra_key(BSP_INPUT_SCANCODE_F9, BSP_INPUT_NAVIGATION_KEY_F9, pressed); break;
        case 0x43: why2025_input_extra_key(BSP_INPUT_SCANCODE_F10, BSP_INPUT_NAVIGATION_KEY_F10, pressed); break;
        case 0x44: why2025_input_extra_key(BSP_INPUT_SCANCODE_F11, BSP_INPUT_NAVIGATION_KEY_F11, pressed); break;
        case 0x45: why2025_input_extra_key(BSP_INPUT_SCANCODE_F12, BSP_INPUT_NAVIGATION_KEY_F12, pressed); break;
        case 0x49: why2025_input_extra_key(BSP_INPUT_SCANCODE_ESCAPED_GREY_INSERT, 0, pressed); break;
        case 0x4a:
            why2025_input_extra_key(BSP_INPUT_SCANCODE_ESCAPED_GREY_HOME, BSP_INPUT_NAVIGATION_KEY_HOME, pressed);
            break;
        case 0x4b:
            why2025_input_extra_key(BSP_INPUT_SCANCODE_ESCAPED_GREY_PGUP, BSP_INPUT_NAVIGATION_KEY_PGUP, pressed);
            break;
        case 0x4c: why2025_input_extra_key(BSP_INPUT_SCANCODE_ESCAPED_GREY_DEL, 0, pressed); break;
        case 0x4d:
            why2025_input_extra_key(BSP_INPUT_SCANCODE_ESCAPED_GREY_END, BSP_INPUT_NAVIGATION_KEY_END, pressed);
            break;
        case 0x4e:
            why2025_input_extra_key(BSP_INPUT_SCANCODE_ESCAPED_GREY_PGDN, BSP_INPUT_NAVIGATION_KEY_PGDN, pressed);
            break;
        case 0x55:  // keypad *
            why2025_input_extra_key(BSP_INPUT_SCANCODE_KPASTERISK, 0, pressed);
            if (pressed) why2025_input_text('*');
            break;
        case 0x57:  // keypad +
            why2025_input_extra_key(BSP_INPUT_SCANCODE_KPPLUS, 0, pressed);
            if (pressed) why2025_input_text('+');
            break;
        default: break;  // Caps Lock, Print Screen, ...: nothing on the badge
    }
}

// What a boot keyboard sends: modifiers, a reserved byte, 6 keys
static const hid_keys_t boot_keys = {
    .fields = 2,
    .bytes  = 8,
    .field  = {{.size = 1, .count = 8, .bit = 0, .usage = 0xe0}, {.array = true, .size = 8, .count = 6, .bit = 16}},
};

// The new set of usages that are down: releases first, then presses; modifiers (0xe0-0xe7) go down before the keys.
static void handle_keys(keyboard_t* kb, const uint8_t now[32]) {
    for (int u = 4; u < 256; u++) {
        int byte = u / 8, bit = 1 << (u % 8);
        if (!(kb->down[byte] & bit) || (now[byte] & bit)) continue;
        if (u >= 0xe0 && u <= 0xe7) why2025_input_key(modifier_key[u - 0xe0], false);
        else usage_event((uint8_t)u, false);
    }
    for (int i = 0; i < 256; i++) {
        int u = (i + 0xe0) & 0xff;  // the modifiers first
        int byte = u / 8, bit = 1 << (u % 8);
        if (u < 4 || (kb->down[byte] & bit) || !(now[byte] & bit)) continue;
        if (u >= 0xe0 && u <= 0xe7) why2025_input_key(modifier_key[u - 0xe0], true);
        else usage_event((uint8_t)u, true);
    }
    memcpy(kb->down, now, sizeof(kb->down));
}

// ---- The USB client ----

static void release_all(keyboard_t* kb) {
    static const uint8_t none[32] = {0};
    handle_keys(kb, none);
}

static void close_keyboard(keyboard_t* kb) {
    release_all(kb);  // no key stays down when the keyboard goes
    usb_host_interface_release(client, kb->dev, kb->iface);
    usb_host_transfer_free(kb->xfer);
    usb_host_device_close(client, kb->dev);
    free(kb->keys);
    memset(kb, 0, sizeof(*kb));
    ESP_LOGI(TAG, "keyboard gone");
}

// Runs in keyboard_task (usb_host_client_handle_events), like client_cb.
static void report_cb(usb_transfer_t* xfer) {
    keyboard_t* kb = xfer->context;
    kb->in_flight  = false;
    if (kb->gone) return;  // keyboard_task closes it
    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        uint8_t now[32];
        memcpy(now, kb->down, sizeof(now));
        if (hid_keys_read(kb->keys ? kb->keys : &boot_keys, xfer->data_buffer, xfer->actual_num_bytes, now)) {
            handle_keys(kb, now);
        }
    }
    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED || xfer->status == USB_TRANSFER_STATUS_TIMED_OUT) {
        if (usb_host_transfer_submit(xfer) == ESP_OK) kb->in_flight = true;
    }
}

static volatile bool ctrl_done;

static void ctrl_cb(usb_transfer_t* xfer) {
    (void)xfer;
    ctrl_done = true;
}

// A class request without data (SET_PROTOCOL, SET_IDLE) to the keyboard's interface; waits for it.
static void class_request(usb_device_handle_t dev, uint8_t request, uint16_t value, uint16_t iface) {
    usb_transfer_t* t = NULL;
    if (usb_host_transfer_alloc(sizeof(usb_setup_packet_t), 0, &t) != ESP_OK) return;
    usb_setup_packet_t* setup = (usb_setup_packet_t*)t->data_buffer;
    setup->bmRequestType      = USB_BM_REQUEST_TYPE_DIR_OUT | USB_BM_REQUEST_TYPE_TYPE_CLASS |
                           USB_BM_REQUEST_TYPE_RECIP_INTERFACE;
    setup->bRequest     = request;
    setup->wValue       = value;
    setup->wIndex       = iface;
    setup->wLength      = 0;
    t->device_handle    = dev;
    t->bEndpointAddress = 0;
    t->callback         = ctrl_cb;
    t->num_bytes        = sizeof(usb_setup_packet_t);
    ctrl_done           = false;
    if (usb_host_transfer_submit_control(client, t) == ESP_OK) {
        for (int i = 0; i < 50 && !ctrl_done; i++) usb_host_client_handle_events(client, pdMS_TO_TICKS(10));
    }
    if (ctrl_done) usb_host_transfer_free(t);  // else it may still complete later: leave it (a few bytes)
}

// Where the keys are in the reports of a HID interface without the boot protocol, from its report descriptor (PSRAM;
// free() it). NULL: it has no keys.
static hid_keys_t* read_report_descriptor(usb_device_handle_t dev, const usb_intf_desc_t* intf, size_t left) {
    // The HID descriptor (type 0x21) right after the interface has the report descriptor's length
    const uint8_t* d   = (const uint8_t*)intf;
    size_t         len = 0;
    for (size_t i = d[0]; i + 9 <= left && d[i] >= 2 && d[i + 1] != USB_B_DESCRIPTOR_TYPE_INTERFACE; i += d[i]) {
        if (d[i + 1] == 0x21 && d[i] >= 9) {
            len = d[i + 7] | d[i + 8] << 8;
            break;
        }
    }
    usb_transfer_t* t = NULL;
    if (!len || len > 2048) return NULL;
    size_t mps   = 64;  // an IN transfer asks for whole packets
    size_t bytes = sizeof(usb_setup_packet_t) + (len + mps - 1) / mps * mps;
    if (usb_host_transfer_alloc(bytes, 0, &t) != ESP_OK) return NULL;
    usb_setup_packet_t* setup = (usb_setup_packet_t*)t->data_buffer;
    setup->bmRequestType =
        USB_BM_REQUEST_TYPE_DIR_IN | USB_BM_REQUEST_TYPE_TYPE_STANDARD | USB_BM_REQUEST_TYPE_RECIP_INTERFACE;
    setup->bRequest     = USB_B_REQUEST_GET_DESCRIPTOR;
    setup->wValue       = 0x2200;
    setup->wIndex       = intf->bInterfaceNumber;
    setup->wLength      = len;
    t->device_handle    = dev;
    t->bEndpointAddress = 0;
    t->callback         = ctrl_cb;
    t->num_bytes        = bytes;
    ctrl_done           = false;
    esp_err_t res       = usb_host_transfer_submit_control(client, t);
    for (int i = 0; res == ESP_OK && i < 50 && !ctrl_done; i++) usb_host_client_handle_events(client, pdMS_TO_TICKS(10));
    if (res == ESP_OK && !ctrl_done) return NULL;  // it may still complete later: leave the transfer
    hid_keys_t* keys = NULL;
    if (res == ESP_OK && t->status == USB_TRANSFER_STATUS_COMPLETED && t->actual_num_bytes > (int)sizeof(*setup)) {
        keys = heap_caps_malloc(sizeof(*keys), MALLOC_CAP_SPIRAM);
        if (keys && !hid_keys_parse(t->data_buffer + sizeof(*setup), t->actual_num_bytes - sizeof(*setup), keys)) {
            free(keys);
            keys = NULL;
        }
    } else {
        ESP_LOGW(TAG, "no report descriptor from interface %u: %s, status %d", intf->bInterfaceNumber,
                 esp_err_to_name(res), t->status);
    }
    usb_host_transfer_free(t);
    return keys;
}

// What a device is that the BSP does not take as a keyboard, for the log: it enumerated, but no key will come.
static void log_skipped(usb_device_handle_t dev, uint8_t addr, const usb_config_desc_t* cfg) {
    const usb_device_desc_t* desc = NULL;
    usb_device_info_t        info = {0};
    usb_host_get_device_descriptor(dev, &desc);
    usb_host_device_info(dev, &info);
    ESP_LOGI(TAG, "USB device %u (%04x:%04x, class %u, %s speed) has no keyboard:", addr,
             desc ? desc->idVendor : 0, desc ? desc->idProduct : 0, desc ? desc->bDeviceClass : 0,
             info.speed == USB_SPEED_LOW ? "low" : info.speed == USB_SPEED_FULL ? "full" : "high");
    int                        offset = 0;
    const usb_standard_desc_t* d      = (const usb_standard_desc_t*)cfg;
    while ((d = usb_parse_next_descriptor_of_type(d, cfg->wTotalLength, USB_B_DESCRIPTOR_TYPE_INTERFACE, &offset))) {
        const usb_intf_desc_t* i = (const usb_intf_desc_t*)d;
        ESP_LOGI(TAG, "  interface %u.%u: class %u/%u/%u, %u endpoints", i->bInterfaceNumber, i->bAlternateSetting,
                 i->bInterfaceClass, i->bInterfaceSubClass, i->bInterfaceProtocol, i->bNumEndpoints);
    }
}

// Claim the interface and start reading it. `keys` (NULL: boot protocol) is the keyboard's on success.
static bool claim(keyboard_t* kb, usb_device_handle_t dev, uint8_t addr, const usb_intf_desc_t* intf,
                  const usb_ep_desc_t* ep, hid_keys_t* keys) {
    if (usb_host_interface_claim(client, dev, intf->bInterfaceNumber, intf->bAlternateSetting) != ESP_OK) {
        ESP_LOGI(TAG, "keyboard on USB device %u: the app reads it itself", addr);
        return false;
    }
    if (!keys) class_request(dev, 0x0b, 0, intf->bInterfaceNumber);  // SET_PROTOCOL: boot
    class_request(dev, 0x0a, 0, intf->bInterfaceNumber);             // SET_IDLE: report only changes
    size_t mps   = USB_EP_DESC_GET_MPS(ep);
    size_t bytes = keys ? keys->bytes : 8;
    if (mps) bytes = (bytes + mps - 1) / mps * mps;  // an IN transfer asks for whole packets
    if (!mps || usb_host_transfer_alloc(bytes, 0, &kb->xfer) != ESP_OK) {
        usb_host_interface_release(client, dev, intf->bInterfaceNumber);
        return false;
    }
    kb->used                   = true;
    kb->addr                   = addr;
    kb->dev                    = dev;
    kb->iface                  = intf->bInterfaceNumber;
    kb->keys                   = keys;
    kb->xfer->device_handle    = dev;
    kb->xfer->bEndpointAddress = ep->bEndpointAddress;
    kb->xfer->callback         = report_cb;
    kb->xfer->context          = kb;
    kb->xfer->num_bytes        = bytes;
    if (usb_host_transfer_submit(kb->xfer) == ESP_OK) kb->in_flight = true;
    const usb_device_desc_t* desc = NULL;
    usb_host_get_device_descriptor(dev, &desc);
    ESP_LOGI(TAG, "keyboard on USB device %u (%04x:%04x, interface %u, %s protocol)", addr, desc ? desc->idVendor : 0,
             desc ? desc->idProduct : 0, intf->bInterfaceNumber, keys ? "report" : "boot");
    return true;
}

static void try_claim(uint8_t addr) {
    keyboard_t* kb = NULL;
    for (int i = 0; i < MAX_KEYBOARDS; i++) {
        if (keyboards[i].used && keyboards[i].addr == addr) return;  // ours already
        if (!keyboards[i].used && !kb) kb = &keyboards[i];
    }
    if (!kb) return;
    usb_device_handle_t dev;
    esp_err_t           res = usb_host_device_open(client, addr, &dev);
    if (res != ESP_OK) {  // gone already
        ESP_LOGI(TAG, "USB device %u does not open: %s", addr, esp_err_to_name(res));
        return;
    }
    const usb_config_desc_t* cfg = NULL;
    if (usb_host_get_active_config_descriptor(dev, &cfg) != ESP_OK || !cfg) {
        usb_host_device_close(client, dev);
        return;
    }
    // First an interface with the boot protocol; only without one, what the report descriptors say.
    bool found = false;
    for (int pass = 0; pass < 2 && !found; pass++) {
        int                        offset = 0;
        const usb_standard_desc_t* d      = (const usb_standard_desc_t*)cfg;
        while (!found && (d = usb_parse_next_descriptor_of_type(d, cfg->wTotalLength, USB_B_DESCRIPTOR_TYPE_INTERFACE,
                                                                &offset))) {
            const usb_intf_desc_t* intf = (const usb_intf_desc_t*)d;
            bool                   boot = intf->bInterfaceSubClass == 1 && intf->bInterfaceProtocol == 1;
            if (intf->bInterfaceClass != USB_CLASS_HID || boot != (pass == 0)) continue;
            const usb_ep_desc_t* ep = NULL;
            for (int e = 0; e < intf->bNumEndpoints; e++) {
                int                  ep_offset = offset;
                const usb_ep_desc_t* c = usb_parse_endpoint_descriptor_by_index(intf, e, cfg->wTotalLength, &ep_offset);
                if (c && USB_EP_DESC_GET_XFERTYPE(c) == USB_TRANSFER_TYPE_INTR && USB_EP_DESC_GET_EP_DIR(c)) ep = c;
            }
            if (!ep) continue;
            hid_keys_t* keys = NULL;
            if (!boot && !(keys = read_report_descriptor(dev, intf, cfg->wTotalLength - offset))) continue;
            found = true;
            if (claim(kb, dev, addr, intf, ep, keys)) return;
            free(keys);
        }
    }
    if (!found) log_skipped(dev, addr, cfg);
    usb_host_device_close(client, dev);
}

static void add_pending(uint8_t addr) {
    for (int i = 0; i < MAX_PENDING; i++) {
        if (pending[i].addr == addr) return;
    }
    for (int i = 0; i < MAX_PENDING; i++) {
        if (!pending[i].addr) {
            pending[i].addr = addr;
            pending[i].due  = esp_timer_get_time() + CLAIM_DELAY_US;
            return;
        }
    }
}

static void client_cb(const usb_host_client_event_msg_t* msg, void* arg) {
    (void)arg;
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        last_new_device = esp_timer_get_time();
        new_devices++;
        add_pending(msg->new_dev.address);
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        for (int i = 0; i < MAX_KEYBOARDS; i++) {
            if (keyboards[i].used && keyboards[i].dev == msg->dev_gone.dev_hdl) keyboards[i].gone = true;
        }
    }
}

// ---- Keyboards that the app's HID driver would take and not understand ----

// From espressif/usb_host_hid 1.2.1 (usb/hid_host.h): only apps with USB input have that component, so the BSP
// cannot include it.
typedef struct hid_interface* hid_host_device_handle_t;
typedef void (*hid_host_driver_event_cb_t)(hid_host_device_handle_t handle, int event, void* arg);
typedef struct {
    bool                       create_background_task;
    size_t                     task_priority;
    size_t                     stack_size;
    BaseType_t                 core_id;
    hid_host_driver_event_cb_t callback;
    void*                      callback_arg;
} hid_host_driver_config_t;
typedef struct {
    uint8_t addr, iface_num, sub_class, proto;
} hid_host_dev_params_t;
#define HID_HOST_DRIVER_EVENT_CONNECTED 0

esp_err_t __real_hid_host_install(const hid_host_driver_config_t* config) __attribute__((weak));
esp_err_t hid_host_device_get_params(hid_host_device_handle_t handle, hid_host_dev_params_t* params)
    __attribute__((weak));

typedef struct {
    hid_host_device_handle_t handle;
    hid_host_dev_params_t    params;
} app_hid_t;

static QueueHandle_t              app_hid_queue;  // interfaces without boot protocol, for keyboard_task to look at
static hid_host_driver_event_cb_t app_hid_cb;
static void*                      app_hid_arg;

// The app's HID driver found an interface. Runs in that driver's task; keyboard_task reads the report descriptor.
static void app_hid_filter(hid_host_device_handle_t handle, int event, void* arg) {
    (void)arg;
    app_hid_t h = {.handle = handle};
    if (event == HID_HOST_DRIVER_EVENT_CONNECTED && hid_host_device_get_params(handle, &h.params) == ESP_OK &&
        !(h.params.sub_class == 1 && h.params.proto != 0) && xQueueSend(app_hid_queue, &h, 0) == pdTRUE) {
        usb_host_client_unblock(client);
        return;
    }
    app_hid_cb(handle, event, app_hid_arg);
}

// Does the interface have keys (and is it no gamepad)?
static bool is_plain_keyboard(uint8_t addr, uint8_t iface) {
    usb_device_handle_t dev;
    if (usb_host_device_open(client, addr, &dev) != ESP_OK) return false;
    bool                     keyboard = false;
    const usb_config_desc_t* cfg      = NULL;
    int                      offset   = 0;
    if (usb_host_get_active_config_descriptor(dev, &cfg) == ESP_OK && cfg) {
        const usb_intf_desc_t* intf = usb_parse_interface_descriptor(cfg, iface, 0, &offset);
        hid_keys_t*            keys = intf ? read_report_descriptor(dev, intf, cfg->wTotalLength - offset) : NULL;
        keyboard                    = keys && !keys->pad;
        free(keys);
    }
    usb_host_device_close(client, dev);
    return keyboard;
}

// Everything that is no keyboard goes on to the app; a keyboard stays for try_claim().
static void sort_app_hid(void) {
    app_hid_t h;
    while (app_hid_queue && xQueueReceive(app_hid_queue, &h, 0) == pdTRUE) {
        if (is_plain_keyboard(h.params.addr, h.params.iface_num)) {
            ESP_LOGI(TAG, "USB device %u, interface %u: a keyboard that the BSP reads for the app", h.params.addr,
                     h.params.iface_num);
            continue;
        }
        hid_host_dev_params_t now;  // still there?
        if (hid_host_device_get_params(h.handle, &now) == ESP_OK) {
            app_hid_cb(h.handle, HID_HOST_DRIVER_EVENT_CONNECTED, app_hid_arg);
        }
    }
}

esp_err_t __wrap_hid_host_install(const hid_host_driver_config_t* config) {
    if (!config || !config->callback || !client) return __real_hid_host_install(config);
    if (!app_hid_queue) app_hid_queue = xQueueCreate(8, sizeof(app_hid_t));
    if (!app_hid_queue) return __real_hid_host_install(config);
    hid_host_driver_config_t mine = *config;
    app_hid_cb                    = config->callback;
    app_hid_arg                   = config->callback_arg;
    mine.callback                 = app_hid_filter;
    mine.callback_arg             = NULL;
    return __real_hid_host_install(&mine);
}

static void keyboard_task(void* arg) {
    (void)arg;
    // Devices that were there before the client: as if they were just connected.
    uint8_t addrs[16];
    int     count = 0;
    if (usb_host_device_addr_list_fill(sizeof(addrs), addrs, &count) == ESP_OK) {
        for (int i = 0; i < count; i++) add_pending(addrs[i]);
    }
    for (;;) {
        usb_host_client_handle_events(client, pdMS_TO_TICKS(250));
        // A keyboard that went: closed once its transfer is back (the stack returns it as NO_DEVICE).
        for (int i = 0; i < MAX_KEYBOARDS; i++) {
            if (keyboards[i].used && keyboards[i].gone && !keyboards[i].in_flight) close_keyboard(&keyboards[i]);
        }
        int64_t now = esp_timer_get_time();
        // Not while other devices are still being found.
        if (now - last_new_device < CLAIM_DELAY_US) continue;
        sort_app_hid();
        for (int i = 0; i < MAX_PENDING; i++) {
            if (pending[i].addr && now >= pending[i].due) {
                uint8_t addr    = pending[i].addr;
                pending[i].addr = 0;
                try_claim(addr);
            }
        }
    }
}

// For badge_bsp_usb_audio.c: the devices that enumerated completely, and when the last one did
int why2025_usb_new_devices(void) {
    return new_devices;
}

int64_t why2025_usb_last_new_device(void) {
    return last_new_device;
}

esp_err_t why2025_usb_keyboard_start(void) {
    esp_err_t res = why2025_usb_host_start();
    if (res != ESP_OK) return res;
    const usb_host_client_config_t config = {
        .is_synchronous = false, .max_num_event_msg = 8, .async = {.client_event_callback = client_cb}};
    why2025_usb_bsp_registering(true);
    res = usb_host_client_register(&config, &client);
    why2025_usb_bsp_registering(false);
    if (res != ESP_OK) return res;
    if (xTaskCreate(keyboard_task, "bsp-usbkbd", 3072, NULL, 5, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    return ESP_OK;
}
