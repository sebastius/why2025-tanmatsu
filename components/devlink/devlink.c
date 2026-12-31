// devlink: lets tools/devlink.py see and drive an app over the USB serial console.
// Commands (one per line): "@@S" screenshot, "@@N <key> <0|1>" navigation key, "@@C <utf8>" character,
// "@@K <scancode> <0|1>" scancode, "@@M <x> <y> <buttons>" mouse (only for apps that define devlink_mouse(), in
// their own coordinates), "@@Q" back to the launcher. The screenshot is the frame buffer of the last full-width esp_lcd_panel_draw_bitmap().
#include <stdio.h>
#include <string.h>
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

void devlink_mouse(int x, int y, int buttons);

static void const* volatile last_frame;
static bool started;

static void out(void const* data, size_t len) {
    uint8_t const* p = data;
    while (len > 0) {
        int n = usb_serial_jtag_write_bytes(p, len, pdMS_TO_TICKS(1000));
        if (n <= 0) return;
        p += n;
        len -= n;
    }
}

static void send_screenshot(void) {
    size_t h = 0, v = 0;
    bsp_display_color_format_t fmt = 0;
    bsp_display_endianness_t   end = 0;
    void const*                fb  = last_frame;
    int                        bpp = 0;
    if (bsp_display_get_parameters(&h, &v, &fmt, &end) == ESP_OK) {
        bpp = fmt == BSP_DISPLAY_COLOR_FORMAT_16_565RGB ? 2 : fmt == BSP_DISPLAY_COLOR_FORMAT_24_888RGB ? 3 : 0;
    }
    if (fb == NULL || bpp == 0) {
        out("\n@@S-ERR\n", 9);
        return;
    }
    // Sending takes a second or more: copy the frame first, before the app draws into that buffer again
    size_t   size = h * v * bpp;
    uint8_t* copy = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (copy != NULL) {
        memcpy(copy, fb, size);
        fb = copy;
    }
    // Run-length encoded pixels: <count:u16le><pixel bytes>, as hex text in lines
    char hdr[64];
    int  n = snprintf(hdr, sizeof(hdr), "\n@@S %u %u %d %d\n", (unsigned)h, (unsigned)v, bpp, (int)end);
    out(hdr, n);
    static char const hex[] = "0123456789abcdef";
    char              line[260];
    int               pos   = 0;
    uint8_t const*    px    = fb;
    size_t            total = h * v;
    for (size_t i = 0; i < total;) {
        size_t run = 1;
        while (i + run < total && run < 65535 && memcmp(px + (i + run) * bpp, px + i * bpp, bpp) == 0) run++;
        uint8_t rec[5] = {run & 0xff, run >> 8};
        memcpy(rec + 2, px + i * bpp, bpp);
        if (pos == 0) {
            line[pos++] = '@';
            line[pos++] = 'D';
        }
        for (int b = 0; b < 2 + bpp; b++) {
            line[pos++] = hex[rec[b] >> 4];
            line[pos++] = hex[rec[b] & 15];
        }
        i += run;
        if (pos > 240 || i >= total) {
            line[pos++] = '\n';
            out(line, pos);
            pos = 0;
        }
    }
    out("@@S-END\n", 8);
    free(copy);
}

static void inject(bsp_input_event_t* ev) {
    bsp_input_inject_event(ev);
}

static void devlink_task(void* arg) {
    char line[128];
    int  len = 0;
    while (true) {
        uint8_t c;
        if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) != 1) continue;
        if (c != '\n' && c != '\r') {
            if (len < (int)sizeof(line) - 1) line[len++] = c;
            continue;
        }
        line[len] = '\0';
        len       = 0;
        if (strncmp(line, "@@", 2) != 0) continue;
        bsp_input_event_t ev = {0};
        unsigned          a = 0, b = 0;
        int               x = 0, y = 0;
        if (strcmp(line, "@@S") == 0) {
            send_screenshot();
        } else if (strcmp(line, "@@Q") == 0) {
            bsp_device_restart_to_launcher();
        } else if (sscanf(line, "@@N %u %u", &a, &b) == 2) {
            ev.type                 = INPUT_EVENT_TYPE_NAVIGATION;
            ev.args_navigation.key   = a;
            ev.args_navigation.state = b;
            inject(&ev);
        } else if (strncmp(line, "@@C ", 4) == 0 && line[4] != '\0') {
            ev.type = INPUT_EVENT_TYPE_KEYBOARD;
            strlcpy(ev.args_keyboard.utf8, line + 4, sizeof(ev.args_keyboard.utf8));
            ev.args_keyboard.ascii = (line[4] & 0x80) ? 0 : line[4];
            inject(&ev);
        } else if (sscanf(line, "@@M %d %d %u", &x, &y, &a) == 3) {
            devlink_mouse(x, y, (int)a);
        } else if (sscanf(line, "@@K %u %u", &a, &b) == 2) {
            ev.type                   = INPUT_EVENT_TYPE_SCANCODE;
            ev.args_scancode.scancode = a | (b ? 0 : BSP_INPUT_SCANCODE_RELEASE_MODIFIER);
            inject(&ev);
        }
    }
}

// An app with a mouse pointer defines this to let devlink put it at (x, y) with these buttons down (bit 0 = left).
__attribute__((weak)) void devlink_mouse(int x, int y, int buttons) {
    (void)x;
    (void)y;
    (void)buttons;
}

static void start(void) {
    started = true;
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        cfg.rx_buffer_size                  = 1024;
        cfg.tx_buffer_size                  = 4096;
        if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) return;
        usb_serial_jtag_vfs_use_driver();
    }
    xTaskCreate(devlink_task, "devlink", 4096, NULL, 2, NULL);
    printf("devlink: ready\n");
}

esp_err_t __real_esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t, int, int, int, int, void const*);

esp_err_t __wrap_esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t panel, int x0, int y0, int x1, int y1,
                                           void const* data) {
    size_t h = 0, v = 0;
    bsp_display_color_format_t fmt;
    bsp_display_endianness_t   end;
    // A full-width band is taken as part of a whole frame buffer (the port kit sends only the rows in use)
    if (x0 == 0 && bsp_display_get_parameters(&h, &v, &fmt, &end) == ESP_OK && (size_t)x1 == h) {
        size_t         bpp  = fmt == BSP_DISPLAY_COLOR_FORMAT_24_888RGB ? 3 : 2;
        uint8_t const* base = (uint8_t const*)data - (size_t)y0 * h * bpp;
        if (y0 == 0 || (esp_ptr_external_ram(base) && esp_ptr_external_ram(base + h * v * bpp - 1))) {
            last_frame = base;
        }
    }
    if (!started) start();
    return __real_esp_lcd_panel_draw_bitmap(panel, x0, y0, x1, y1, data);
}
