// Serial terminal sessions (session.h):
//  - SER_UART_TOP:   a UART on GPIO pins of your choice, by default the addon connector at the top of the badge
//                    (connector GPIO0 = ESP32-P4 GPIO7 as TX, GPIO1 = GPIO5 as RX; 3.3 V levels!)
//  - SER_UART_CH340: UART0, which the badge's own CH340 brings to the USB-C port on the side: the badge as a
//                    terminal for the computer at the other end. The badge's log output is off meanwhile.
//  - SER_USB:        a USB serial adapter on the bottom USB-C port: CDC-ACM, CH34x, CP210x or FTDI.
// Line ends, backspace, local echo, a hex view, XON/XOFF and a delay between characters are done here for all three.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "sdkconfig.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "serial.h"
#include "session.h"
#include "ui.h"
#include "usb/cdc_acm_host.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"
#include "usb/vcp_ch34x.h"
#include "usb/vcp_cp210x.h"
#include "usb/vcp_ftdi.h"

static const char* TAG = "serial";

#define UART_TOP_NUM  UART_NUM_2
#define UART_BUF      4096
#define USB_RX_BUF    8192

typedef struct {
    serial_cfg_t      cfg;
    int               kind;  // SER_*
    // UART
    uart_port_t       uart;
    // USB
    cdc_acm_dev_hdl_t cdc;
    StreamBufferHandle_t rx;
    volatile bool     gone;
    uint16_t          vid, pid;
    char              usb_name[48];
    // translation state
    bool              last_cr;   // the previous byte was CR (RXNL_CR_CRLF: a following LF is dropped)
    int               hex_col;
    char              hex_ascii[17];
    bool              paused;    // XOFF received
    char              status[48];
} ser_t;

static vprintf_like_t saved_vprintf;
static int quiet_vprintf(const char* fmt, va_list ap) { return 0; }

// ---------- USB adapters ----------

typedef struct {
    uint8_t  addr;
    uint16_t vid, pid;
} usb_dev_t;

static bool              cdc_installed;
static usb_dev_t         usb_devs[8];
static SemaphoreHandle_t usb_lock;

static const char* usb_kind(uint16_t vid) {
    switch (vid) {
        case 0x1A86: return "CH34x";
        case 0x10C4: return "CP210x";
        case 0x0403: return "FTDI";
        default: return "CDC-ACM";
    }
}

static void new_dev_cb(usb_device_handle_t dev) {
    const usb_device_desc_t* d;
    usb_device_info_t        info;
    if (usb_host_get_device_descriptor(dev, &d) != ESP_OK || usb_host_device_info(dev, &info) != ESP_OK) return;
    if (d->bDeviceClass == USB_CLASS_HUB) return;
    // Serial adapters: the known chips, or a device with a CDC or vendor-specific interface (not keyboards, audio)
    bool serial = d->idVendor == 0x1A86 || d->idVendor == 0x10C4 || d->idVendor == 0x0403;
    const usb_config_desc_t* cfg = NULL;
    if (!serial && usb_host_get_active_config_descriptor(dev, &cfg) == ESP_OK && cfg) {
        int                        offset = 0;
        const usb_standard_desc_t* sd     = (const usb_standard_desc_t*)cfg;
        while ((sd = usb_parse_next_descriptor_of_type(sd, cfg->wTotalLength, USB_B_DESCRIPTOR_TYPE_INTERFACE, &offset))) {
            const usb_intf_desc_t* in = (const usb_intf_desc_t*)sd;
            if (in->bInterfaceClass == USB_CLASS_COMM || in->bInterfaceClass == USB_CLASS_CDC_DATA ||
                in->bInterfaceClass == USB_CLASS_VENDOR_SPEC)
                serial = true;
        }
    }
    if (!serial) return;
    xSemaphoreTake(usb_lock, portMAX_DELAY);
    int free_slot = -1;
    for (int i = 0; i < 8; i++) {
        if (usb_devs[i].addr == info.dev_addr) free_slot = i;  // the address was reused
        else if (!usb_devs[i].addr && free_slot < 0) free_slot = i;
    }
    if (free_slot >= 0) usb_devs[free_slot] = (usb_dev_t){info.dev_addr, d->idVendor, d->idProduct};
    xSemaphoreGive(usb_lock);
}

