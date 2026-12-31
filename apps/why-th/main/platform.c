#include "sdkconfig.h"
// The badge side of thsdl for CorsixTH: the picture (640x480, scaled by the PPA to the panel), the
// keyboard (with a mouse on the keys), and the sound (I2S). SPDX-License-Identifier: MIT
//
// The mouse pointer is not part of the game's frames: an input task moves it 100 times a second and the
// present task draws it over the newest frame, so it moves smoothly however slow the game draws.
//
// A USB mouse (or keyboard) on the bottom USB-C port works as on a PC; a hub needs its own power.
// Mouse on the keys, while no text box has the keyboard:
//   arrow keys   move the pointer (faster while held)
//   Enter        left button          Backspace   right button
//   Tanmatsu: the left and right part of the space bar are the left and right button as well
//   Fn + arrows  the arrow keys themselves (scroll the hospital)
// Fn + Esc goes back to the launcher.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "bsp/audio.h"
#include "bsp/device.h"
#include "bsp/display.h"
#include "badge_hid_host.h"
#include "bsp/input.h"
#include "bsp/power.h"
#include "driver/i2s_common.h"
#include "driver/ppa.h"
#include "esp_async_memcpy.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "platform.h"
#include "thsdl_platform.h"

static const char *TAG = "th-platform";

uint32_t thsdl_platform_ticks(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

void thsdl_platform_sleep(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms ? ms : 1)); }

// ---------------------------------------------------------------- picture

static size_t                   panel_w, panel_h;
static uint16_t                *fb[2];
static int                      fb_back;
static int                      fb_geometry[2];
static int                      geometry = 1;
static ppa_client_handle_t      ppa_srm, ppa_fill, ppa_fill_game;  // the last: the game task's own
static ppa_srm_rotation_angle_t rotation = PPA_SRM_ROTATION_ANGLE_0;
static TaskHandle_t             present_task;
// Three game frames: the one the PPA scales (shown), the newest finished one (pending, -1: none) and the one
// the game draws in. No copies.
static uint16_t         *pics[3];
static int               pic_w, pic_h;
static int               pic_shown = -1, pic_pending = -1, pic_writing = -1;
static SemaphoreHandle_t pic_lock;
static uint32_t          frames, fps_t0;
static volatile bool     cursor_dirty;
static float             ptr_x = 320, ptr_y = 240;  // the pointer, in game pixels

// The game's cursor image (under pic_lock), and what it covers in the frame it was drawn in.
#define CUR_MAX 64
static uint16_t cur_px[CUR_MAX * CUR_MAX], under[CUR_MAX * CUR_MAX];
static uint8_t  cur_a[CUR_MAX * CUR_MAX];
static int      cur_w, cur_h, cur_hx, cur_hy;
static int      under_pic = -1, under_x, under_y, under_w, under_h;

// Puts back what the cursor covered. With pic_lock held.
static void cursor_restore(void) {
    if (under_pic < 0) return;
    uint16_t *p = pics[under_pic];
    for (int r = 0; r < under_h; r++)
        memcpy(p + (size_t)(under_y + r) * pic_w + under_x, under + r * under_w, under_w * 2);
    under_pic = -1;
}

// Draws the cursor into frame `pic`, keeping what it covers. With pic_lock held.
static void cursor_draw(int pic) {
    if (!cur_w || !thsdl_cursor_shown()) return;
    int x0 = (int)ptr_x - cur_hx, y0 = (int)ptr_y - cur_hy;
    int x1 = x0 < 0 ? 0 : x0, y1 = y0 < 0 ? 0 : y0;
    int x2 = x0 + cur_w > pic_w ? pic_w : x0 + cur_w, y2 = y0 + cur_h > pic_h ? pic_h : y0 + cur_h;
    if (x1 >= x2 || y1 >= y2) return;
    uint16_t *p = pics[pic];
    under_pic = pic;
    under_x = x1;
    under_y = y1;
    under_w = x2 - x1;
    under_h = y2 - y1;
    for (int y = y1; y < y2; y++) {
        uint16_t       *row = p + (size_t)y * pic_w;
        const uint16_t *src = cur_px + (y - y0) * cur_w;
        const uint8_t  *a   = cur_a + (y - y0) * cur_w;
        memcpy(under + (y - y1) * under_w, row + x1, under_w * 2);
        for (int x = x1; x < x2; x++) {
            int k = a[x - x0];
            if (k == 0) continue;
            if (k == 255) {
                row[x] = src[x - x0];
                continue;
            }
            uint16_t f = src[x - x0], b = row[x];
            int      r = (((f >> 11) * k) + ((b >> 11) * (255 - k))) / 255;
            int      g = ((((f >> 5) & 63) * k) + (((b >> 5) & 63) * (255 - k))) / 255;
            int      bl = (((f & 31) * k) + ((b & 31) * (255 - k))) / 255;
            row[x]     = (uint16_t)(r << 11 | g << 5 | bl);
        }
    }
}

