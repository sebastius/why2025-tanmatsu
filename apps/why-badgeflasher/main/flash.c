#include "flash.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/power.h"
#include "device.h"
#include "driver/gpio.h"
#include "esp32_usb_cdc_acm_port.h"
#include "esp_heap_caps.h"
#include "esp_loader.h"
#include "esp_log.h"
#include "esp_rom_md5.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "miniz.h"
#include "usb/cdc_acm_host.h"
#include "usb/usb_host.h"
#include "usb/vcp_ch34x.h"

static const char* TAG = "flash";

#define USB_SEL       GPIO_NUM_2  // the USB switch: 0 = main port to the P4's high-speed USB, 1 = to the C6
#define FAST_BAUD     1500000  // measured: 1.5 Mbaud works through the CH340, 2 Mbaud does not
#define MIDDLE_BAUD   921600
#define SLOW_BAUD     115200
#define BLOCK         16384
#define MAX_ITEMS     48

static bool          usb_up;
static volatile bool usb_stop;
static volatile bool device_gone;
static uint32_t      last_baud;
static TaskHandle_t  lib_task_handle;

static void usb_lib_task(void* arg) {
    while (!usb_stop) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(pdMS_TO_TICKS(100), &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) usb_host_device_free_all();
    }
    lib_task_handle = NULL;
    vTaskDelete(NULL);
}

bool fl_usb_start(void) {
    if (usb_up) return true;
#if CC_TANMATSU
    bsp_power_set_usb_host_boost_enabled(true);  // WHY2025: the USB switch to the P4 (BSP); Tanmatsu: 5 V on its host port
#else
    gpio_config_t io = {.pin_bit_mask = 1ULL << USB_SEL, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&io);
    gpio_set_level(USB_SEL, 0);  // before the USB host starts, or the port stays dead
#endif
    usb_host_config_t host = {.skip_phy_setup = false, .intr_flags = ESP_INTR_FLAG_LOWMED};
    esp_err_t         e    = usb_host_install(&host);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "USB host: %s", esp_err_to_name(e));
        return false;
    }
    usb_stop = false;
    xTaskCreate(usb_lib_task, "usb_lib", 4096, NULL, 10, &lib_task_handle);
    e = cdc_acm_host_install(NULL);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "CDC-ACM host: %s", esp_err_to_name(e));
        return false;
    }
    usb_up = true;
    return true;
}

void fl_usb_stop(void) {
    if (!usb_up) return;
    cdc_acm_host_uninstall();
    usb_host_device_free_all();
    vTaskDelay(pdMS_TO_TICKS(100));
    usb_stop = true;
    for (int i = 0; i < 20 && lib_task_handle; i++) vTaskDelay(pdMS_TO_TICKS(50));
    usb_host_uninstall();
#if !CC_TANMATSU
    gpio_set_level(USB_SEL, 1);
#endif
    usb_up = false;
}

bool fl_connected(void) {
    if (!usb_up) return false;
    uint8_t addrs[8];
    int     n = 0;
    usb_host_device_addr_list_fill(sizeof(addrs), addrs, &n);
    // cheap test: open the CH340 shortly
    if (!n) return false;
    cdc_acm_dev_hdl_t              dev = NULL;
    cdc_acm_host_device_config_t   cfg = {.connection_timeout_ms = 10, .out_buffer_size = 64, .in_buffer_size = 64};
    if (ch34x_vcp_open(CH340_PID, 0, &cfg, &dev) != ESP_OK) return false;
    cdc_acm_host_close(dev);
    return true;
}

uint32_t fl_last_baud(void) { return last_baud; }

// ---- the session ----

static esp32_usb_cdc_acm_port_t port;
static esp_loader_port_ops_t    port_ops;
static esp_loader_t             loader;

static void no_enter_bootloader(esp_loader_port_t* p) { (void)p; }
static void disconnected(void) { device_gone = true; }

