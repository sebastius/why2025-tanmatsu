// SDR for the WHY2025 badge: starts ESPARGOS esp-sdr on the C6 (tools/c6-sdr) and shows a spectrum and waterfall of
// the 2.4 GHz band from its on-chip FFTs. PC mode passes esp-sdr on to the side USB-C port at 1 Mbaud, for the
// ESPARGOS viewer (https://espargos.net/espsdr/app/) and tools on a computer. Receive only, about 1.95 to 2.5 GHz.
// F1 or Esc goes back to the launcher, which resets the C6; esp-sdr has already made ESP-Hosted the next boot.
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "bsp/power.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_rom_crc.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"
#include "pax_fonts.h"
#include "pax_gfx.h"
#include "pax_text.h"
#include "why_sdr.h"
#include "wifi_remote.h"

extern int esp_hosted_connect_to_slave(void);
extern int esp_hosted_deinit(void);

#define C6_UART   UART_NUM_1
#define HOST_UART UART_NUM_0
#define C6_RX     15  // from the C6's U0TXD
#define C6_TX     16  // to the C6's U0RXD
#define BAUD      1000000

static pax_buf_t fb;
static size_t    h_res, v_res;
static int       rotation;

// ---- esp-sdr link on UART1 ----
static bool read_line(char* out, size_t size, int timeout_ms) {
    size_t  n        = 0;
    int64_t deadline = esp_timer_get_time() + timeout_ms * 1000LL;
    while (esp_timer_get_time() < deadline && n + 1 < size) {
        uint8_t c;
        if (uart_read_bytes(C6_UART, &c, 1, pdMS_TO_TICKS(20)) != 1) continue;
        if (c == '\n') break;
        if (c != '\r') out[n++] = c;
    }
    out[n] = 0;
    return n > 0;
}

static bool command(const char* cmd, char* reply, size_t size) {
    uart_write_bytes(C6_UART, cmd, strlen(cmd));
    uart_write_bytes(C6_UART, "\n", 1);
    return read_line(reply, size, 1500);
}

// Throws away everything up to our nonce, for a clean start after a run or PC mode
static bool resync(void) {
    for (int attempt = 0; attempt < 10; attempt++) {
        char cmd[24], want[24], got[96];
        int  nonce = (int)(esp_timer_get_time() & 0xFFFF) + attempt;
        snprintf(cmd, sizeof(cmd), "SYNC %d\n", nonce);
        snprintf(want, sizeof(want), "SYNC %d", nonce);
        uart_write_bytes(C6_UART, cmd, strlen(cmd));
        int64_t deadline = esp_timer_get_time() + 1500000;
        while (esp_timer_get_time() < deadline) {
            if (read_line(got, sizeof(got), 300) && strcmp(got, want) == 0) return true;
        }
    }
    return false;
}

// ---- spectrum state ----
#define BINS     256
#define SPEC_Y   60
#define SPEC_H   200
#define LABEL_Y  (SPEC_Y + SPEC_H + 4)
#define WF_Y     (LABEL_Y + 24)
#define WF_H     404
#define ROW_US   40000  // one waterfall row per 40 ms

static const int    rates_hz[]   = {80000000, 40000000, 16000000};
static const int    rate_codes[] = {0, 1, 6};
static int          rate_index   = 0;
static int          centre_mhz   = 2442;
static int          offset       = 0;  // colour range offset, in codes (0.5 dB)
static uint8_t      waterfall[WF_H][BINS];
static int          wf_head;  // newest row
static uint8_t      row_max[BINS];
static float        average[BINS];
static uint8_t      peak[BINS];
static bool         row_started;
static int64_t      row_start;
static uint32_t     frames, bad_frames;
static bool         wf_reset;
static volatile int wanted_mhz = 2442, wanted_rate = 0, wanted_gain = 40;  // gain < 0: the chip's AGC
static volatile bool pc_mode, pc_active;
static volatile uint64_t to_pc, from_pc;
static SemaphoreHandle_t state_lock;

// Natural FFT order to left-to-right frequency (the samples are (I, -Q), so the axis is reversed)
static inline int bin_for_column(int d) {
    int o = d - BINS / 2;
    return o <= 0 ? -o : BINS - o;
}