int th_soft_cursor_supported(void) { return 1; }

void th_soft_cursor_set(const uint16_t *px, const uint8_t *alpha, int w, int h, int hx, int hy) {
    if (!pic_lock) return;
    xSemaphoreTake(pic_lock, portMAX_DELAY);
    if (!px || w <= 0 || h <= 0) {
        cur_w = 0;
    } else {
        int cw = w > CUR_MAX ? CUR_MAX : w, ch = h > CUR_MAX ? CUR_MAX : h;
        for (int r = 0; r < ch; r++) {
            memcpy(cur_px + r * cw, px + r * w, cw * 2);
            memcpy(cur_a + r * cw, alpha + r * w, cw);
        }
        cur_w  = cw;
        cur_h  = ch;
        cur_hx = hx;
        cur_hy = hy;
    }
    xSemaphoreGive(pic_lock);
    cursor_dirty = true;
    if (present_task) xTaskNotifyGive(present_task);
}

static void update_rotation(void) {
    ppa_srm_rotation_angle_t r;
    switch (bsp_display_get_rotation()) {
        case BSP_DISPLAY_ROTATION_90: r = PPA_SRM_ROTATION_ANGLE_90; break;
        case BSP_DISPLAY_ROTATION_180: r = PPA_SRM_ROTATION_ANGLE_180; break;
        case BSP_DISPLAY_ROTATION_270: r = PPA_SRM_ROTATION_ANGLE_270; break;
        default: r = PPA_SRM_ROTATION_ANGLE_0; break;
    }
    if (r != rotation) {
        rotation = r;
        geometry++;
    }
}

