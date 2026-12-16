// SPDX-FileCopyrightText: 2026 why2025-tanmatsu contributors
// SPDX-License-Identifier: MIT
//
// A USB keyboard on the bottom USB-C port, in every app: its keys go through the same code as the badge's own
// keys (why2025_input_key() in badge_bsp_input.c), so they make the same navigation, scancode and text events,
// with the same modifiers and Fn combinations. Keys the badge does not have (F7-F12, Home, End, Page Up/Down,
// Insert, Delete) give their scancode and, where there is one, their navigation event. The Menu key is Fn.
//
// The keyboard is read in boot protocol (8-byte reports, the same for every keyboard), by a USB client of the
// BSP's own on the BSP's USB host (badge_bsp_usb_audio.c). The USB hardware polls the keyboard; the CPU only
// runs when a key goes down or up.
//
// Apps with their own USB keyboard code (the game ports, Theme Hospital) go first: the BSP claims a keyboard
// only 1.5 s after it is connected, and leaves it alone when an app has claimed it by then. With the BSP's host
// the app's devices are connected anew once its USB clients are registered (the replug in badge_bsp_usb_audio.c),
// so the app gets the keyboard back. A key then never arrives twice.
//
// Low-speed keyboards behind a hub (also a hub inside the keyboard, as in Apple's) do not enumerate with
// ESP-IDF 6.0.2 on the P4's USB: "CHECK_SHORT_DEV_DESC FAILED". Full-speed keyboards and wireless receivers work.

#include <string.h>
#include "bsp/input.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"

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
    uint8_t             prev[8];
} keyboard_t;

typedef struct {
    uint8_t addr;
    int64_t due;
} pending_t;

static usb_host_client_handle_t client;
static keyboard_t               keyboards[MAX_KEYBOARDS];
static pending_t                pending[MAX_PENDING];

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

static bool contains(const uint8_t* keys, uint8_t usage) {
    for (int i = 2; i < 8; i++) {
        if (keys[i] == usage) return true;
    }
    return false;
}

// One boot report: what changed since the previous one. Releases first, then presses.
static void handle_report(keyboard_t* kb, const uint8_t* r) {
    if (r[2] == 0x01) return;  // too many keys at once (rollover): keep the old state
    uint8_t changed = r[0] ^ kb->prev[0];
    for (int b = 0; b < 8; b++) {
        if ((changed & (1 << b)) && !(r[0] & (1 << b))) why2025_input_key(modifier_key[b], false);
    }
    for (int i = 2; i < 8; i++) {
        if (kb->prev[i] > 3 && !contains(r, kb->prev[i])) usage_event(kb->prev[i], false);
    }
    for (int b = 0; b < 8; b++) {
        if ((changed & (1 << b)) && (r[0] & (1 << b))) why2025_input_key(modifier_key[b], true);
    }
    for (int i = 2; i < 8; i++) {
        if (r[i] > 3 && !contains(kb->prev, r[i])) usage_event(r[i], true);
    }
    memcpy(kb->prev, r, 8);
}

// ---- The USB client ----

static void release_all(keyboard_t* kb) {
    static const uint8_t none[8] = {0};
    handle_report(kb, none);
}

static void close_keyboard(keyboard_t* kb) {
    release_all(kb);  // no key stays down when the keyboard goes
    usb_host_interface_release(client, kb->dev, kb->iface);
    usb_host_transfer_free(kb->xfer);
    usb_host_device_close(client, kb->dev);
    memset(kb, 0, sizeof(*kb));
    ESP_LOGI(TAG, "keyboard gone");
}

// Runs in keyboard_task (usb_host_client_handle_events), like client_cb.
static void report_cb(usb_transfer_t* xfer) {
    keyboard_t* kb = xfer->context;
    kb->in_flight  = false;
    if (kb->gone) return;  // keyboard_task closes it
    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED && xfer->actual_num_bytes >= 8) {
        handle_report(kb, xfer->data_buffer);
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

static void try_claim(uint8_t addr) {
    keyboard_t* kb = NULL;
    for (int i = 0; i < MAX_KEYBOARDS; i++) {
        if (keyboards[i].used && keyboards[i].addr == addr) return;  // ours already
        if (!keyboards[i].used && !kb) kb = &keyboards[i];
    }
    if (!kb) return;
    usb_device_handle_t dev;
    if (usb_host_device_open(client, addr, &dev) != ESP_OK) return;  // gone already
    const usb_config_desc_t* cfg = NULL;
    if (usb_host_get_active_config_descriptor(dev, &cfg) != ESP_OK || !cfg) {
        usb_host_device_close(client, dev);
        return;
    }
    int                        offset = 0;
    const usb_standard_desc_t* d      = (const usb_standard_desc_t*)cfg;
    while ((d = usb_parse_next_descriptor_of_type(d, cfg->wTotalLength, USB_B_DESCRIPTOR_TYPE_INTERFACE, &offset))) {
        const usb_intf_desc_t* intf = (const usb_intf_desc_t*)d;
        if (intf->bInterfaceClass != USB_CLASS_HID || intf->bInterfaceSubClass != 1 ||
            intf->bInterfaceProtocol != 1) {
            continue;  // not a boot keyboard
        }
        const usb_ep_desc_t* ep = NULL;
        for (int e = 0; e < intf->bNumEndpoints; e++) {
            int                  ep_offset = offset;
            const usb_ep_desc_t* c = usb_parse_endpoint_descriptor_by_index(intf, e, cfg->wTotalLength, &ep_offset);
            if (c && USB_EP_DESC_GET_XFERTYPE(c) == USB_TRANSFER_TYPE_INTR && USB_EP_DESC_GET_EP_DIR(c)) ep = c;
        }
        if (!ep) continue;
        if (usb_host_interface_claim(client, dev, intf->bInterfaceNumber, intf->bAlternateSetting) != ESP_OK) {
            ESP_LOGI(TAG, "keyboard on USB device %u: the app reads it itself", addr);
            break;
        }
        class_request(dev, 0x0b, 0, intf->bInterfaceNumber);  // SET_PROTOCOL: boot
        class_request(dev, 0x0a, 0, intf->bInterfaceNumber);  // SET_IDLE: report only changes
        size_t mps = USB_EP_DESC_GET_MPS(ep);
        if (mps < 8) mps = 8;
        if (usb_host_transfer_alloc(mps, 0, &kb->xfer) != ESP_OK) {
            usb_host_interface_release(client, dev, intf->bInterfaceNumber);
            break;
        }
        kb->used                    = true;
        kb->addr                    = addr;
        kb->dev                     = dev;
        kb->iface                   = intf->bInterfaceNumber;
        kb->xfer->device_handle     = dev;
        kb->xfer->bEndpointAddress  = ep->bEndpointAddress;
        kb->xfer->callback          = report_cb;
        kb->xfer->context           = kb;
        kb->xfer->num_bytes         = mps;
        if (usb_host_transfer_submit(kb->xfer) == ESP_OK) kb->in_flight = true;
        ESP_LOGI(TAG, "keyboard on USB device %u", addr);
        return;
    }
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
        add_pending(msg->new_dev.address);
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        for (int i = 0; i < MAX_KEYBOARDS; i++) {
            if (keyboards[i].used && keyboards[i].dev == msg->dev_gone.dev_hdl) keyboards[i].gone = true;
        }
    }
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
        for (int i = 0; i < MAX_PENDING; i++) {
            if (pending[i].addr && now >= pending[i].due) {
                uint8_t addr    = pending[i].addr;
                pending[i].addr = 0;
                try_claim(addr);
            }
        }
    }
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