static void take_frame(const uint8_t* codes) {
    xSemaphoreTake(state_lock, portMAX_DELAY);
    frames++;
    for (int d = 0; d < BINS; d++) {
        uint8_t c = codes[bin_for_column(d)];
        if (!row_started || c > row_max[d]) row_max[d] = c;
        average[d] = average[d] * 0.97f + c * 0.03f;
        if (c > peak[d]) peak[d] = c;
    }
    if (!row_started) {
        row_started = true;
        row_start   = esp_timer_get_time();
    } else if (esp_timer_get_time() - row_start >= ROW_US) {
        wf_head = (wf_head + 1) % WF_H;
        memcpy(waterfall[wf_head], row_max, BINS);
        row_started = false;
    }
    xSemaphoreGive(state_lock);
}

// Reads SPC1 frames until the SPECEND line
static void spec_run(void) {
    static uint8_t buf[4096];
    size_t         len = 0;
    int64_t        end = esp_timer_get_time() + 3000000;
    while (esp_timer_get_time() < end) {
        int n = uart_read_bytes(C6_UART, buf + len, sizeof(buf) - len, pdMS_TO_TICKS(20));
        if (n > 0) len += n;
        for (;;) {
            uint8_t* f = memmem(buf, len, "SPC1", 4);
            uint8_t* e = memmem(buf, len, "SPECEND", 7);
            if (e && (!f || e < f)) {
                if (memchr(e, '\n', len - (e - buf))) return;
                break;
            }
            if (!f) {
                if (len > 7) {  // keep a possible partial tag
                    memmove(buf, buf + len - 7, 7);
                    len = 7;
                }
                break;
            }
            size_t at = f - buf;
            if (len - at < 28) {
                memmove(buf, f, len - at);
                len -= at;
                break;
            }
            size_t bins = (size_t)1 << f[26];
            if (bins > 2048) {  // not a frame: skip the tag
                memmove(buf, f + 4, len - at - 4);
                len -= at + 4;
                continue;
            }
            size_t total = 28 + bins + 4;
            if (len - at < total) {
                memmove(buf, f, len - at);
                len -= at;
                break;
            }
            uint32_t crc;
            memcpy(&crc, f + 28 + bins, 4);
            if (bins == BINS && esp_rom_crc32_le(0, f, 28 + bins) == crc) {
                take_frame(f + 28);
            } else {
                bad_frames++;
            }
            memmove(buf, f + total, len - at - total);
            len -= at + total;
        }
    }
}

static void forward(uart_port_t from, uart_port_t to, volatile uint64_t* count) {
    static uint8_t buf[2][2048];
    uint8_t*       b     = buf[from == C6_UART];
    size_t         avail = 0;
    uart_get_buffered_data_len(from, &avail);
    if (!avail) return;
    int n = uart_read_bytes(from, b, avail > sizeof(buf[0]) ? sizeof(buf[0]) : avail, 0);
    if (n > 0) {
        uart_write_bytes(to, b, n);
        *count += n;
    }
}

static void radio_task(void* arg) {
    char reply[96], cmd[64];
    int  tuned_mhz = 0, tuned_rate = -1, tuned_gain = -100;
    for (;;) {
        if (pc_mode) {
            // The console port becomes esp-sdr's: no logging on it, and its speed
            esp_log_level_set("*", ESP_LOG_NONE);
            uart_wait_tx_done(HOST_UART, pdMS_TO_TICKS(200));
            uart_set_baudrate(HOST_UART, BAUD);
            uart_flush_input(HOST_UART);
            command("GAIN HARDWARE", reply, sizeof(reply));  // the computer starts from the chip's defaults
            tuned_gain = -100;
            pc_active  = true;
            while (pc_mode) {
                forward(C6_UART, HOST_UART, &to_pc);
                forward(HOST_UART, C6_UART, &from_pc);
                vTaskDelay(1);
            }
            uart_write_bytes(C6_UART, "RELEASE\n", 8);
            vTaskDelay(pdMS_TO_TICKS(200));
            resync();
            uart_wait_tx_done(HOST_UART, pdMS_TO_TICKS(200));
            uart_set_baudrate(HOST_UART, 115200);
            esp_log_level_set("*", ESP_LOG_INFO);
            tuned_mhz  = 0;
            tuned_gain = -100;
            pc_active  = false;
        }
        if (wanted_gain != tuned_gain) {
            if (wanted_gain < 0) snprintf(cmd, sizeof(cmd), "GAIN HARDWARE");
            else snprintf(cmd, sizeof(cmd), "GAIN MANUAL %d", wanted_gain);
            command(cmd, reply, sizeof(reply));
            ESP_LOGI("sdr", "%s: %s", cmd, reply);
            tuned_gain = wanted_gain;
        }
        if (wanted_mhz != tuned_mhz || wanted_rate != tuned_rate) {
            snprintf(cmd, sizeof(cmd), "FREQ %d", wanted_mhz);
            if (command(cmd, reply, sizeof(reply))) tuned_mhz = wanted_mhz;
            tuned_rate = wanted_rate;
            xSemaphoreTake(state_lock, portMAX_DELAY);
            memset(waterfall, 0, sizeof(waterfall));
            wf_reset = true;
            memset(peak, 0, sizeof(peak));
            for (int i = 0; i < BINS; i++) average[i] = 0;
            row_started = false;
            xSemaphoreGive(state_lock);
        }
        snprintf(cmd, sizeof(cmd), "SPEC 500 1 1 1 %d %d", rate_codes[tuned_rate], BINS);  // max detector: bursts show
        if (!command(cmd, reply, sizeof(reply)) || strncmp(reply, "SPEC ", 5) != 0) {
            resync();
            continue;
        }
        spec_run();
    }
}