// The library's own version first asks for the line coding with a CDC request, which a CH340 does not know.
static esp_loader_error_t set_baud(esp_loader_port_t* p, uint32_t baud) {
    const cdc_acm_line_coding_t coding = {.dwDTERate = baud, .bCharFormat = 0, .bParityType = 0, .bDataBits = 8};
    esp_err_t                   e      = cdc_acm_host_line_coding_set(port._acm_device, &coding);
    if (e != ESP_OK) ESP_LOGE(TAG, "CH340: %lu baud: %s", (unsigned long)baud, esp_err_to_name(e));
    return e == ESP_OK ? ESP_LOADER_SUCCESS : ESP_LOADER_ERROR_FAIL;
}

// The library waits 1 s for the answer to each compressed block. Too short: a block of a mostly empty image unpacks to
// megabytes that the other badge erases and writes first, and at 115200 baud sending 16 KB alone takes 1.4 s.
static uint32_t min_timeout_ms;
static void start_timer(esp_loader_port_t* p, uint32_t ms) {
    esp32_usb_cdc_acm_ops.start_timer(p, ms < min_timeout_ms ? min_timeout_ms : ms);
}

static bool open_port(bool reset_into_loader) {
    memset(&port, 0, sizeof(port));
    port_ops                          = esp32_usb_cdc_acm_ops;
    port_ops.change_transmission_rate = set_baud;
    port_ops.start_timer              = start_timer;
    min_timeout_ms                    = 0;
    if (!reset_into_loader) port_ops.enter_bootloader = no_enter_bootloader;
    port.port.ops                     = &port_ops;
    port.device_vid                   = NANJING_QINHENG_MICROE_VID;
    port.device_pid                   = CH340_PID;
    port.connection_timeout_ms        = 1000;
    port.out_buffer_size              = 4096;
    port.device_disconnected_callback = disconnected;
    device_gone                       = false;
    if (esp_loader_init_serial(&loader, &port.port) != ESP_LOADER_SUCCESS) return false;
    // Nothing else sets the speed before the first contact. Without it the CH340 stays at a slow default: the ROM
    // loader follows that (it measures the baud rate), but the stub then does not arrive before the timeout.
    if (set_baud(&port.port, SLOW_BAUD) == ESP_LOADER_SUCCESS) return true;
    esp_loader_deinit(&loader);
    return false;
}

// The port keeps at most 1024 received bytes (a fixed stream buffer in esp-serial-flasher) and drops the rest. The
// stub sends a packet at once and then waits for our answer, so packets that fit, even when SLIP doubles every byte,
// cannot overflow it. Bigger reads fail now and then at 1.5 Mbaud.
#define READ_CHUNK 480
static bool session_read(uint32_t address, uint8_t* buf, uint32_t len) {
    for (uint32_t off = 0; off < len; off += READ_CHUNK) {
        uint32_t           n = len - off < READ_CHUNK ? len - off : READ_CHUNK;
        esp_loader_error_t e = esp_loader_flash_read(&loader, buf + off, address + off, n);
        if (e != ESP_LOADER_SUCCESS) {
            ESP_LOGE(TAG, "read 0x%lx: error %d", (unsigned long)(address + off), (int)e);
            return false;
        }
    }
    return true;
}

static const char* loader_error(esp_loader_error_t e) {
    switch (e) {
        case ESP_LOADER_ERROR_TIMEOUT: return "no answer (timeout)";
        case ESP_LOADER_ERROR_INVALID_MD5: return "MD5 does not match after writing";
        case ESP_LOADER_ERROR_INVALID_RESPONSE: return "wrong answer";
        case ESP_LOADER_ERROR_IMAGE_SIZE: return "does not fit in the flash";
        case ESP_LOADER_ERROR_UNSUPPORTED_CHIP: return "unknown chip";
        case ESP_LOADER_ERROR_UNSUPPORTED_FUNC: return "not supported";
        default: return "failed";
    }
}

// As 32 hex characters: esp_loader_flash_verify_known_md5() compares text, not the 16 bytes.
static void md5_of(const uint8_t* d, uint32_t n, char out[33]) {
    uint8_t       digest[16];
    md5_context_t c;
    esp_rom_md5_init(&c);
    esp_rom_md5_update(&c, d, n);
    esp_rom_md5_final(digest, &c);
    for (int i = 0; i < 16; i++) sprintf(out + 2 * i, "%02x", digest[i]);
}

