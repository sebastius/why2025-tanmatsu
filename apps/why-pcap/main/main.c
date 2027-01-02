// Wi-Fi pcap for the WHY2025 badge: the C6 sniffs (components/why-radio, why_sniffer.h) and this app writes whole
// 802.11 frames to /sd/pcap/capture-NNN.pcap (LINKTYPE_IEEE802_11, without FCS) for Wireshark.
// Keys: left/right pick a fixed channel, enter hops channels 1-13 again, F1 or Esc saves and goes back.
// Only 2.4 GHz (the C6 has no 5 GHz). MISC frames (MIMO and such) come without content from Espressif's driver
// and are left out; encrypted data stays encrypted.
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "bsp/power.h"
#include "bsp/storage.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "pax_fonts.h"
#include "pax_gfx.h"
#include "pax_text.h"
#include "why_sniffer.h"
#include "wifi_connection.h"
#include "wifi_remote.h"

static const char* TAG = "pcap";

#define RING_BYTES (1024 * 1024)
#define HOP_MS     250

typedef struct {
    uint32_t ts_sec, ts_usec, incl_len, orig_len;
} pcap_rec_t;

static RingbufHandle_t   ring;
static volatile uint32_t frames[4], dropped_here, written, skipped_misc;
static volatile uint64_t bytes;
static uint32_t          lost_c6;
static volatile uint8_t  channel = 1;
static volatile bool     hopping = true;
static uint64_t          ts_high;  // the C6's 32-bit microsecond clock, unwrapped
static uint32_t          ts_last;

static pax_buf_t fb;
static size_t    h_res, v_res;

// In ESP-Hosted's event task: copy into the ring and go
static void on_frame(const why_sniffer_frame_t* f, void* arg) {
    if (f->type < 4) frames[f->type]++;
    if (f->caplen == 0) {
        skipped_misc++;
        return;
    }
    if (f->timestamp < ts_last) ts_high += 1ULL << 32;
    ts_last          = f->timestamp;
    uint64_t   ts    = ts_high | f->timestamp;
    uint32_t   orig  = f->length >= 4 ? f->length - 4 : f->length;  // without the FCS
    uint32_t   incl  = f->caplen < orig ? f->caplen : orig;
    pcap_rec_t rec   = {(uint32_t)(ts / 1000000), (uint32_t)(ts % 1000000), incl, orig};
    void*      item;
    if (xRingbufferSendAcquire(ring, &item, sizeof(rec) + incl, 0) != pdTRUE) {
        dropped_here++;
        return;
    }
    memcpy(item, &rec, sizeof(rec));
    memcpy((uint8_t*)item + sizeof(rec), f->data, incl);
    xRingbufferSendComplete(ring, item);
}

static FILE*         out;
static char          path[40];
static volatile bool stopping;

static void writer(void* arg) {
    int64_t last_flush = esp_timer_get_time();
    for (;;) {
        size_t size;
        void*  item = xRingbufferReceive(ring, &size, pdMS_TO_TICKS(100));
        if (item) {
            fwrite(item, 1, size, out);
            bytes += size;
            written++;
            vRingbufferReturnItem(ring, item);
        }
        if (esp_timer_get_time() - last_flush > 1000000) {
            fflush(out);
            fsync(fileno(out));  // FAT updates the size only here or at fclose: a reset keeps what was written
            last_flush = esp_timer_get_time();
        }
        if (stopping && !item) {
            fclose(out);
            out = NULL;
            vTaskDelete(NULL);
        }
    }
}

static bool open_capture(void) {
    mkdir("/sd/pcap", 0777);
    for (int i = 1; i < 1000; i++) {
        struct stat st;
        snprintf(path, sizeof(path), "/sd/pcap/capture-%03d.pcap", i);
        if (stat(path, &st) != 0) break;
    }
    out = fopen(path, "wb");
    if (!out) return false;
    setvbuf(out, NULL, _IOFBF, 32 * 1024);
    // pcap global header: microseconds, version 2.4, snaplen 4096, LINKTYPE_IEEE802_11 (105)
    const uint32_t head[] = {0xa1b2c3d4, 0x00040002, 0, 0, 4096, 105};
    fwrite(head, 1, sizeof(head), out);
    return true;
}

static void draw(const char* status) {
    pax_background(&fb, 0xFF101820);
    char line[96];
    int  y = 20;
#define LINE(size, col, ...)                                                   \
    do {                                                                       \
        snprintf(line, sizeof(line), __VA_ARGS__);                             \
        pax_draw_text(&fb, col, pax_font_sky_mono, size, 20, y, line);         \
        y += size + 10;                                                        \
    } while (0)
    LINE(28, 0xFFFFD040, "Wi-Fi pcap");
    if (status) {
        LINE(18, 0xFFFF6060, "%s", status);
    } else {
        LINE(18, 0xFFE0E0E0, "%s", path);
        LINE(18, 0xFFE0E0E0, "channel %d  %s", channel, hopping ? "(hopping 1-13)" : "(fixed)");
        y += 10;
        LINE(18, 0xFFE0E0E0, "mgmt %" PRIu32 "  ctrl %" PRIu32 "  data %" PRIu32, frames[0], frames[1], frames[2]);
        LINE(18, 0xFFE0E0E0, "misc (no content) %" PRIu32, frames[3]);
        LINE(18, 0xFFE0E0E0, "written %" PRIu32 " frames, %.1f KB", written, bytes / 1024.0);
        LINE(18, 0xFFE0E0E0, "lost on the C6 %" PRIu32 ", here %" PRIu32, lost_c6, dropped_here);
        y += 10;
        LINE(14, 0xFF90A0B0, "left/right: fixed channel   enter: hop");
        LINE(14, 0xFF90A0B0, "F1 / Esc: save and back");
    }
    bsp_display_blit(0, 0, h_res, v_res, pax_buf_get_pixels(&fb));
}