static bool usb_start(void) {
    if (cdc_installed) return true;
    if (!usb_lock) usb_lock = xSemaphoreCreateMutex();
    const cdc_acm_host_driver_config_t cfg = {
        .driver_task_stack_size = 4096, .driver_task_priority = 10, .xCoreID = 0, .new_dev_cb = new_dev_cb};
    esp_err_t res = cdc_acm_host_install(&cfg);
    if (res != ESP_OK && res != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "CDC-ACM driver: %s", esp_err_to_name(res));
        return false;
    }
    cdc_installed = true;
    vTaskDelay(pdMS_TO_TICKS(300));  // the BSP connects present devices anew for the new client
    return true;
}

// Serial adapters connected now (devices that are not hubs, keyboards or audio are counted as candidates).
static int usb_present(usb_dev_t out[8]) {
    uint8_t addrs[16];
    int     count = 0, n = 0;
    if (usb_host_device_addr_list_fill(sizeof(addrs), addrs, &count) != ESP_OK) count = 0;
    xSemaphoreTake(usb_lock, portMAX_DELAY);
    for (int i = 0; i < 8; i++) {
        bool present = false;
        for (int k = 0; k < count; k++) present |= usb_devs[i].addr && addrs[k] == usb_devs[i].addr;
        if (!present) {
            usb_devs[i].addr = 0;
            continue;
        }
        out[n++] = usb_devs[i];
    }
    xSemaphoreGive(usb_lock);
    // known VCP chips before the rest
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && !strcmp(usb_kind(out[j - 1].vid), "CDC-ACM") && strcmp(usb_kind(out[j].vid), "CDC-ACM");
             j--) {
            usb_dev_t t = out[j];
            out[j]      = out[j - 1];
            out[j - 1]  = t;
        }
    return n;
}

int serial_usb_list(char lines[][64], int max) {
    if (!usb_start()) return 0;
    usb_dev_t d[8];
    int       n = usb_present(d);
    for (int i = 0; i < n && i < max; i++)
        snprintf(lines[i], 64, "%d: %s (%04x:%04x)", i + 1, usb_kind(d[i].vid), d[i].vid, d[i].pid);
    return n < max ? n : max;
}

static bool usb_rx_cb(const uint8_t* data, size_t len, void* arg) {
    ser_t* c = arg;
    xStreamBufferSend(c->rx, data, len, 0);  // a full buffer drops: the terminal is too slow (should not happen)
    return true;
}

static void usb_event_cb(const cdc_acm_host_dev_event_data_t* e, void* arg) {
    ser_t* c = arg;
    if (e->type == CDC_ACM_HOST_DEVICE_DISCONNECTED) c->gone = true;
}