static void present_one(const uint16_t *px, int w, int h) {
    update_rotation();
    uint16_t *dst = fb[fb_back];
    if (fb_geometry[fb_back] != geometry) {  // a new place on the panel: black everywhere first
        ppa_fill_oper_config_t f = {
            .out          = {.buffer = dst, .buffer_size = panel_w * panel_h * 2, .pic_w = panel_w, .pic_h = panel_h,
                             .fill_cm = PPA_FILL_COLOR_MODE_RGB565},
            .fill_block_w = panel_w,
            .fill_block_h = panel_h,
            .mode         = PPA_TRANS_MODE_BLOCKING,
        };
        if (ppa_do_fill(ppa_fill, &f) != ESP_OK) memset(dst, 0, panel_w * panel_h * 2);
        fb_geometry[fb_back] = geometry;
    }
    bool sideways = rotation == PPA_SRM_ROTATION_ANGLE_90 || rotation == PPA_SRM_ROTATION_ANGLE_270;
    int  room_w = sideways ? panel_h : panel_w, room_h = sideways ? panel_w : panel_h;
    // As large as fits with square pixels, in the PPA's steps of 1/16 (640x480 -> 720x540).
    float s = floorf(fminf((float)room_w / w, (float)room_h / h) * 16.0f) / 16.0f;
    int   ow = (int)(w * s), oh = (int)(h * s);
    int   pw = sideways ? oh : ow, ph = sideways ? ow : oh;
    ppa_srm_oper_config_t op = {
        .in             = {.buffer = px, .pic_w = w, .pic_h = h, .block_w = w, .block_h = h,
                           .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .out            = {.buffer = dst, .buffer_size = panel_w * panel_h * 2, .pic_w = panel_w, .pic_h = panel_h,
                           .block_offset_x = (panel_w - pw) / 2, .block_offset_y = (panel_h - ph) / 2,
                           .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = rotation,
        .scale_x        = s,
        .scale_y        = s,
        .mode           = PPA_TRANS_MODE_BLOCKING,
    };
    if (ppa_do_scale_rotate_mirror(ppa_srm, &op) != ESP_OK) {
        ESP_LOGW(TAG, "PPA failed");
        return;
    }
    bsp_display_blit(0, 0, panel_w, panel_h, dst);
    bsp_display_wait(100);
    fb_back ^= 1;
}

static void present_main(void *arg) {
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(pic_lock, portMAX_DELAY);
        bool redraw = cursor_dirty;
        cursor_dirty = false;
        if (pic_pending >= 0) {  // a new frame: the old one goes back to the game without the cursor
            cursor_restore();
            pic_shown   = pic_pending;
            pic_pending = -1;
            redraw      = true;
        }
        int show = redraw ? pic_shown : -1;
        if (show >= 0) {
            cursor_restore();
            cursor_draw(show);
        }
        xSemaphoreGive(pic_lock);
        if (show >= 0) present_one(pics[show], pic_w, pic_h);
    }
}

uint16_t *th_soft_frame_begin(int width, int height, int *stride) {
    if (!present_task) return NULL;
    if (width != pic_w || height != pic_h) {
        // The first frame, or the game changed its size: wait for the shown frame, then make new buffers.
        xSemaphoreTake(pic_lock, portMAX_DELAY);
        for (int i = 0; i < 3; i++) {
            heap_caps_free(pics[i]);
            pics[i] = heap_caps_aligned_calloc(64, 1, ((size_t)width * height * 2 + 63) & ~(size_t)63,
                                               MALLOC_CAP_SPIRAM);
        }
        pic_w = width;
        pic_h = height;
        pic_shown = pic_pending = -1;
        under_pic = -1;
        xSemaphoreGive(pic_lock);
        if (!pics[0] || !pics[1] || !pics[2]) {
            ESP_LOGE(TAG, "no memory for %dx%d frames", width, height);
            return NULL;
        }
        ESP_LOGI(TAG, "frames %dx%d", width, height);
    }
    xSemaphoreTake(pic_lock, portMAX_DELAY);
    int i = 0;
    while (i == pic_shown || i == pic_pending) i++;
    pic_writing = i;
    xSemaphoreGive(pic_lock);
    *stride = width;
    return pics[i];
}

// The game draws its frame in bands of 16 rows in internal RAM (fast to read, blend and write). The PPA copies a
// finished band into the frame in PSRAM with DMA (async memcpy on the AXI GDMA: the PPA is busy scaling frames for
// the panel) while the game draws the next one in the other buffer. Without the
// memory it draws straight into the frame.
// Two drawers take bands from the same list: the game's task (drawer 0, core 0) and a task on core 1 (drawer 1,
// below the sound in priority), each with two buffers of its own. Without memory for drawer 1, core 0 draws all.
#define BAND_ROWS 16
typedef struct {
    uint16_t         *buf[2];
    int               next;
    int               pending;  // copies started and not yet seen done
    SemaphoreHandle_t done_sem;
} drawer_t;
static drawer_t              drawers[2];
static int                   band_width;
static async_memcpy_handle_t band_dma;
static TaskHandle_t          worker_task;
static SemaphoreHandle_t     worker_done;
static void                (*worker_fn)(void *);
static void                 *worker_arg;

static bool IRAM_ATTR band_copied(async_memcpy_handle_t mcp, async_memcpy_event_t *event, void *arg) {
    (void)mcp, (void)event;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(((drawer_t *)arg)->done_sem, &woken);
    return woken == pdTRUE;
}

static void band_wait(drawer_t *d, int max_pending) {
    while (d->pending > max_pending) {
        xSemaphoreTake(d->done_sem, portMAX_DELAY);
        d->pending--;
    }
}

static bool drawer_alloc(drawer_t *d, int width) {
    for (int i = 0; i < 2; i++) {
        heap_caps_free(d->buf[i]);
        d->buf[i] = heap_caps_aligned_alloc(64, (size_t)width * BAND_ROWS * 2,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    }
    if (d->buf[0] && d->buf[1]) return true;
    heap_caps_free(d->buf[0]);
    heap_caps_free(d->buf[1]);
    d->buf[0] = d->buf[1] = NULL;
    return false;
}

static void worker_main(void *arg) {
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        worker_fn(worker_arg);
        band_wait(&drawers[1], 0);  // its bands are in the frame
        xSemaphoreGive(worker_done);
    }
}

uint16_t *th_soft_band_buffer(int width, int *rows) {
    static bool warned;
    if (!band_dma) {
        async_memcpy_config_t c = ASYNC_MEMCPY_DEFAULT_CONFIG();
        c.backlog               = 8;
        c.dma_burst_size        = 64;
        for (int i = 0; i < 2; i++) drawers[i].done_sem = xSemaphoreCreateCounting(4, 0);
        if (!drawers[0].done_sem || !drawers[1].done_sem || esp_async_memcpy_install_gdma_axi(&c, &band_dma) != ESP_OK) {
            band_dma = NULL;
            if (!warned) ESP_LOGW(TAG, "no DMA for drawing in bands");
            warned = true;
            return NULL;
        }
    }
    if (!drawers[0].buf[0] || band_width != width) {
        band_width = width;
        if (!drawer_alloc(&drawers[0], width)) {
            if (!warned) ESP_LOGW(TAG, "no internal RAM for drawing in bands");
            warned = true;
            return NULL;
        }
        bool two = drawer_alloc(&drawers[1], width);
        if (two && !worker_task) {
            worker_done = xSemaphoreCreateBinary();
            if (!worker_done || xTaskCreatePinnedToCore(worker_main, "draw", 4096, NULL, 5, &worker_task, 1) != pdPASS)
                worker_task = NULL;
        }
        ESP_LOGI(TAG, "drawing in bands of %d rows, %s", BAND_ROWS,
                 two && worker_task ? "on both cores" : "on one core");
    }
    band_wait(&drawers[0], 0);
    drawers[0].next = 0;
    *rows           = BAND_ROWS;
    return drawers[0].buf[0];
}

static uint16_t *band_put(drawer_t *d, uint16_t *band, int y0, int rows) {
    uint16_t *dst = pics[pic_writing] + (size_t)y0 * pic_w;
    size_t    n   = (size_t)rows * band_width * 2;
    if (esp_async_memcpy(band_dma, dst, band, n, band_copied, d) == ESP_OK) {
        d->pending++;
    } else {  // copy it ourselves
        memcpy(dst, band, n);
    }
    d->next ^= 1;
    band_wait(d, 1);  // the other buffer's copy must be done before it is drawn in again
    return d->buf[d->next];
}

uint16_t *th_soft_band_done(uint16_t *band, int y0, int rows) { return band_put(&drawers[0], band, y0, rows); }

bool th_soft_band_worker_start(void (*fn)(void *), void *arg) {
    if (!worker_task || !drawers[1].buf[0]) return false;
    worker_fn  = fn;
    worker_arg = arg;
    xTaskNotifyGive(worker_task);
    return true;
}

uint16_t *th_soft_band_worker_buffer(void) {
    drawers[1].next = 0;
    return drawers[1].buf[0];
}

uint16_t *th_soft_band_worker_done(uint16_t *band, int y0, int rows) { return band_put(&drawers[1], band, y0, rows); }

void th_soft_band_worker_wait(void) { xSemaphoreTake(worker_done, portMAX_DELAY); }

int th_soft_frame_clear(void) {
    if (pic_writing < 0) return 0;
    ppa_fill_oper_config_t f = {
        .out          = {.buffer = pics[pic_writing], .buffer_size = ((size_t)pic_w * pic_h * 2 + 63) & ~(size_t)63,
                         .pic_w = pic_w, .pic_h = pic_h, .fill_cm = PPA_FILL_COLOR_MODE_RGB565},
        .fill_block_w = pic_w,
        .fill_block_h = pic_h,
        .mode         = PPA_TRANS_MODE_BLOCKING,
    };
    return ppa_do_fill(ppa_fill_game, &f) == ESP_OK;
}

void th_soft_frame_end(void) {
    band_wait(&drawers[0], 0);  // every band is in the frame (drawer 1 waits for its own)
    xSemaphoreTake(pic_lock, portMAX_DELAY);
    pic_pending = pic_writing;  // a frame not shown yet is dropped: the newest wins
    pic_writing = -1;
    xSemaphoreGive(pic_lock);
    xTaskNotifyGive(present_task);
    frames++;
    uint32_t now = thsdl_platform_ticks();
    if (now - fps_t0 >= 10000) {
        int plays, peak;
        thsdl_mixer_stats(&plays, &peak);
        ESP_LOGI(TAG, "%.1f frames/s, free PSRAM %u KB, internal %u KB, %d sounds, peak %d",
                 frames * 1000.0 / (now - fps_t0), (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024), plays, peak);
        frames = 0;
        fps_t0 = now;
    }
}

static bool display_init(void) {
    bsp_display_color_format_t fmt;
    bsp_display_get_parameters(&panel_w, &panel_h, &fmt, NULL);
    esp_lcd_panel_handle_t panel;
    if (bsp_display_get_panel(&panel) != ESP_OK ||
        esp_lcd_dpi_panel_get_frame_buffer(panel, 2, (void **)&fb[0], (void **)&fb[1]) != ESP_OK) {
        ESP_LOGE(TAG, "no framebuffers");
        return false;
    }
    fb_back = 1;  // the panel shows fb[0] first
    ppa_client_config_t pc = {.oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1};
    ppa_client_config_t fc = {.oper_type = PPA_OPERATION_FILL, .max_pending_trans_num = 1};
    if (ppa_register_client(&pc, &ppa_srm) != ESP_OK || ppa_register_client(&fc, &ppa_fill) != ESP_OK ||
        ppa_register_client(&fc, &ppa_fill_game) != ESP_OK) {
        ESP_LOGE(TAG, "no PPA");
        return false;
    }
    pic_lock = xSemaphoreCreateMutex();
    if (!pic_lock || xTaskCreatePinnedToCore(present_main, "present", 4096, NULL, 6, &present_task, 1) != pdPASS)
        return false;
    update_rotation();
    ESP_LOGI(TAG, "panel %ux%u", (unsigned)panel_w, (unsigned)panel_h);
    return true;
}

// ---------------------------------------------------------------- keyboard, and the mouse on the keys

static QueueHandle_t input_queue;
static bool          fn_held;
static bool          quit_requested;
static bool          arrow_held[4];  // left, right, up, down: moving the pointer
static uint32_t      ptr_t0, ptr_last;
static bool          ptr_shown;
static bool          space_mouse[2];  // the left and right part of the space bar, held as mouse buttons
static bool          space_eaten;     // the space key that came with them is not sent

bool platform_quit_requested(void) { return quit_requested; }

// The pointer is at ptr_x, ptr_y now: tell the game, and draw it there.
static void pointer_moved(int xrel, int yrel) {
    thsdl_push_mouse_motion((int)ptr_x, (int)ptr_y, xrel, yrel);
    cursor_dirty = true;
    if (present_task) xTaskNotifyGive(present_task);
}

// The event queue is filled by the input task and emptied by the game.
static portMUX_TYPE event_mux = portMUX_INITIALIZER_UNLOCKED;
void                thsdl_platform_event_lock(void) { taskENTER_CRITICAL(&event_mux); }
void                thsdl_platform_event_unlock(void) { taskEXIT_CRITICAL(&event_mux); }

static SDL_Scancode scancode_to_sdl(uint32_t sc) {
    static const SDL_Scancode set1[0x59] = {
        [0x01] = SDL_SCANCODE_ESCAPE,      [0x02] = SDL_SCANCODE_1,           [0x03] = SDL_SCANCODE_2,
        [0x04] = SDL_SCANCODE_3,           [0x05] = SDL_SCANCODE_4,           [0x06] = SDL_SCANCODE_5,
        [0x07] = SDL_SCANCODE_6,           [0x08] = SDL_SCANCODE_7,           [0x09] = SDL_SCANCODE_8,
        [0x0A] = SDL_SCANCODE_9,           [0x0B] = SDL_SCANCODE_0,           [0x0C] = SDL_SCANCODE_MINUS,
        [0x0D] = SDL_SCANCODE_EQUALS,      [0x0E] = SDL_SCANCODE_BACKSPACE,   [0x0F] = SDL_SCANCODE_TAB,
        [0x10] = SDL_SCANCODE_Q,           [0x11] = SDL_SCANCODE_W,           [0x12] = SDL_SCANCODE_E,
        [0x13] = SDL_SCANCODE_R,           [0x14] = SDL_SCANCODE_T,           [0x15] = SDL_SCANCODE_Y,
        [0x16] = SDL_SCANCODE_U,           [0x17] = SDL_SCANCODE_I,           [0x18] = SDL_SCANCODE_O,
        [0x19] = SDL_SCANCODE_P,           [0x1A] = SDL_SCANCODE_LEFTBRACKET, [0x1B] = SDL_SCANCODE_RIGHTBRACKET,
        [0x1C] = SDL_SCANCODE_RETURN,      [0x1D] = SDL_SCANCODE_LCTRL,       [0x1E] = SDL_SCANCODE_A,
        [0x1F] = SDL_SCANCODE_S,           [0x20] = SDL_SCANCODE_D,           [0x21] = SDL_SCANCODE_F,
        [0x22] = SDL_SCANCODE_G,           [0x23] = SDL_SCANCODE_H,           [0x24] = SDL_SCANCODE_J,
        [0x25] = SDL_SCANCODE_K,           [0x26] = SDL_SCANCODE_L,           [0x27] = SDL_SCANCODE_SEMICOLON,
        [0x28] = SDL_SCANCODE_APOSTROPHE,  [0x29] = SDL_SCANCODE_GRAVE,       [0x2A] = SDL_SCANCODE_LSHIFT,
        [0x2B] = SDL_SCANCODE_BACKSLASH,   [0x2C] = SDL_SCANCODE_Z,           [0x2D] = SDL_SCANCODE_X,
        [0x2E] = SDL_SCANCODE_C,           [0x2F] = SDL_SCANCODE_V,           [0x30] = SDL_SCANCODE_B,
        [0x31] = SDL_SCANCODE_N,           [0x32] = SDL_SCANCODE_M,           [0x33] = SDL_SCANCODE_COMMA,
        [0x34] = SDL_SCANCODE_PERIOD,      [0x35] = SDL_SCANCODE_SLASH,       [0x36] = SDL_SCANCODE_RSHIFT,
        [0x37] = SDL_SCANCODE_KP_MULTIPLY, [0x38] = SDL_SCANCODE_LALT,        [0x39] = SDL_SCANCODE_SPACE,
        [0x3A] = SDL_SCANCODE_CAPSLOCK,    [0x3B] = SDL_SCANCODE_F1,          [0x3C] = SDL_SCANCODE_F2,
        [0x3D] = SDL_SCANCODE_F3,          [0x3E] = SDL_SCANCODE_F4,          [0x3F] = SDL_SCANCODE_F5,
        [0x40] = SDL_SCANCODE_F6,          [0x41] = SDL_SCANCODE_F7,          [0x42] = SDL_SCANCODE_F8,
        [0x43] = SDL_SCANCODE_F9,          [0x44] = SDL_SCANCODE_F10,         [0x45] = SDL_SCANCODE_NUMLOCKCLEAR,
        [0x46] = SDL_SCANCODE_SCROLLLOCK,  [0x47] = SDL_SCANCODE_KP_7,        [0x48] = SDL_SCANCODE_KP_8,
        [0x49] = SDL_SCANCODE_KP_9,        [0x4A] = SDL_SCANCODE_KP_MINUS,    [0x4B] = SDL_SCANCODE_KP_4,
        [0x4C] = SDL_SCANCODE_KP_5,        [0x4D] = SDL_SCANCODE_KP_6,        [0x4E] = SDL_SCANCODE_KP_PLUS,
        [0x4F] = SDL_SCANCODE_KP_1,        [0x50] = SDL_SCANCODE_KP_2,        [0x51] = SDL_SCANCODE_KP_3,
        [0x52] = SDL_SCANCODE_KP_0,        [0x53] = SDL_SCANCODE_KP_PERIOD,   [0x57] = SDL_SCANCODE_F11,
        [0x58] = SDL_SCANCODE_F12,
    };
    if (sc < 0x59) return set1[sc];
    switch (sc) {
        case 0xe01c: return SDL_SCANCODE_KP_ENTER;
        case 0xe01d: return SDL_SCANCODE_RCTRL;
        case 0xe035: return SDL_SCANCODE_KP_DIVIDE;
        case 0xe038: return SDL_SCANCODE_RALT;
        case 0xe047: return SDL_SCANCODE_HOME;
        case 0xe048: return SDL_SCANCODE_UP;
        case 0xe049: return SDL_SCANCODE_PAGEUP;
        case 0xe04b: return SDL_SCANCODE_LEFT;
        case 0xe04d: return SDL_SCANCODE_RIGHT;
        case 0xe04f: return SDL_SCANCODE_END;
        case 0xe050: return SDL_SCANCODE_DOWN;
        case 0xe051: return SDL_SCANCODE_PAGEDOWN;
        case 0xe052: return SDL_SCANCODE_INSERT;
        case 0xe053: return SDL_SCANCODE_DELETE;
        case 0xe05b: return SDL_SCANCODE_LGUI;
        case 0xe05c: return SDL_SCANCODE_RGUI;
        case 0xe05d: return SDL_SCANCODE_APPLICATION;
        default: return SDL_SCANCODE_UNKNOWN;
    }
}

static int arrow_index(SDL_Scancode s) {
    switch (s) {
        case SDL_SCANCODE_LEFT: return 0;
        case SDL_SCANCODE_RIGHT: return 1;
        case SDL_SCANCODE_UP: return 2;
        case SDL_SCANCODE_DOWN: return 3;
        default: return -1;
    }
}

static void move_pointer(void) {
    uint32_t now  = thsdl_platform_ticks();
    bool     any  = arrow_held[0] || arrow_held[1] || arrow_held[2] || arrow_held[3];
    float    dt   = (now - ptr_last) / 1000.0f;
    ptr_last      = now;
    if (!ptr_shown) {  // put the pointer in the middle at the start
        ptr_shown = true;
        pointer_moved(0, 0);
    }
    if (!any) {
        ptr_t0 = now;
        return;
    }
    if (dt > 0.1f) dt = 0.1f;
    // 150 pixels per second at first, up to 600 after a second.
    float held  = (now - ptr_t0) / 1000.0f;
    float speed = 150.0f + 450.0f * fminf(held, 1.0f);
    float ox = ptr_x, oy = ptr_y;
    ptr_x += (arrow_held[1] - arrow_held[0]) * speed * dt;
    ptr_y += (arrow_held[3] - arrow_held[2]) * speed * dt;
    int w = pic_w ? pic_w : 640, h = pic_h ? pic_h : 480;
    ptr_x = fminf(fmaxf(ptr_x, 0), w - 1);
    ptr_y = fminf(fmaxf(ptr_y, 0), h - 1);
    if ((int)ptr_x != (int)ox || (int)ptr_y != (int)oy)
        pointer_moved((int)ptr_x - (int)ox, (int)ptr_y - (int)oy);
}

static void translate(const bsp_input_event_t *ev) {
    switch (ev->type) {
        case INPUT_EVENT_TYPE_SCANCODE: {
            uint32_t raw     = ev->args_scancode.scancode;
            bool     release = raw & BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
            uint32_t code    = raw & ~(uint32_t)BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
            if (code == BSP_INPUT_SCANCODE_FN) {
                fn_held = !release;
                return;
            }
            if (code == BSP_INPUT_SCANCODE_ESC && fn_held && !release) {
                quit_requested = true;  // Fn + Esc: back to the launcher
                SDL_Event e = {0};
                e.type      = SDL_QUIT;
                thsdl_push_event(&e);
                return;
            }
            SDL_Scancode s = scancode_to_sdl(code);
            if (s == SDL_SCANCODE_UNKNOWN) return;
            if (s == SDL_SCANCODE_SPACE) {
                if (!release && (space_mouse[0] || space_mouse[1])) space_eaten = true;
                if (space_eaten) {
                    if (release) space_eaten = false;
                    return;
                }
            }
            bool typing = thsdl_text_input_active();
            int  a      = arrow_index(s);
            if (a >= 0 && (!fn_held || (release && arrow_held[a]))) {
                if (!release) ptr_t0 = thsdl_platform_ticks();
                arrow_held[a] = !release;
                return;
            }
            if (!typing && (s == SDL_SCANCODE_RETURN || s == SDL_SCANCODE_BACKSPACE)) {
                thsdl_push_mouse_button(s == SDL_SCANCODE_RETURN ? SDL_BUTTON_LEFT : SDL_BUTTON_RIGHT, !release,
                                        (int)ptr_x, (int)ptr_y);
                return;
            }
            thsdl_push_key(s, !release);
            return;
        }
        case INPUT_EVENT_TYPE_KEYBOARD: {
            if (ev->args_keyboard.modifiers & (BSP_INPUT_MODIFIER_CTRL | BSP_INPUT_MODIFIER_ALT)) return;
            char        text[8] = {0};
            const char *u       = ev->args_keyboard.utf8;
            if (!u[0] && ev->args_keyboard.ascii) {
                text[0] = ev->args_keyboard.ascii;
            } else {
                snprintf(text, sizeof(text), "%s", u);
            }
            if ((unsigned char)text[0] < ' ' || text[0] == 0x7f) return;
            if (text[0] == ' ' && !text[1] && (space_eaten || space_mouse[0] || space_mouse[1])) return;
            thsdl_push_text(text);
            return;
        }
        case INPUT_EVENT_TYPE_NAVIGATION: {
            // Tanmatsu: the left and right part of the space bar are the mouse buttons (not while typing)
            bsp_input_navigation_key_t k = ev->args_navigation.key;
            if (k != BSP_INPUT_NAVIGATION_KEY_SPACE_L && k != BSP_INPUT_NAVIGATION_KEY_SPACE_R) return;
            int  b    = k == BSP_INPUT_NAVIGATION_KEY_SPACE_R;
            bool down = ev->args_navigation.state;
            if (down && thsdl_text_input_active()) return;
            if (down == space_mouse[b]) return;
            space_mouse[b] = down;
            thsdl_push_mouse_button(b ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT, down, (int)ptr_x, (int)ptr_y);
            return;
        }
        default: return;
    }
}

// ---- the USB mouse

static bool     usb_ok;
static uint32_t usb_sequence;
static int      usb_x, usb_y, usb_scroll;
static bool     usb_seen;

static void usb_start(void) {
    if (bsp_power_set_usb_host_boost_enabled(true) != ESP_OK) {
        ESP_LOGW(TAG, "USB host: the port can't be switched to the P4");
        return;
    }
    esp_err_t err = badge_hid_init(input_queue);  // keyboards go straight into the BSP's queue
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "USB host failed: %s", esp_err_to_name(err));
        return;
    }
    usb_ok = true;
    ESP_LOGI(TAG, "USB host started (mouse, keyboard)");
}