// ---- drawing ----
static inline void put(int x, int y, uint32_t rgb) {
    int px = x, py = y;
    switch (rotation) {
        case BSP_DISPLAY_ROTATION_90: px = y; py = v_res - 1 - x; break;
        case BSP_DISPLAY_ROTATION_180: px = h_res - 1 - x; py = v_res - 1 - y; break;
        case BSP_DISPLAY_ROTATION_270: px = h_res - 1 - y; py = x; break;
        default: break;
    }
    uint8_t* p = (uint8_t*)pax_buf_get_pixels(&fb) + ((size_t)py * h_res + px) * 3;
    p[0] = rgb; p[1] = rgb >> 8; p[2] = rgb >> 16;
}

// Black logical rows y0..y1-1 (with the 90 degree panel: a memset per physical row)
static void clear_rows(int y0, int y1) {
    if (rotation != BSP_DISPLAY_ROTATION_90) {
        pax_draw_rect(&fb, 0xFF000000, 0, y0, pax_buf_get_width(&fb), y1 - y0);
        return;
    }
    uint8_t* pixels = (uint8_t*)pax_buf_get_pixels(&fb);
    for (size_t py = 0; py < v_res; py++) memset(pixels + (py * h_res + y0) * 3, 0, (y1 - y0) * 3);
}

static uint32_t palette[256];
static int64_t  t_parts[3];

static void make_palette(void) {
    // black, blue, cyan, yellow, red, white
    static const uint8_t stops[][3] = {{0, 0, 0}, {0, 0, 160}, {0, 180, 255}, {255, 230, 0}, {255, 40, 0}, {255, 255, 255}};
    for (int i = 0; i < 256; i++) {
        float f = i / 255.0f * 5;
        int   s = f >= 5 ? 4 : (int)f;
        float w = f - s;
        uint8_t r = stops[s][0] + (stops[s + 1][0] - stops[s][0]) * w, g = stops[s][1] + (stops[s + 1][1] - stops[s][1]) * w,
                b = stops[s][2] + (stops[s + 1][2] - stops[s][2]) * w;
        palette[i] = 0xFF000000 | r << 16 | g << 8 | b;
    }
}

static int floor_code(void) {  // the 20th percentile of the average: the noise floor
    uint8_t sorted[BINS];
    for (int i = 0; i < BINS; i++) sorted[i] = average[i];
    for (int i = 1; i < BINS; i++) {
        uint8_t v = sorted[i];
        int     j = i - 1;
        while (j >= 0 && sorted[j] > v) { sorted[j + 1] = sorted[j]; j--; }
        sorted[j + 1] = v;
    }
    return sorted[BINS / 5];
}

// pax text on the turned framebuffer is slow (about 60 ms a line): draw it in an upright strip, copy it turned
static pax_buf_t strip;
static uint32_t  text_background = 0xFF000000;

// Rendered lines are kept per place: the same text at the same spot is only copied again
typedef struct {
    int      x, y, size, w, h;
    uint32_t col, bg;
    char     s[100];
    uint8_t* px;
} text_cache_t;
static text_cache_t cache[40];