// zlib stream of data (PSRAM, free() it)
static uint8_t* compress(const uint8_t* data, uint32_t size, uint32_t* out_size) {
    tdefl_compressor* d   = heap_caps_malloc(sizeof(tdefl_compressor), MALLOC_CAP_SPIRAM);
    size_t            cap = size + size / 8 + 1024;
    uint8_t*          out = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!d || !out) {
        free(d);
        free(out);
        return NULL;
    }
    tdefl_init(d, NULL, NULL, TDEFL_WRITE_ZLIB_HEADER | 64);
    size_t       in_len = size, out_len = cap;
    tdefl_status s = tdefl_compress(d, data, &in_len, out, &out_len, TDEFL_FINISH);
    free(d);
    if (s != TDEFL_STATUS_DONE || in_len != size) {
        free(out);
        return NULL;
    }
    *out_size = out_len;
    return out;
}

typedef struct {
    fl_status_t status;
    uint64_t    total, done;  // bytes (uncompressed) of all items
} progress_t;

static void show(progress_t* p, const char* fmt, const char* label, float item_frac, uint32_t item_size) {
    char text[96];
    snprintf(text, sizeof(text), fmt, label);
    float f = p->total ? (p->done + item_frac * item_size) / (float)p->total : -1;
    if (p->status) p->status(text, f);
}

static esp_loader_error_t write_item(const fl_item_t* it, progress_t* p, char* err, size_t err_len) {
    const char* label = it->label ? it->label : it->file ? it->file->file : "data";
    uint8_t*    owned = NULL;
    const uint8_t* data = it->data;
    uint32_t       size = it->size;
    char           md5[33];
    if (it->file) {
        show(p, "reading %s", label, 0, 0);
        owned = fw_read(it->file, err, err_len);
        if (!owned) return ESP_LOADER_ERROR_FAIL;
        data = owned;
        size = it->file->size;
        strlcpy(md5, it->file->md5, sizeof(md5));
    } else {
        md5_of(data, size, md5);
    }
    show(p, "checking %s", label, 0, size);
    esp_loader_error_t e = esp_loader_flash_verify_known_md5(&loader, it->address, size, (const uint8_t*)md5);
    if (e == ESP_LOADER_SUCCESS) {
        ESP_LOGI(TAG, "%s at 0x%lx: already there", label, (unsigned long)it->address);
        free(owned);
        p->done += size;
        return e;
    }
    if (e != ESP_LOADER_ERROR_INVALID_MD5) goto fail;
    show(p, "compressing %s", label, 0, size);
    uint32_t zsize = 0;
    uint8_t* z     = compress(data, size, &zsize);
    if (!z) {
        snprintf(err, err_len, "out of memory to compress %s", label);
        free(owned);
        return ESP_LOADER_ERROR_FAIL;
    }
    ESP_LOGI(TAG, "%s at 0x%lx: %lu bytes, %lu compressed", label, (unsigned long)it->address, (unsigned long)size,
             (unsigned long)zsize);
    esp_loader_flash_deflate_cfg_t cfg = {
        .offset = it->address, .image_size = size, .compressed_size = zsize, .block_size = BLOCK};
    // sending a block, plus erasing and writing the whole item at 100 KB/s (it can all be in one block)
    min_timeout_ms = 2000 + BLOCK * 10 / (last_baud / 1000) + size / 100;
    e = esp_loader_flash_deflate_start(&loader, &cfg);
    for (uint32_t off = 0; e == ESP_LOADER_SUCCESS && off < zsize; off += BLOCK) {
        uint32_t n = zsize - off < BLOCK ? zsize - off : BLOCK;
        show(p, "writing %s", label, off / (float)zsize, size);
        e = esp_loader_flash_deflate_write(&loader, &cfg, z + off, n);
    }
    if (e == ESP_LOADER_SUCCESS) e = esp_loader_flash_deflate_finish(&loader, &cfg);
    min_timeout_ms = 0;
    free(z);
    if (e == ESP_LOADER_SUCCESS) {
        show(p, "verifying %s", label, 1, size);
        e = esp_loader_flash_verify_known_md5(&loader, it->address, size, (const uint8_t*)md5);
    }
    if (e == ESP_LOADER_SUCCESS) {
        p->done += size;
        free(owned);
        return e;
    }
fail:
    snprintf(err, err_len, "%s: %s", label, device_gone ? "the cable came out" : loader_error(e));
    free(owned);
    return e;
}