static void usb_mouse_poll(void) {
    if (!usb_ok) return;
    badge_hid_state_t st;
    badge_hid_take_state(&st, true, false);
    if (!st.mouse_seen || (st.sequence == usb_sequence && !st.mouse_pressed && !st.mouse_released)) return;
    usb_sequence = st.sequence;
    if (!usb_seen) {
        usb_seen = true;
        usb_x = st.mouse_x;
        usb_y = st.mouse_y;
        usb_scroll = st.mouse_scroll;
        ESP_LOGI(TAG, "USB mouse: %s %s", st.manufacturer, st.product);
    }
    int dx = st.mouse_x - usb_x, dy = st.mouse_y - usb_y, dz = st.mouse_scroll - usb_scroll;
    usb_x = st.mouse_x;
    usb_y = st.mouse_y;
    usb_scroll = st.mouse_scroll;
    if (dx || dy) {
        float ox = ptr_x, oy = ptr_y;
        int   w = pic_w ? pic_w : 640, h = pic_h ? pic_h : 480;
        ptr_x = fminf(fmaxf(ptr_x + dx, 0), w - 1);
        ptr_y = fminf(fmaxf(ptr_y + dy, 0), h - 1);
        pointer_moved((int)ptr_x - (int)ox, (int)ptr_y - (int)oy);
    }
    if (dz) thsdl_push_mouse_wheel(0, dz);
    // HID bits: left, right, middle; SDL numbers them left 1, middle 2, right 3
    static const int sdl_button[3] = {SDL_BUTTON_LEFT, SDL_BUTTON_RIGHT, SDL_BUTTON_MIDDLE};
    for (int b = 0; b < 3; b++) {
        bool now = st.mouse.buttons.val & (1 << b);
        bool pressed = st.mouse_pressed & (1 << b), released = st.mouse_released & (1 << b);
        if (pressed && released && !now) {  // a tap between two reads: both
            thsdl_push_mouse_button(sdl_button[b], true, (int)ptr_x, (int)ptr_y);
            thsdl_push_mouse_button(sdl_button[b], false, (int)ptr_x, (int)ptr_y);
        } else if (pressed || released) {
            thsdl_push_mouse_button(sdl_button[b], now, (int)ptr_x, (int)ptr_y);
        }
    }
}