static void text(int x, int y, int size, uint32_t col, const char* s) {
    if (rotation != BSP_DISPLAY_ROTATION_90) {
        pax_draw_text(&fb, col, pax_font_sky_mono, size, x, y, s);
        return;
    }
    text_cache_t* c = NULL;
    for (int i = 0; i < 40 && !c; i++) {
        if (cache[i].px && cache[i].x == x && cache[i].y == y) c = &cache[i];
    }
    if (c && (c->size != size || c->col != col || c->bg != text_background || strcmp(c->s, s) != 0)) {
        free(c->px);
        c->px = NULL;
    } else if (!c) {
        for (int i = 0; i < 40 && !c; i++) {
            if (!cache[i].px) c = &cache[i];
        }
        if (!c) {  // full: forget everything
            for (int i = 0; i < 40; i++) {
                free(cache[i].px);
                cache[i].px = NULL;
            }
            c = &cache[0];
        }
    }
    int W = pax_buf_get_width(&fb), H = pax_buf_get_height(&fb);
    if (!c->px) {
        pax_vec2f dims = pax_text_size(pax_font_sky_mono, size, s);
        int       w = dims.x + 1, h = dims.y + 1;
        if (w > pax_buf_get_width(&strip)) w = pax_buf_get_width(&strip);
        if (h > pax_buf_get_height(&strip)) h = pax_buf_get_height(&strip);
        if (x + w > W) w = W - x;
        if (y + h > H) h = H - y;
        if (w <= 0 || h <= 0) return;
        pax_draw_rect(&strip, text_background, 0, 0, w, h);
        pax_draw_text(&strip, col, pax_font_sky_mono, size, 0, 0, s);
        c->px = heap_caps_malloc((size_t)w * h * 3, MALLOC_CAP_SPIRAM);
        if (!c->px) return;
        const uint8_t* src = pax_buf_get_pixels(&strip);
        int            sw  = pax_buf_get_width(&strip);
        for (int ty = 0; ty < h; ty++) memcpy(c->px + (size_t)ty * w * 3, src + (size_t)ty * sw * 3, w * 3);
        *c = (text_cache_t){.x = x, .y = y, .size = size, .w = w, .h = h, .col = col, .bg = text_background, .px = c->px};
        strlcpy(c->s, s, sizeof(c->s));
    }
    uint8_t* pixels = (uint8_t*)pax_buf_get_pixels(&fb);
    for (int tx = 0; tx < c->w; tx++) {
        uint8_t*       p   = pixels + ((size_t)(v_res - 1 - (x + tx)) * h_res + y) * 3;
        const uint8_t* src = c->px + tx * 3;
        for (int ty = 0; ty < c->h; ty++, p += 3, src += c->w * 3) memcpy(p, src, 3);
    }
}

static void draw_pc(void) {
    char line[96];
    pax_background(&fb, 0xFF101820);
    text_background = 0xFF101820;
    text(20, 20, 28, 0xFFFFD040, "SDR: PC mode");
    text(20, 70, 18, 0xFFE0E0E0, "Side USB-C port, 1 Mbaud:");
    text(20, 100, 18, 0xFFE0E0E0, "espargos.net/espsdr/app");
    text(20, 130, 18, 0xFFE0E0E0, "(choose 1 Mbaud there)");
    snprintf(line, sizeof(line), "to the computer   %.1f KB", to_pc / 1024.0);
    text(20, 180, 18, 0xFFE0E0E0, line);
    snprintf(line, sizeof(line), "from the computer %" PRIu64 " bytes", from_pc);
    text(20, 210, 18, 0xFFE0E0E0, line);
    text(20, 680, 16, 0xFF90A0B0, "Enter: back to the waterfall   F1/Esc: quit");
    bsp_display_blit(0, 0, h_res, v_res, pax_buf_get_pixels(&fb));
    text_background = 0xFF000000;
}