void app_main(void) {
    bsp_configuration_t config = {.display = {.requested_color_format = BSP_DISPLAY_COLOR_FORMAT_24_888RGB, .num_fbs = 1}};
    ESP_ERROR_CHECK(bsp_device_initialize(&config));
    bsp_display_color_format_t format;
    bsp_display_endianness_t   endian;
    ESP_ERROR_CHECK(bsp_display_get_parameters(&h_res, &v_res, &format, &endian));
    pax_buf_init(&fb, NULL, h_res, v_res, format == BSP_DISPLAY_COLOR_FORMAT_16_565RGB ? PAX_BUF_16_565RGB : PAX_BUF_24_888RGB);
    pax_buf_reversed(&fb, endian == BSP_DISPLAY_ENDIAN_BIG);
    switch (bsp_display_get_default_rotation()) {
        case BSP_DISPLAY_ROTATION_90: pax_buf_set_orientation(&fb, PAX_O_ROT_CCW); break;
        case BSP_DISPLAY_ROTATION_180: pax_buf_set_orientation(&fb, PAX_O_ROT_HALF); break;
        case BSP_DISPLAY_ROTATION_270: pax_buf_set_orientation(&fb, PAX_O_ROT_CW); break;
        default: break;
    }
    bsp_display_set_backlight_brightness(100);
    QueueHandle_t input;
    ESP_ERROR_CHECK(bsp_input_get_queue(&input));
    draw("starting...");

    nvs_flash_init();
    if (bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd") != ESP_OK || !open_capture()) {
        draw("no SD card (or it cannot be written)");
        ESP_LOGE(TAG, "no SD card");
        vTaskDelay(pdMS_TO_TICKS(5000));
        bsp_device_restart_to_launcher();
    }
    ring = xRingbufferCreateWithCaps(RING_BYTES, RINGBUF_TYPE_NOSPLIT, MALLOC_CAP_SPIRAM);
    xTaskCreate(writer, "pcap_writer", 4096, NULL, 5, NULL);

    bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_APPLICATION);
    if (wifi_remote_initialize() != ESP_OK || wifi_connection_init_stack() != ESP_OK) {
        draw("the radio (C6) does not answer");
        vTaskDelay(pdMS_TO_TICKS(5000));
        bsp_device_restart_to_launcher();
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_err_t res = why_sniffer_start(WHY_SNIFFER_FILTER_ALL, WHY_SNIFFER_WHOLE_FRAMES, channel, on_frame, NULL);
    ESP_LOGI(TAG, "sniffer: %s, writing %s", esp_err_to_name(res), path);
    if (res != ESP_OK) {
        draw("this C6 firmware has no sniffer: update it with the web flasher");
        vTaskDelay(pdMS_TO_TICKS(5000));
        bsp_device_restart_to_launcher();
    }

    int64_t next_hop = esp_timer_get_time(), next_draw = 0, next_log = 0;
    for (;;) {
        bsp_input_event_t ev;
        if (xQueueReceive(input, &ev, pdMS_TO_TICKS(20)) == pdTRUE && ev.type == INPUT_EVENT_TYPE_NAVIGATION &&
            ev.args_navigation.state) {
            switch (ev.args_navigation.key) {
                case BSP_INPUT_NAVIGATION_KEY_LEFT:
                    hopping = false, channel = channel > 1 ? channel - 1 : 13;
                    why_sniffer_set_channel(channel);
                    break;
                case BSP_INPUT_NAVIGATION_KEY_RIGHT:
                    hopping = false, channel = channel < 13 ? channel + 1 : 1;
                    why_sniffer_set_channel(channel);
                    break;
                case BSP_INPUT_NAVIGATION_KEY_RETURN: hopping = true; break;
                case BSP_INPUT_NAVIGATION_KEY_F1:
                case BSP_INPUT_NAVIGATION_KEY_ESC:
                    why_sniffer_stop();
                    stopping = true;
                    draw("saving...");
                    while (out) vTaskDelay(pdMS_TO_TICKS(50));
                    ESP_LOGI(TAG, "saved %s: %" PRIu32 " frames", path, written);
                    bsp_device_restart_to_launcher();
                    break;
                default: break;
            }
        }
        int64_t now = esp_timer_get_time();
        if (hopping && now >= next_hop) {
            channel = channel < 13 ? channel + 1 : 1;
            why_sniffer_set_channel(channel);
            next_hop = now + HOP_MS * 1000;
        }
        lost_c6 += why_sniffer_lost();
        if (now >= next_draw) {
            draw(NULL);
            next_draw = now + 500000;
        }
        if (now >= next_log) {
            ESP_LOGI(TAG, "ch %d: mgmt %" PRIu32 " ctrl %" PRIu32 " data %" PRIu32 " misc %" PRIu32
                          ", written %" PRIu32 " (%.1f KB), lost C6 %" PRIu32 " here %" PRIu32,
                     channel, frames[0], frames[1], frames[2], frames[3], written, bytes / 1024.0, lost_c6,
                     dropped_here);
            next_log = now + 5000000;
        }
    }
}