#ifdef TH_PROFILE
#include "luaprof.h"
#include "tpk_profiler.h"
#endif

#ifdef TH_AUTOTEST
// Testing without hands: close the music notice, Campaign, Start, close the welcome; from the first frame on.
static void autotest(void) {
    static const struct {
        uint32_t ms;
        int      x, y;
    } clicks[] = {{3000, 465, 268}, {4000, 320, 50}, {5500, 250, 250}, {20000, 465, 316}};  // ..., close the welcome
    enum { N = sizeof(clicks) / sizeof(clicks[0]) };
    static uint32_t t0;
    static int      next;
    if (!pic_w) return;
    uint32_t now = thsdl_platform_ticks();
    if (!t0) t0 = now;
#ifdef TH_PROFILE
    if (next == N && now - t0 > 30000) {  // the level runs: 30 s of it
        tpk_profiler_start(xTaskGetCurrentTaskHandle(), 0);
        luaprof_start();
        ESP_LOGI(TAG, "profiler on");
        next = N + 1;
    } else if (next == N + 1 && now - t0 > 60000) {
        tpk_profiler_stop("/sd/th/profile.bin");
        luaprof_stop("/sd/th/luaprof.txt");
        ESP_LOGI(TAG, "profile written to /sd/th/profile.bin");
        next = N + 2;
    }
#endif
    if (next >= N) return;
    if (now - t0 < clicks[next].ms) return;
    ptr_x = clicks[next].x;
    ptr_y = clicks[next].y;
    pointer_moved(0, 0);
    thsdl_push_mouse_button(SDL_BUTTON_LEFT, true, (int)ptr_x, (int)ptr_y);
    thsdl_push_mouse_button(SDL_BUTTON_LEFT, false, (int)ptr_x, (int)ptr_y);
    ESP_LOGI(TAG, "autotest: click %d,%d", (int)ptr_x, (int)ptr_y);
    next++;
}
#endif