static void draw(void) {
    const int W = pax_buf_get_width(&fb);
    char      line[96];
    clear_rows(0, WF_Y);  // the waterfall in between keeps its pixels and only scrolls
    clear_rows(WF_Y + WF_H, pax_buf_get_height(&fb));
    int64_t tc = esp_timer_get_time();
    xSemaphoreTake(state_lock, portMAX_DELAY);
    // range: from just under the noise floor to just over the strongest recent peak (at least 30 dB)
    int lo = floor_code() - 6, top = 0;
    for (int d = 0; d < BINS; d++) if (peak[d] > top) top = peak[d];
    static float range_f = 100;
    range_f   = range_f * 0.9f + (top + 6 - lo) * 0.1f;
    int range = range_f < 60 ? 60 : (int)range_f;
    lo += offset;
    float span  = rates_hz[rate_index] / 1e6f;
    float left  = centre_mhz - span / 2;

    if (wanted_gain < 0) snprintf(line, sizeof(line), "SDR  %d MHz  +/- %.0f MHz  gain AGC", centre_mhz, span / 2);
    else snprintf(line, sizeof(line), "SDR  %d MHz  +/- %.0f MHz  gain %d", centre_mhz, span / 2, wanted_gain);
    text(10, 8, 20, 0xFFFFD040, line);
    static uint32_t rate_shown, frames_then;
    static int64_t  then;
    if (esp_timer_get_time() - then >= 1000000) {
        rate_shown  = (frames - frames_then) * 1000000LL / (esp_timer_get_time() - then + 1);
        frames_then = frames;
        then        = esp_timer_get_time();
    }
    snprintf(line, sizeof(line), "%" PRIu32 " spectra/s", rate_shown);
    text(560, 12, 14, 0xFF90A0B0, line);
    text(10, 34, 14, 0xFF90A0B0, "Receive only (esp-sdr on the C6). Max hold per row, dB relative.");

    // grid: every 10 dB (20 codes)
    for (int c = 0; c <= range; c += 20) {
        int y = SPEC_Y + SPEC_H - 1 - c * (SPEC_H - 1) / range;
        pax_draw_line(&fb, 0xFF202830, 0, y, W - 1, y);
    }
    // Wi-Fi channels 1-14 and their centres
    for (int ch = 1; ch <= 14; ch++) {
        float f = ch == 14 ? 2484 : 2407 + 5 * ch;
        int   x = (f - left) / span * W;
        if (x < 0 || x >= W) continue;
        pax_draw_line(&fb, ch == 1 || ch == 6 || ch == 11 ? 0xFF405060 : 0xFF283038, x, SPEC_Y, x, SPEC_Y + SPEC_H);
        snprintf(line, sizeof(line), "%d", ch);
        text(x - (ch >= 10 ? 8 : 4), LABEL_Y, 16, 0xFFB0C0D0, line);
    }
    // spectrum: average (green) and decaying peak (orange)
    int prev_a = -1, prev_p = -1;
    for (int x = 0; x < W; x++) {
        int d  = x * BINS / W;
        int ya = SPEC_Y + SPEC_H - 1 - (int)((average[d] - lo) * (SPEC_H - 1) / range);
        int yp = SPEC_Y + SPEC_H - 1 - (int)((peak[d] - lo) * (SPEC_H - 1) / range);
        if (ya < SPEC_Y) ya = SPEC_Y;
        if (ya >= SPEC_Y + SPEC_H) ya = SPEC_Y + SPEC_H - 1;
        if (yp < SPEC_Y) yp = SPEC_Y;
        if (yp >= SPEC_Y + SPEC_H) yp = SPEC_Y + SPEC_H - 1;
        if (prev_p >= 0) pax_draw_line(&fb, 0xFFFF9020, x - 1, prev_p, x, yp);
        if (prev_a >= 0) pax_draw_line(&fb, 0xFF40FF80, x - 1, prev_a, x, ya);
        prev_a = ya;
        prev_p = yp;
    }
    for (int d = 0; d < BINS; d++) peak[d] = peak[d] > average[d] + 1 ? peak[d] - 1 : average[d];

    int64_t t1 = esp_timer_get_time();
    // waterfall, newest row on top; its colours are fixed per row when drawn
    uint32_t colour_of[256];
    for (int c = 0; c < 256; c++) {
        int v        = (c - lo) * 255 / range;
        colour_of[c] = palette[v < 0 ? 0 : v > 255 ? 255 : v];
    }
    colour_of[0] = 0xFF000000;  // rows not received yet
    uint8_t*   pixels = (uint8_t*)pax_buf_get_pixels(&fb);
    static int drawn_head = -1;
    int        fresh      = drawn_head < 0 ? WF_H : (wf_head - drawn_head + WF_H) % WF_H;
    if (wf_reset) {
        fresh    = WF_H;
        wf_reset = false;
    }
    drawn_head = wf_head;
    if (rotation == BSP_DISPLAY_ROTATION_90) {
        // logical row y is physical column y, logical x is physical row v_res-1-x: per physical row, move the
        // old rows down and colour only the new ones (old rows keep the colours they were drawn with)
        for (int x = 0; x < W; x++) {
            int      d = x * BINS / W;
            uint8_t* p = pixels + ((size_t)(v_res - 1 - x) * h_res + WF_Y) * 3;
            if (fresh < WF_H) memmove(p + fresh * 3, p, (WF_H - fresh) * 3);
            int r = wf_head;
            for (int n = 0; n < fresh; n++) {
                uint32_t c = colour_of[waterfall[r][d]];
                p[0] = c; p[1] = c >> 8; p[2] = c >> 16;
                p += 3;
                if (--r < 0) r = WF_H - 1;
            }
        }
    } else {
        for (int r = 0; r < WF_H; r++) {
            const uint8_t* row = waterfall[(wf_head - r + WF_H) % WF_H];
            for (int x = 0; x < W; x++) put(x, WF_Y + r, colour_of[row[x * BINS / W]]);
        }
    }
    xSemaphoreGive(state_lock);

    snprintf(line, sizeof(line), "L/R tune  U/D span  [ ] gain  A AGC  +/- colours  Enter PC  Esc quit");
    text(6, WF_Y + WF_H + 4, 13, 0xFF90A0B0, line);
    int64_t t2 = esp_timer_get_time();
    bsp_display_blit(0, 0, h_res, v_res, pax_buf_get_pixels(&fb));
    t_parts[0] = t1 - tc;
    t_parts[1] = t2 - t1;
    t_parts[2] = esp_timer_get_time() - t2;
}