static bool one_try(fl_chip_t chip, bool reset_into_loader, bool reset_after, const fl_item_t* items, int n,
                    fl_plan_t plan, fl_status_t status, uint32_t baud, bool* retry_slower, char* err,
                    size_t err_len) {
    *retry_slower = false;
    if (status) status("connecting", -1);
    if (!open_port(reset_into_loader)) {
        snprintf(err, err_len, "no other badge found: connect its side USB-C port to " FL_HERE);
        return false;
    }
    bool                      ok   = false;
    esp_loader_connect_args_t args = ESP_LOADER_CONNECT_DEFAULT();
    esp_loader_error_t        e    = esp_loader_connect_with_stub(&loader, &args);
    if (e != ESP_LOADER_SUCCESS) {
        snprintf(err, err_len, chip == FL_C6 ? "the C6 does not answer (is the helper running?): %s"
                                             : "the other badge does not answer: %s",
                 loader_error(e));
        goto out;
    }
    target_chip_t want = chip == FL_P4 ? ESP32P4_CHIP : ESP32C6_CHIP, got = esp_loader_get_target(&loader);
    if (got != want) {
        snprintf(err, err_len, "expected an %s, found chip %d", chip == FL_P4 ? "ESP32-P4" : "ESP32-C6", (int)got);
        goto out;
    }
    last_baud = SLOW_BAUD;
    if (baud != SLOW_BAUD) {
        e = esp_loader_change_transmission_rate(&loader, baud);
        if (e != ESP_LOADER_SUCCESS) {
            *retry_slower = true;
            snprintf(err, err_len, "could not switch to %lu baud", (unsigned long)baud);
            goto out;
        }
        last_baud = baud;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGI(TAG, "connected to the %s at %lu baud", chip == FL_P4 ? "P4" : "C6", (unsigned long)last_baud);

    static fl_item_t all[MAX_ITEMS];
    int              count = 0;
    for (int i = 0; i < n && count < MAX_ITEMS; i++) all[count++] = items[i];
    if (plan) {
        if (status) status("reading the other badge", -1);
        int extra = plan(session_read, all + count, MAX_ITEMS - count, err, err_len);
        if (extra < 0) goto out;
        count += extra;
    }
    progress_t p = {.status = status};
    for (int i = 0; i < count; i++) p.total += all[i].file ? all[i].file->size : all[i].size;
    for (int i = 0; i < count; i++) {
        e = write_item(&all[i], &p, err, err_len);
        if (e != ESP_LOADER_SUCCESS) {
            // timeouts and garbled answers: try again slower; a missing file or no room: no use
            *retry_slower = !device_gone && (e == ESP_LOADER_ERROR_TIMEOUT || e == ESP_LOADER_ERROR_INVALID_RESPONSE ||
                                             e == ESP_LOADER_ERROR_INVALID_MD5);
            goto out;
        }
    }
    ok = true;
    if (reset_after) {
        if (status) status("restarting the other badge", 1);
        esp_loader_reset_target(&loader);
    }
out:
    esp_loader_deinit(&loader);
    return ok;
}

bool fl_session(fl_chip_t chip, bool reset_into_loader, bool reset_after, const fl_item_t* items, int n,
                fl_plan_t plan, fl_status_t status, char* err, size_t err_len) {
    // the C6 sits behind the helper's UART bridge, fixed at 115200 baud
    const uint32_t rates[] = {FAST_BAUD, MIDDLE_BAUD, SLOW_BAUD};
    for (int r = chip == FL_C6 ? 2 : 0; r < 3; r++) {
        bool slower = false;
        if (one_try(chip, reset_into_loader, reset_after, items, n, plan, status, rates[r], &slower, err, err_len))
            return true;
        ESP_LOGW(TAG, "at %lu baud: %s", (unsigned long)rates[r], err);
        if (!slower || !reset_into_loader) return false;  // without a reset the loader cannot start over
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return false;
}