void thsdl_platform_poll(void) {
#ifdef TH_AUTOTEST
    autotest();
#endif
}

// Keys, the USB mouse and the pointer on the arrow keys, 100 times a second, whatever the game is doing.
static void input_main(void *arg) {
    (void)arg;
    for (;;) {
        bsp_input_event_t ev;
        if (input_queue && xQueueReceive(input_queue, &ev, pdMS_TO_TICKS(10)) == pdTRUE) {
            do translate(&ev);
            while (xQueueReceive(input_queue, &ev, 0) == pdTRUE);
        } else if (!input_queue) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        usb_mouse_poll();
        move_pointer();
    }
}

// ---------------------------------------------------------------- sound

static i2s_chan_handle_t i2s;
static SemaphoreHandle_t audio_mutex;
static volatile bool     audio_on;
static int               audio_rate_set;
#define AUDIO_FRAMES 256

static void audio_main(void *arg) {
    (void)arg;
    static int16_t buf[AUDIO_FRAMES * 2];
    bool           warned = false;
    for (;;) {
        if (!audio_on) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        xSemaphoreTake(audio_mutex, portMAX_DELAY);
        thsdl_mix(buf, AUDIO_FRAMES);
        xSemaphoreGive(audio_mutex);
        size_t written;
        if (i2s_channel_write(i2s, buf, sizeof(buf), &written, pdMS_TO_TICKS(200)) != ESP_OK && !warned) {
            warned = true;
            ESP_LOGW(TAG, "I2S write failed");
        }
    }
}