static bool usb_open(ser_t* c, char* err, size_t err_len) {
    if (!usb_start()) {
        snprintf(err, err_len, "The USB host is not available.");
        return false;
    }
    usb_dev_t d[8];
    int       n = 0;
    for (int tries = 0; tries < 20; tries++) {  // 2 s for an adapter that was just plugged in
        n = usb_present(d);
        if (n > c->cfg.usb_device) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (n <= c->cfg.usb_device) {
        if (c->cfg.usb_device == 0) snprintf(err, err_len, "No USB serial adapter found on the bottom USB-C port.");
        else snprintf(err, err_len, "USB serial adapter %d not found (%d connected).", c->cfg.usb_device + 1, n);
        return false;
    }
    usb_dev_t dev = d[c->cfg.usb_device];
    if (!c->rx) c->rx = xStreamBufferCreateWithCaps(USB_RX_BUF, 1, MALLOC_CAP_SPIRAM);
    if (!c->rx) {
        snprintf(err, err_len, "Out of memory.");
        return false;
    }
    xStreamBufferReset(c->rx);
    c->gone = false;
    const cdc_acm_host_device_config_t dc = {.connection_timeout_ms = 2000,
                                             .out_buffer_size       = 512,
                                             .in_buffer_size        = 512,
                                             .event_cb              = usb_event_cb,
                                             .data_cb               = usb_rx_cb,
                                             .user_arg              = c};
    esp_err_t res;
    switch (dev.vid) {
        case 0x1A86: res = ch34x_vcp_open(dev.pid, 0, &dc, &c->cdc); break;
        case 0x10C4: res = cp210x_vcp_open(dev.pid, 0, &dc, &c->cdc); break;
        case 0x0403: res = ftdi_vcp_open(dev.pid, 0, &dc, &c->cdc); break;
        default: {
            cdc_acm_host_open_config_t oc = {.vid = dev.vid, .pid = dev.pid, .interface_idx = 0, .dev_addr = dev.addr,
                                             .connection_timeout_ms = 2000, .out_buffer_size = 512,
                                             .in_buffer_size = 512, .event_cb = usb_event_cb, .data_cb = usb_rx_cb,
                                             .user_arg = c};
            res = cdc_acm_host_open(&oc, &c->cdc);
        }
    }
    if (res != ESP_OK) {
        snprintf(err, err_len, "Could not open the USB device %04x:%04x (%s): %s.", dev.vid, dev.pid, usb_kind(dev.vid),
                 res == ESP_ERR_NOT_FOUND ? "it has no serial interface" : esp_err_to_name(res));
        c->cdc = NULL;
        return false;
    }
    c->vid = dev.vid;
    c->pid = dev.pid;
    snprintf(c->usb_name, sizeof(c->usb_name), "%s %04x:%04x", usb_kind(dev.vid), dev.vid, dev.pid);
    cdc_acm_line_coding_t lc = {.dwDTERate   = (uint32_t)c->cfg.baud,
                                .bCharFormat = (uint8_t)c->cfg.stop_bits,
                                .bParityType = (uint8_t)c->cfg.parity,
                                .bDataBits   = (uint8_t)c->cfg.data_bits};
    res = cdc_acm_host_line_coding_set(c->cdc, &lc);
    if (res != ESP_OK && res != ESP_ERR_NOT_SUPPORTED) ESP_LOGW(TAG, "line coding: %s", esp_err_to_name(res));
    cdc_acm_host_set_control_line_state(c->cdc, c->cfg.dtr, c->cfg.rts);
    return true;
}

static void usb_close(ser_t* c) {
    if (c->cdc) cdc_acm_host_close(c->cdc);
    c->cdc = NULL;
}

// ---------- UART ----------

static uart_parity_t uart_parity(int p) {
    return p == PAR_ODD ? UART_PARITY_ODD : p == PAR_EVEN ? UART_PARITY_EVEN : UART_PARITY_DISABLE;
}

static bool uart_open(ser_t* c, char* err, size_t err_len) {
    const serial_cfg_t* g = &c->cfg;
    if (g->parity == PAR_MARK || g->parity == PAR_SPACE) {
        snprintf(err, err_len, "The badge's UART has no mark or space parity (USB adapters do).");
        return false;
    }
    c->uart = c->kind == SER_UART_CH340 ? UART_NUM_0 : UART_TOP_NUM;
    if (c->kind == SER_UART_TOP && (g->tx_pin < 0 || g->rx_pin < 0)) {
        snprintf(err, err_len, "Choose the TX and RX pins first.");
        return false;
    }
    bool hw_flow = g->flow == FLOW_RTSCTS;
    if (hw_flow && c->kind == SER_UART_TOP && (g->rts_pin < 0 || g->cts_pin < 0)) {
        snprintf(err, err_len, "RTS/CTS flow control needs an RTS and a CTS pin.");
        return false;
    }
    if (hw_flow && c->kind == SER_UART_CH340) {
        snprintf(err, err_len, "The built-in CH340 has no RTS/CTS lines to the badge: use XON/XOFF or none.");
        return false;
    }
    uart_config_t uc = {
        .baud_rate  = g->baud,
        .data_bits  = (uart_word_length_t)(g->data_bits - 5),
        .parity     = uart_parity(g->parity),
        .stop_bits  = g->stop_bits == STOP_2 ? UART_STOP_BITS_2 : g->stop_bits == STOP_1_5 ? UART_STOP_BITS_1_5 : UART_STOP_BITS_1,
        .flow_ctrl  = hw_flow ? UART_HW_FLOWCTRL_CTS_RTS : UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 100,
        .source_clk = UART_SCLK_DEFAULT,
    };
    if (c->kind == SER_UART_CH340) {
        saved_vprintf = esp_log_set_vprintf(quiet_vprintf);  // the log would go into the connection
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    esp_err_t res = uart_driver_install(c->uart, UART_BUF, UART_BUF, 0, NULL, 0);
    if (res == ESP_OK) res = uart_param_config(c->uart, &uc);
    if (res == ESP_OK && c->kind == SER_UART_TOP)
        res = uart_set_pin(c->uart, g->tx_pin, g->rx_pin, g->rts_pin, hw_flow ? g->cts_pin : UART_PIN_NO_CHANGE);
    if (res == ESP_OK && c->kind == SER_UART_TOP)
        uart_set_line_inverse(c->uart, (g->invert_tx ? UART_SIGNAL_TXD_INV : 0) | (g->invert_rx ? UART_SIGNAL_RXD_INV : 0));
    if (res == ESP_OK && g->flow == FLOW_XONXOFF) uart_set_sw_flow_ctrl(c->uart, true, 32, 96);  // thresholds in the 128-byte RX FIFO
    if (res == ESP_OK && !hw_flow && c->kind == SER_UART_TOP && g->rts_pin >= 0) uart_set_rts(c->uart, g->rts ? 0 : 1);
    if (res != ESP_OK) {
        snprintf(err, err_len, "Could not set up the UART: %s.", esp_err_to_name(res));
        if (uart_is_driver_installed(c->uart)) uart_driver_delete(c->uart);
        if (c->kind == SER_UART_CH340 && saved_vprintf) esp_log_set_vprintf(saved_vprintf);
        return false;
    }
    return true;
}

static void uart_close(ser_t* c) {
    if (uart_is_driver_installed(c->uart)) {
        uart_wait_tx_done(c->uart, pdMS_TO_TICKS(200));
        uart_driver_delete(c->uart);
    }
    if (c->kind == SER_UART_CH340) {  // back to the console's 115200 8N1
        uart_config_t uc = {.baud_rate  = 115200,
                            .data_bits  = UART_DATA_8_BITS,
                            .parity     = UART_PARITY_DISABLE,
                            .stop_bits  = UART_STOP_BITS_1,
                            .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
                            .source_clk = UART_SCLK_DEFAULT};
        uart_param_config(UART_NUM_0, &uc);
        if (saved_vprintf) esp_log_set_vprintf(saved_vprintf);
        saved_vprintf = NULL;
    } else {
        // leave the pins as inputs
        if (c->cfg.tx_pin >= 0) gpio_reset_pin(c->cfg.tx_pin);
        if (c->cfg.rx_pin >= 0) gpio_reset_pin(c->cfg.rx_pin);
        if (c->cfg.rts_pin >= 0) gpio_reset_pin(c->cfg.rts_pin);
        if (c->cfg.cts_pin >= 0) gpio_reset_pin(c->cfg.cts_pin);
    }
}

// ---------- the session ----------

static bool port_open(ser_t* c, char* err, size_t err_len) {
    return c->kind == SER_USB ? usb_open(c, err, err_len) : uart_open(c, err, err_len);
}

static void port_close(ser_t* c) {
    if (c->kind == SER_USB) usb_close(c);
    else uart_close(c);
}

// Raw bytes from the port into terminal text (line ends, hex view, XON/XOFF).
static int translate_rx(ser_t* c, const uint8_t* in, int n, char* out) {
    int o = 0;
    for (int i = 0; i < n; i++) {
        uint8_t b = in[i];
        if (c->cfg.flow == FLOW_XONXOFF && c->kind == SER_USB && (b == 0x11 || b == 0x13)) {
            c->paused = b == 0x13;
            continue;
        }
        if (c->cfg.hex) {
            static const char hx[] = "0123456789ABCDEF";
            out[o++]               = hx[b >> 4];
            out[o++]               = hx[b & 15];
            out[o++]               = ' ';
            c->hex_ascii[c->hex_col++] = (b >= 32 && b < 127) ? b : '.';
            if (c->hex_col == 16) {
                out[o++] = ' ';
                memcpy(out + o, c->hex_ascii, 16);
                o += 16;
                out[o++]   = '\r';
                out[o++]   = '\n';
                c->hex_col = 0;
            }
            continue;
        }
        switch (c->cfg.rx_newline) {
            case RXNL_LF_CRLF:
                if (b == '\n') out[o++] = '\r';
                out[o++] = b;
                break;
            case RXNL_CR_CRLF:
                if (b == '\n' && c->last_cr) break;  // CRLF stays one line end
                out[o++] = b;
                if (b == '\r') out[o++] = '\n';
                break;
            default: out[o++] = b; break;
        }
        c->last_cr = b == '\r';
    }
    return o;
}

static int ser_read(session_t* s, char* buf, int len) {
    ser_t*  c = s->conn;
    uint8_t raw[256];
    int     max = len / 6;  // the hex view makes ~5 characters of one byte
    if (max > (int)sizeof(raw)) max = sizeof(raw);
    int n = 0;
    if (c->kind == SER_USB) {
        if (c->gone) {
            snprintf(s->reason, sizeof(s->reason), "The USB serial adapter was unplugged");
            s->lost = true;
            return -1;
        }
        n = xStreamBufferReceive(c->rx, raw, max, 0);
    } else {
        n = uart_read_bytes(c->uart, raw, max, 0);
        if (n < 0) n = 0;
    }
    return n ? translate_rx(c, raw, n, buf) : 0;
}

static bool port_write(ser_t* c, const uint8_t* d, int n) {
    if (c->kind == SER_USB) {
        for (int t = 0; c->paused && t < 200; t++) vTaskDelay(pdMS_TO_TICKS(10));  // XOFF: wait (max 2 s)
        return !c->gone && cdc_acm_host_data_tx_blocking(c->cdc, d, n, 1000) == ESP_OK;
    }
    return uart_write_bytes(c->uart, d, n) == n;
}

static bool ser_write(session_t* s, const char* d, int n) {
    ser_t*  c = s->conn;
    uint8_t buf[512];
    int     o = 0;
    bool    ok = true;
    for (int i = 0; i < n; i++) {
        uint8_t b = d[i];
        if (b == '\r') {  // Enter
            if (c->cfg.enter == NL_LF) buf[o++] = '\n';
            else {
                buf[o++] = '\r';
                if (c->cfg.enter == NL_CRLF) buf[o++] = '\n';
            }
        } else if (b == 0x7f && c->cfg.backspace == BS_BS) {
            buf[o++] = 0x08;
        } else {
            buf[o++] = b;
        }
        if (o > (int)sizeof(buf) - 3 || i == n - 1) {
            if (c->cfg.char_delay > 0) {
                for (int k = 0; k < o && ok; k++) {
                    ok = port_write(c, buf + k, 1);
                    vTaskDelay(pdMS_TO_TICKS(c->cfg.char_delay));
                }
            } else {
                ok = port_write(c, buf, o);
            }
            o = 0;
        }
    }
    return ok;
}

static bool ser_reconnect(session_t* s) {
    ser_t* c = s->conn;
    port_close(c);
    char err[160];
    ui_busy("Serial", "Opening the port again...");
    if (!port_open(c, err, sizeof(err))) {
        snprintf(s->reason, sizeof(s->reason), "%s", err);
        return false;
    }
    return true;
}

static void ser_break(session_t* s) {
    ser_t* c = s->conn;
    if (c->kind == SER_USB) {
        if (cdc_acm_host_send_break(c->cdc, 250) != ESP_OK) ui_message("Break", "This adapter cannot send a break.");
    } else {
        static const char zero = 0;
        uart_write_bytes_with_break(c->uart, &zero, 1, 100);  // a NUL, then ~100 bit times of break
    }
}

static void ser_close(session_t* s) {
    ser_t* c = s->conn;
    port_close(c);
    if (c->rx) vStreamBufferDeleteWithCaps(c->rx);
    free(c);
}

static const char* ser_status(session_t* s) {
    ser_t*             c = s->conn;
    static const char* par[] = {"N", "O", "E", "M", "S"};
    static const char* stop[] = {"1", "1.5", "2"};
    snprintf(c->status, sizeof(c->status), "%s %d %d%s%s%s", c->kind == SER_USB ? "USB" : c->kind == SER_UART_CH340 ? "CH340" : "UART",
             c->cfg.baud, c->cfg.data_bits, par[c->cfg.parity], stop[c->cfg.stop_bits], c->cfg.hex ? " hex" : "");
    return c->status;
}

static const conn_ops_t serial_ops = {
    .read       = ser_read,
    .write      = ser_write,
    .reconnect  = ser_reconnect,
    .send_break = ser_break,
    .close      = ser_close,
    .status     = ser_status,
};

bool serial_conn_open(session_t* s) {
#if !CONFIG_BSP_TARGET_WHY2025
    // The Tanmatsu has other pins, no CH340 and a USB host the BSP does not run: not done (and not tested) yet.
    ui_message("Serial", "Serial ports are only available on the WHY2025 badge for now.");
    return false;
#endif
    // one session per port
    for (int i = 0; i < sessions_count(); i++) {
        session_t* o = sessions_get(i);
        if (o->h.type != HOST_SERIAL || o->h.ser.port != s->h.ser.port) continue;
        if (o->h.ser.port == SER_USB && o->h.ser.usb_device != s->h.ser.usb_device) continue;
        if (o->h.ser.port == SER_UART_TOP && o->h.ser.tx_pin != s->h.ser.tx_pin) continue;
        char text[128];
        snprintf(text, sizeof(text), "This port is already open in the session '%s'.", o->h.name);
        ui_message("Serial", text);
        return false;
    }
    ser_t* c = calloc(1, sizeof(ser_t));
    if (!c) return false;
    c->cfg  = s->h.ser;
    c->kind = s->h.ser.port;
    char err[160];
    ui_busy("Serial", "Opening the port...");
    if (!port_open(c, err, sizeof(err))) {
        ui_message("Serial", err);
        if (c->rx) vStreamBufferDeleteWithCaps(c->rx);
        free(c);
        return false;
    }
    s->conn = c;
    s->ops  = &serial_ops;
    s->echo = c->cfg.local_echo;
    char text[160];
    if (c->kind == SER_USB)
        snprintf(text, sizeof(text), "[%s, %s. Menu: break, special keys]", c->usb_name, ser_status(s));
    else if (c->kind == SER_UART_CH340)
        snprintf(text, sizeof(text), "[Built-in CH340 (USB-C on the side), %s. Keep DTR/RTS off on the computer: "
                                     "they reset the badge]", ser_status(s));
    else
        snprintf(text, sizeof(text), "[UART TX GPIO%d, RX GPIO%d, %s, 3.3 V]", c->cfg.tx_pin, c->cfg.rx_pin, ser_status(s));
    session_print(s, text);
    return true;
}