static void fail(const char* why) {
    pax_background(&fb, 0xFF101820);
    text_background = 0xFF101820;
    text(20, 20, 24, 0xFFFF6060, why);
    bsp_display_blit(0, 0, h_res, v_res, pax_buf_get_pixels(&fb));
    vTaskDelay(pdMS_TO_TICKS(6000));
    bsp_device_restart_to_launcher();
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
    rotation = bsp_display_get_default_rotation();
    pax_buf_init(&strip, NULL, 720, 40, PAX_BUF_24_888RGB);
    pax_buf_reversed(&strip, endian == BSP_DISPLAY_ENDIAN_BIG);
    pax_background(&fb, 0xFF101820);
    text_background = 0xFF101820;
    text(20, 20, 24, 0xFFE0E0E0, "Starting esp-sdr on the C6...");
    text_background = 0xFF000000;
    bsp_display_blit(0, 0, h_res, v_res, pax_buf_get_pixels(&fb));

    nvs_flash_init();
    bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_APPLICATION);
    esp_err_t res = wifi_remote_initialize();
    if (res == ESP_OK) res = esp_hosted_connect_to_slave() == 0 ? ESP_OK : ESP_FAIL;
    if (res == ESP_OK) res = why_sdr_boot();
    ESP_LOGI("sdr", "esp-sdr on the C6: %s", esp_err_to_name(res));
    if (res != ESP_OK) {
        fail(res == ESP_ERR_NOT_FOUND || res == ESP_ERR_NOT_SUPPORTED ? "This C6 firmware has no esp-sdr: update it with the web flasher"
                                                                      : "The radio (C6) does not answer");
    }
    esp_hosted_deinit();
    vTaskDelay(pdMS_TO_TICKS(1500));  // the C6 restarts into esp-sdr

    uart_config_t uc = {.baud_rate = BAUD, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
                        .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_DEFAULT};
    uart_driver_install(C6_UART, 16384, 16384, 0, NULL, 0);
    uart_param_config(C6_UART, &uc);
    uart_set_pin(C6_UART, C6_TX, C6_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    // Is esp-sdr there? Ask it once before the console port becomes its own
    bool found = false;
    for (int i = 0; i < 20 && !found; i++) {
        uart_flush_input(C6_UART);
        uart_write_bytes(C6_UART, "INFO\n", 5);
        char reply[64] = {0};
        int  n         = uart_read_bytes(C6_UART, reply, sizeof(reply) - 1, pdMS_TO_TICKS(250));
        found          = n > 0 && strstr(reply, "SDR") != NULL;
        ESP_LOGI("sdr", "INFO: %d bytes %.40s", n, n > 0 ? reply : "");
    }
    if (!found) {
        fail("esp-sdr does not answer on the C6");
    }
    if (!uart_is_driver_installed(HOST_UART)) uart_driver_install(HOST_UART, 16384, 16384, 0, NULL, 0);
    state_lock = xSemaphoreCreateMutex();
    make_palette();
    resync();
    xTaskCreate(radio_task, "sdr_radio", 6144, NULL, 10, NULL);

    int64_t next_draw = 0;
    for (;;) {
        bsp_input_event_t ev;
        if (xQueueReceive(input, &ev, pdMS_TO_TICKS(10)) == pdTRUE) {
            if (ev.type == INPUT_EVENT_TYPE_NAVIGATION && ev.args_navigation.state) {
                switch (ev.args_navigation.key) {
                    case BSP_INPUT_NAVIGATION_KEY_F1:
                    case BSP_INPUT_NAVIGATION_KEY_ESC: bsp_device_restart_to_launcher(); break;
                    case BSP_INPUT_NAVIGATION_KEY_LEFT: if (!pc_mode && centre_mhz > 1960) centre_mhz -= 5; break;
                    case BSP_INPUT_NAVIGATION_KEY_RIGHT: if (!pc_mode && centre_mhz < 2500) centre_mhz += 5; break;
                    case BSP_INPUT_NAVIGATION_KEY_UP: if (!pc_mode && rate_index > 0) rate_index--; break;
                    case BSP_INPUT_NAVIGATION_KEY_DOWN: if (!pc_mode && rate_index < 2) rate_index++; break;
                    case BSP_INPUT_NAVIGATION_KEY_RETURN: pc_mode = !pc_mode; break;
                    default: break;
                }
                wanted_mhz  = centre_mhz;
                wanted_rate = rate_index;
            } else if (ev.type == INPUT_EVENT_TYPE_KEYBOARD) {
                char c = ev.args_keyboard.ascii;
                if (c == '+' || c == '=') offset += 4;
                if (c == '-') offset -= 4;
                if (c == ']' && wanted_gain >= 0 && wanted_gain < 79) wanted_gain = wanted_gain + 4 > 79 ? 79 : wanted_gain + 4;
                if (c == '[' && wanted_gain > 0) wanted_gain = wanted_gain < 4 ? 0 : wanted_gain - 4;
                if (c == 'a' || c == 'A') wanted_gain = wanted_gain < 0 ? 40 : -1;
            }
        }
        // "SHOT" on the console (115200) sends the framebuffer, for documentation screenshots
        if (!pc_mode && !pc_active) {
            static char got[4];
            uint8_t     c;
            while (uart_read_bytes(HOST_UART, &c, 1, 0) == 1) {
                memmove(got, got + 1, 3);
                got[3] = c;
                if (memcmp(got, "SHOT", 4) == 0) {
                    xSemaphoreTake(state_lock, portMAX_DELAY);
                    printf("\nSHOTBEGIN %u %u\n", (unsigned)h_res, (unsigned)v_res);
                    fflush(stdout);
                    uart_write_bytes(HOST_UART, pax_buf_get_pixels(&fb), h_res * v_res * 3);
                    uart_wait_tx_done(HOST_UART, portMAX_DELAY);
                    printf("\nSHOTEND\n");
                    xSemaphoreGive(state_lock);
                }
            }
        }
        static int64_t next_log;
        if (!pc_mode && !pc_active && esp_timer_get_time() >= next_log) {
            ESP_LOGI("sdr", "%d MHz, %" PRIu32 " spectra, %" PRIu32 " bad, draw %lld+%lld+%lld ms, free internal %u", centre_mhz,
                     frames, bad_frames, t_parts[0] / 1000, t_parts[1] / 1000, t_parts[2] / 1000,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
            next_log = esp_timer_get_time() + 5000000;
        }
        if (esp_timer_get_time() >= next_draw) {
            int64_t t0 = esp_timer_get_time();
            if (pc_mode || pc_active) draw_pc(); else draw();
            static int64_t worst;
            if (esp_timer_get_time() - t0 > worst) {
                worst = esp_timer_get_time() - t0;
                ESP_LOGI("sdr", "draw %lld ms (parts %lld %lld %lld ms)", worst / 1000, t_parts[0] / 1000, t_parts[1] / 1000, t_parts[2] / 1000);
            }
            next_draw = esp_timer_get_time() + (pc_mode ? 1000000 : 50000);
        }
    }
}