bool thsdl_platform_audio_start(int rate) {
    if (!i2s) return false;
    if (rate != audio_rate_set) {
        audio_on = false;
        vTaskDelay(pdMS_TO_TICKS(30));
        if (i2s_channel_disable(i2s) == ESP_OK) {  // the rate only changes while the channel is off
            bsp_audio_set_rate(rate);
            i2s_channel_enable(i2s);
        }
        audio_rate_set = rate;
    }
    audio_on = true;
    ESP_LOGI(TAG, "sound at %d Hz", rate);
    return true;
}

void thsdl_platform_audio_stop(void) { audio_on = false; }
void thsdl_platform_audio_lock(void) {
    if (audio_mutex) xSemaphoreTake(audio_mutex, portMAX_DELAY);
}
void thsdl_platform_audio_unlock(void) {
    if (audio_mutex) xSemaphoreGive(audio_mutex);
}

static void audio_init(void) {
    audio_mutex = xSemaphoreCreateMutex();
    if (bsp_audio_get_i2s_handle(&i2s) != ESP_OK) {
        ESP_LOGW(TAG, "no audio");
        i2s = NULL;
        return;
    }
#ifndef CONFIG_BSP_TARGET_TANMATSU  // the Tanmatsu has volume buttons: the BSP keeps their level (NVS)
    bsp_audio_set_volume(100);  // Fn + -/= set the badge's master volume
#endif
    bsp_audio_set_amplifier(true);
    xTaskCreatePinnedToCore(audio_main, "audio", 8192, NULL, 10, NULL, 1);  // 8 KB: the OPL3 (ymfm)
}

bool platform_init(void) {
    if (!display_init()) return false;
    if (bsp_input_get_queue(&input_queue) != ESP_OK) input_queue = NULL;
    audio_init();
    usb_start();
    xTaskCreatePinnedToCore(input_main, "input", 4096, NULL, 7, NULL, 1);
    return true;
}
