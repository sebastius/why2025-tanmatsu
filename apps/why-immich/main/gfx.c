// Drawing on a GFX_W x GFX_H RGB565 canvas in PSRAM, rotated onto the panel by the PPA.
#include "gfx.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/device.h"
#include "bsp/display.h"
#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char* TAG = "gfx";

uint16_t*                       gfx_canvas;
static uint16_t *               fb_front, *fb_back;
static ppa_client_handle_t      ppa, ppa_fill, ppa_blend;
static uint8_t*                 scanline_mask;
static bool                     scanline_on, mask_ready;
static ppa_srm_rotation_angle_t rotation = PPA_SRM_ROTATION_ANGLE_0;
static size_t                   panel_w, panel_h;
static int64_t                  last_flip;
static SemaphoreHandle_t        gfx_mx;  // gfx_present and gfx_video_frame come from different tasks

// The video: a rectangle of the canvas that the PPA fills straight from a YUV420 (or RGB565) picture, converted,
// scaled and rotated in one go, so the CPU never touches its pixels. The rest of the canvas (the UI) is copied around
// it only when it changed: ui_pending counts the back buffers that still need the new UI.
static int                  vr_x, vr_y, vr_w, vr_h;
static const void*          v_buf;
static int                  v_w, v_h;
static ppa_srm_color_mode_t v_cm;
static int                  ui_pending;

static int glyph_index(const font_t* font, uint32_t cp) {
    int lo = 0, hi = font->count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (font->codepoints[mid] == cp) return mid;
        if (font->codepoints[mid] < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

const uint8_t* font_glyph(const font_t* font, uint32_t cp) {
    int i = glyph_index(font, cp);
    if (i < 0) i = glyph_index(font, 0xFFFD);
    if (i < 0) i = glyph_index(font, '?');
    if (i < 0) i = 0;
    return font->bitmaps + (size_t)i * font->h * font->bytes_per_row;
}

// Automatic rotation: the picture follows how the badge is held, unless the user switched that off for this app
// (gfx_set_autorotate, kept in NVS under GFX_APP_ID) or for all apps (the launcher's setting, Fn + R). The canvas
// stays upright; only the PPA's rotation onto the panel changes.
#define AUTOROTATE_NVS "autorotate"
static bool autorotate = true;

bool gfx_autorotate(void) { return autorotate; }

void gfx_set_autorotate(bool on) {
    autorotate = on;
    nvs_handle_t h;
    if (nvs_open(AUTOROTATE_NVS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, GFX_APP_ID, on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    bsp_display_set_auto_rotation(on);
}

static void load_autorotate(void) {
    nvs_handle_t h;
    uint8_t      v;
    if (nvs_open(AUTOROTATE_NVS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, GFX_APP_ID, &v) == ESP_OK) autorotate = v != 0;
        nvs_close(h);
    }
    bsp_display_set_auto_rotation(autorotate);
}

// The PPA rotation for bsp_display_get_rotation(); true when it changed
static bool update_rotation(void) {
    ppa_srm_rotation_angle_t r;
    switch (bsp_display_get_rotation()) {
        case BSP_DISPLAY_ROTATION_90: r = PPA_SRM_ROTATION_ANGLE_90; break;
        case BSP_DISPLAY_ROTATION_180: r = PPA_SRM_ROTATION_ANGLE_180; break;
        case BSP_DISPLAY_ROTATION_270: r = PPA_SRM_ROTATION_ANGLE_270; break;
        default: r = PPA_SRM_ROTATION_ANGLE_0; break;
    }
    bool changed = r != rotation;
    rotation     = r;
    return changed;
}

bool gfx_init(int refresh_hz) {
    if (!fonts_unpack()) return false;
    bsp_configuration_t cfg = {
        .display = {.requested_color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB, .num_fbs = 2, .refresh_rate_hz = refresh_hz}};
    if (bsp_device_initialize(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "BSP init failed");
        return false;
    }
    bsp_display_color_format_t fmt;
    bsp_display_get_parameters(&panel_w, &panel_h, &fmt, NULL);
    esp_lcd_panel_handle_t panel;
    if (bsp_display_get_panel(&panel) != ESP_OK ||
        esp_lcd_dpi_panel_get_frame_buffer(panel, 2, (void**)&fb_front, (void**)&fb_back) != ESP_OK) {
        ESP_LOGE(TAG, "no framebuffers");
        return false;
    }
    gfx_canvas = heap_caps_aligned_calloc(128, 1, GFX_W * GFX_H * 2, MALLOC_CAP_SPIRAM);
    gfx_mx     = xSemaphoreCreateMutex();
    ppa_client_config_t pc = {.oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1};
    ppa_client_config_t fc = {.oper_type = PPA_OPERATION_FILL, .max_pending_trans_num = 1};
    ppa_client_config_t bc = {.oper_type = PPA_OPERATION_BLEND, .max_pending_trans_num = 1};
    if (!gfx_canvas || ppa_register_client(&pc, &ppa) != ESP_OK || ppa_register_client(&fc, &ppa_fill) != ESP_OK ||
        ppa_register_client(&bc, &ppa_blend) != ESP_OK) {
        ESP_LOGE(TAG, "no canvas/PPA");
        return false;
    }
    load_autorotate();
    update_rotation();
    ESP_LOGI(TAG, "panel %ux%u, rotation %d", (unsigned)panel_w, (unsigned)panel_h, (int)rotation);
    return true;
}

static bool skip_blend;  // gfx_rotation_event: the canvas already has its scanlines

static void present_full(void) {
    update_rotation();
    // The panel switches buffers at the next frame: do not draw into the one just shown before that.
    int64_t since = esp_timer_get_time() - last_flip;
    if (since < 20000) vTaskDelay(pdMS_TO_TICKS((20000 - since) / 1000 + 1));
    esp_cache_msync(gfx_canvas, GFX_W * GFX_H * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    if (scanline_on && mask_ready && !skip_blend) {  // CRT scanlines: the PPA blends black at half strength over every other line, in place
        ppa_blend_oper_config_t b = {
            .in_bg = {.buffer = gfx_canvas, .pic_w = GFX_W, .pic_h = GFX_H, .block_w = GFX_W, .block_h = GFX_H,
                      .blend_cm = PPA_BLEND_COLOR_MODE_RGB565},
            .in_fg = {.buffer = scanline_mask, .pic_w = GFX_W, .pic_h = GFX_H, .block_w = GFX_W, .block_h = GFX_H,
                      .blend_cm = PPA_BLEND_COLOR_MODE_A8},
            .out   = {.buffer = gfx_canvas, .buffer_size = GFX_W * GFX_H * 2, .pic_w = GFX_W, .pic_h = GFX_H,
                      .blend_cm = PPA_BLEND_COLOR_MODE_RGB565},
            .fg_fix_rgb_val = {.r = 0, .g = 0, .b = 0},
            .mode           = PPA_TRANS_MODE_BLOCKING,
        };
        if (ppa_do_blend(ppa_blend, &b) != ESP_OK) ESP_LOGW(TAG, "PPA blend failed");
    }
    ppa_srm_oper_config_t op = {
        .in  = {.buffer = gfx_canvas, .pic_w = GFX_W, .pic_h = GFX_H, .block_w = GFX_W, .block_h = GFX_H,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .out = {.buffer = fb_back, .buffer_size = panel_w * panel_h * 2, .pic_w = panel_w, .pic_h = panel_h,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = rotation,
        .scale_x        = 1.0f,
        .scale_y        = 1.0f,
        .mode           = PPA_TRANS_MODE_BLOCKING,
    };
    if (ppa_do_scale_rotate_mirror(ppa, &op) != ESP_OK) {
        ESP_LOGW(TAG, "PPA failed");
        return;
    }
    bsp_display_blit(0, 0, panel_w, panel_h, fb_back);
    bsp_display_wait(100);
    last_flip     = esp_timer_get_time();
    uint16_t* tmp = fb_front;
    fb_front      = fb_back;
    fb_back       = tmp;
}

// Fill with the PPA: DMA writes the canvas without going through the CPU's cache. gfx_hw_begin() first writes back
// what the cache holds of the canvas (so nothing old lands on top later), gfx_hw_done() drops the cache's copy so the
// CPU sees the fills.
void gfx_hw_fill(int x, int y, int w, int h, uint32_t rgb888) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > GFX_W) w = GFX_W - x;
    if (y + h > GFX_H) h = GFX_H - y;
    if (w <= 0 || h <= 0) return;
    ppa_fill_oper_config_t op = {
        .out          = {.buffer = gfx_canvas, .buffer_size = GFX_W * GFX_H * 2, .pic_w = GFX_W, .pic_h = GFX_H,
                         .block_offset_x = x, .block_offset_y = y, .fill_cm = PPA_FILL_COLOR_MODE_RGB565},
        .fill_block_w = w,
        .fill_block_h = h,
        .mode         = PPA_TRANS_MODE_BLOCKING,
    };
    op.fill_argb_color.r = (rgb888 >> 16) & 255;
    op.fill_argb_color.g = (rgb888 >> 8) & 255;
    op.fill_argb_color.b = rgb888 & 255;
    op.fill_argb_color.a = 255;
    if (ppa_do_fill(ppa_fill, &op) != ESP_OK) gfx_fill(x, y, w, h, RGB(rgb888));
}

void gfx_scanlines(bool on) {
    if (on && !scanline_mask) {
        scanline_mask = heap_caps_aligned_calloc(128, 1, GFX_W * GFX_H, MALLOC_CAP_SPIRAM);
        if (!scanline_mask) return;
        for (int y = 1; y < GFX_H; y += 2) memset(scanline_mask + y * GFX_W, 128, GFX_W);
        esp_cache_msync(scanline_mask, GFX_W * GFX_H, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        mask_ready = true;
    }
    scanline_on = on;
}

void gfx_hw_begin(void) { esp_cache_msync(gfx_canvas, GFX_W * GFX_H * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M); }

void gfx_hw_done(void) { esp_cache_msync(gfx_canvas, GFX_W * GFX_H * 2, ESP_CACHE_MSYNC_FLAG_DIR_M2C); }

bool gfx_hw_scale(const uint16_t* px, int stride, int rows, int bx, int by, int bw, int bh, int x, int y, int w, int h) {
    if (!px || bw <= 0 || bh <= 0 || w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > GFX_W || y + h > GFX_H) return false;
    // The PPA's scale has 1/16 steps and rounds down (1440 -> 640 becomes 630): centre what it really draws
    float sx = floorf((float)w / bw * 16) / 16, sy = floorf((float)h / bh * 16) / 16;
    if (sx <= 0 || sy <= 0) return false;
    x += (w - (int)(bw * sx)) / 2;
    y += (h - (int)(bh * sy)) / 2;
    ppa_srm_oper_config_t op = {
        .in             = {.buffer = px, .pic_w = stride, .pic_h = rows, .block_w = bw, .block_h = bh,
                           .block_offset_x = bx, .block_offset_y = by, .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .out            = {.buffer = gfx_canvas, .buffer_size = GFX_W * GFX_H * 2, .pic_w = GFX_W, .pic_h = GFX_H,
                           .block_offset_x = x, .block_offset_y = y, .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x        = sx,
        .scale_y        = sy,
        .mode           = PPA_TRANS_MODE_BLOCKING,
    };
    gfx_hw_begin();
    esp_err_t e = ppa_do_scale_rotate_mirror(ppa, &op);
    gfx_hw_done();
    if (e != ESP_OK) ESP_LOGW(TAG, "PPA scale %dx%d -> %dx%d: %s", bw, bh, w, h, esp_err_to_name(e));
    return e == ESP_OK;
}

void gfx_fill(int x, int y, int w, int h, uint16_t c) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > GFX_W) w = GFX_W - x;
    if (y + h > GFX_H) h = GFX_H - y;
    if (w <= 0 || h <= 0) return;
    uint32_t c2 = (uint32_t)c << 16 | c;
    for (int j = 0; j < h; j++) {  // two pixels at a time: the canvas is in PSRAM
        uint16_t* p = gfx_canvas + (y + j) * GFX_W + x;
        int       n = w;
        if ((uintptr_t)p & 2) {
            *p++ = c;
            n--;
        }
        uint32_t* q = (uint32_t*)p;
        for (int i = 0; i < n / 2; i++) q[i] = c2;
        if (n & 1) p[n - 1] = c;
    }
}

void gfx_rect(int x, int y, int w, int h, int t, uint16_t c) {
    gfx_fill(x, y, w, t, c);
    gfx_fill(x, y + h - t, w, t, c);
    gfx_fill(x, y, t, h, c);
    gfx_fill(x + w - t, y, t, h, c);
}

static inline void dot(int x, int y, int t, uint16_t c) { gfx_fill(x - t / 2, y - t / 2, t, t, c); }

void gfx_line(int x0, int y0, int x1, int y1, int t, uint16_t c) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, err = dx + dy;
    for (;;) {
        dot(x0, y0, t, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void gfx_circle(int cx, int cy, int r, int t, uint16_t c) {
    int steps = 8 * r + 16;
    for (int i = 0; i < steps; i++) {
        float a = 2.0f * (float)M_PI * i / steps;
        dot(cx + (int)lroundf(r * cosf(a)), cy + (int)lroundf(r * sinf(a)), t, c);
    }
}

void gfx_glyph(int x, int y, const font_t* f, uint32_t cp, uint16_t fg, int32_t bg, int attrs) {
    if (x < 0 || y < 0 || x + f->w > GFX_W || y + f->h > GFX_H) return;
    const uint8_t* g = font_glyph(f, cp);
    for (int j = 0; j < f->h; j++) {
        uint16_t*      p   = gfx_canvas + (y + j) * GFX_W + x;
        const uint8_t* row = g + j * f->bytes_per_row;
        uint32_t       bits = 0;
        for (int b = 0; b < f->bytes_per_row; b++) bits = (bits << 8) | row[b];
        bits <<= (32 - 8 * f->bytes_per_row);
        if (attrs & GFX_BOLD) bits |= bits >> 1;
        if ((attrs & GFX_UNDERLINE) && j == f->h - 1) bits = 0xFFFFFFFF;
        if ((attrs & GFX_STRIKE) && j == f->h / 2) bits = 0xFFFFFFFF;
        for (int i = 0; i < f->w; i++) {
            if (bits & (0x80000000u >> i)) p[i] = fg;
            else if (bg >= 0) p[i] = (uint16_t)bg;
        }
    }
}

uint32_t utf8_next(const char** s) {
    const uint8_t* p = (const uint8_t*)*s;
    uint32_t       c = *p++;
    int            n = 0;
    if (c >= 0xF0) { c &= 0x07; n = 3; }
    else if (c >= 0xE0) { c &= 0x0F; n = 2; }
    else if (c >= 0xC0) { c &= 0x1F; n = 1; }
    while (n-- > 0 && (*p & 0xC0) == 0x80) c = (c << 6) | (*p++ & 0x3F);
    *s = (const char*)p;
    return c;
}

int gfx_text(int x, int y, const font_t* f, const char* s, uint16_t fg, int32_t bg, int max_w) {
    int x0 = x;
    while (*s) {
        uint32_t cp = utf8_next(&s);
        if (max_w > 0 && x + f->w > x0 + max_w) break;
        gfx_glyph(x, y, f, cp, fg, bg, 0);
        x += f->w;
    }
    return x;
}

int gfx_text_width(const font_t* f, const char* s) {
    int n = 0;
    while (*s) {
        utf8_next(&s);
        n++;
    }
    return n * f->w;
}

// Colours as printed on the WHY2025 key caps: F1 cross yellow, F2 triangle orange, F3 square red,
// F4 circle green, F5 cloud cyan, F6 diamond purple.
// The colours printed on the keys
#if CC_TANMATSU
static const uint32_t symbol_colors[6] = {0xD02828, 0xD8682A, 0xD8C828, 0x78C828, 0x28C0D0, 0xB030D8};
#else
static const uint32_t symbol_colors[6] = {0xD8C828, 0xD8682A, 0xD02828, 0x78C828, 0x28C0D0, 0xB030D8};
#endif

void gfx_symbol(int index, int cx, int cy, int size) {
    if (index < 0 || index > 5) return;
    uint16_t c = RGB(symbol_colors[index]);
    int      r = size / 2, t = size >= 20 ? 3 : 2;
    switch (index) {
        case 0:  // cross
            gfx_line(cx - r + 2, cy - r + 2, cx + r - 2, cy + r - 2, t + 1, c);
            gfx_line(cx - r + 2, cy + r - 2, cx + r - 2, cy - r + 2, t + 1, c);
            break;
        case 1:  // triangle
            gfx_line(cx, cy - r + 1, cx - r + 1, cy + r - 2, t, c);
            gfx_line(cx, cy - r + 1, cx + r - 1, cy + r - 2, t, c);
            gfx_line(cx - r + 1, cy + r - 2, cx + r - 1, cy + r - 2, t, c);
            break;
        case 2:  // square
            gfx_rect(cx - r + 2, cy - r + 2, 2 * r - 3, 2 * r - 3, t, c);
            break;
        case 3:  // circle
            gfx_circle(cx, cy, r - 2, t, c);
            break;
        case 4: {  // cloud: three lobes
            int q = r * 45 / 100;
            gfx_circle(cx, cy - q, q, t, c);
            gfx_circle(cx - q, cy + q / 2, q, t, c);
            gfx_circle(cx + q, cy + q / 2, q, t, c);
            break;
        }
        case 5:  // diamond
            gfx_line(cx, cy - r + 1, cx + r - 1, cy, t, c);
            gfx_line(cx + r - 1, cy, cx, cy + r - 1, t, c);
            gfx_line(cx, cy + r - 1, cx - r + 1, cy, t, c);
            gfx_line(cx - r + 1, cy, cx, cy - r + 1, t, c);
            break;
    }
}

// Where a block of the canvas lands on the panel after the rotation (PPA angles are counter-clockwise)
static void rotate_block(int x, int y, int w, int h, int* ox, int* oy) {
    switch (rotation) {
        case PPA_SRM_ROTATION_ANGLE_90: *ox = y, *oy = GFX_W - x - w; break;
        case PPA_SRM_ROTATION_ANGLE_180: *ox = GFX_W - x - w, *oy = GFX_H - y - h; break;
        case PPA_SRM_ROTATION_ANGLE_270: *ox = GFX_H - y - h, *oy = x; break;
        default: *ox = x, *oy = y; break;
    }
}

// Copy a block of a picture (pic_w x pic_h), scaled to w x h, to canvas position (x, y) of the back buffer
static bool srm_block(const void* pic, int pic_w, int pic_h, ppa_srm_color_mode_t cm, int bx, int by, int bw, int bh,
                      int x, int y, int w, int h) {
    int ox, oy;
    rotate_block(x, y, w, h, &ox, &oy);
    ppa_srm_oper_config_t op = {
        .in             = {.buffer = pic, .pic_w = pic_w, .pic_h = pic_h, .block_w = bw, .block_h = bh,
                           .block_offset_x = bx, .block_offset_y = by, .srm_cm = cm},
        .out            = {.buffer = fb_back, .buffer_size = panel_w * panel_h * 2, .pic_w = panel_w, .pic_h = panel_h,
                           .block_offset_x = ox, .block_offset_y = oy, .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = rotation,
        .scale_x        = (float)w / bw,
        .scale_y        = (float)h / bh,
        .mode           = PPA_TRANS_MODE_BLOCKING,
    };
    if (cm == PPA_SRM_COLOR_MODE_YUV420) {
        op.in.yuv_range = PPA_COLOR_RANGE_LIMIT;
        op.in.yuv_std   = PPA_COLOR_CONV_STD_RGB_YUV_BT601;
    }
    esp_err_t e = ppa_do_scale_rotate_mirror(ppa, &op);
    if (e != ESP_OK) ESP_LOGW(TAG, "PPA block %dx%d -> %d,%d %dx%d: %s", bw, bh, x, y, w, h, esp_err_to_name(e));
    return e == ESP_OK;
}

#ifdef MEDIACCC_AUTOTEST
volatile int gfx_dbg_ppa_us, gfx_dbg_flip_us;
#endif

static void flip(void) {
#ifdef MEDIACCC_AUTOTEST
    int64_t t0 = esp_timer_get_time();
#endif
    bsp_display_blit(0, 0, panel_w, panel_h, fb_back);
    bsp_display_wait(100);
#ifdef MEDIACCC_AUTOTEST
    gfx_dbg_flip_us = esp_timer_get_time() - t0;
#endif
    last_flip     = esp_timer_get_time();
    uint16_t* tmp = fb_front;
    fb_front      = fb_back;
    fb_back       = tmp;
}

// One frame with a video rectangle: the picture (or black) in the rectangle, the canvas around it when it changed
static void present_video(void) {
    if (update_rotation()) ui_pending = 2;  // the canvas around the video in its new place
    int64_t since = esp_timer_get_time() - last_flip;
    if (since < 20000) vTaskDelay(pdMS_TO_TICKS((20000 - since) / 1000 + 1));
    if (v_buf) {
#ifdef MEDIACCC_AUTOTEST
        int64_t t0 = esp_timer_get_time();
#endif
        srm_block(v_buf, v_w, v_h, v_cm, 0, 0, v_w, v_h, vr_x, vr_y, vr_w, vr_h);
#ifdef MEDIACCC_AUTOTEST
        gfx_dbg_ppa_us = esp_timer_get_time() - t0;
#endif
    } else {  // nothing yet: black (fill on the canvas and copy it)
        gfx_fill(vr_x, vr_y, vr_w, vr_h, 0);
        if (ui_pending < 1) ui_pending = 1;
    }
    if (ui_pending > 0) {
        esp_cache_msync(gfx_canvas, GFX_W * GFX_H * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        const uint16_t* c = gfx_canvas;
        if (vr_y > 0) srm_block(c, GFX_W, GFX_H, PPA_SRM_COLOR_MODE_RGB565, 0, 0, GFX_W, vr_y, 0, 0, GFX_W, vr_y);
        int below = vr_y + vr_h;
        if (below < GFX_H)
            srm_block(c, GFX_W, GFX_H, PPA_SRM_COLOR_MODE_RGB565, 0, below, GFX_W, GFX_H - below, 0, below, GFX_W,
                      GFX_H - below);
        if (vr_x > 0) srm_block(c, GFX_W, GFX_H, PPA_SRM_COLOR_MODE_RGB565, 0, vr_y, vr_x, vr_h, 0, vr_y, vr_x, vr_h);
        int right = vr_x + vr_w;
        if (right < GFX_W)
            srm_block(c, GFX_W, GFX_H, PPA_SRM_COLOR_MODE_RGB565, right, vr_y, GFX_W - right, vr_h, right, vr_y,
                      GFX_W - right, vr_h);
        if (!v_buf) srm_block(c, GFX_W, GFX_H, PPA_SRM_COLOR_MODE_RGB565, vr_x, vr_y, vr_w, vr_h, vr_x, vr_y, vr_w, vr_h);
        ui_pending--;
    }
    flip();
}

void gfx_present(void) {
    xSemaphoreTake(gfx_mx, portMAX_DELAY);
    if (vr_w) {
        ui_pending = 2;
        present_video();
    } else {
        present_full();
    }
    xSemaphoreGive(gfx_mx);
}

void gfx_rotation_event(void) {
    xSemaphoreTake(gfx_mx, portMAX_DELAY);
    if (vr_w) {
        present_video();
    } else {
        skip_blend = true;
        present_full();
        skip_blend = false;
    }
    xSemaphoreGive(gfx_mx);
}

void gfx_video_rect(int x, int y, int w, int h) {
    xSemaphoreTake(gfx_mx, portMAX_DELAY);
    vr_x = x, vr_y = y, vr_w = w, vr_h = h;
    v_buf      = NULL;
    ui_pending = 2;
    xSemaphoreGive(gfx_mx);
}

void gfx_video_frame(const void* pic, int w, int h, bool yuv420) {
    xSemaphoreTake(gfx_mx, portMAX_DELAY);
    if (vr_w) {
        if (pic) {
            v_buf = pic, v_w = w, v_h = h;
            v_cm  = yuv420 ? PPA_SRM_COLOR_MODE_YUV420 : PPA_SRM_COLOR_MODE_RGB565;
        }
        present_video();
    }
    xSemaphoreGive(gfx_mx);
}

bool gfx_video_ui_pending(void) { return ui_pending > 0; }

int gfx_video_height(void) { return vr_h; }

// Check rotate_block against the full-screen rotation: rotate a test picture whole and as a block, compare
bool gfx_selftest(void) {
    size_t    n    = panel_w * panel_h;
    uint16_t* full = heap_caps_aligned_calloc(128, n, 2, MALLOC_CAP_SPIRAM);
    uint16_t* part = heap_caps_aligned_calloc(128, n, 2, MALLOC_CAP_SPIRAM);
    uint16_t* pic  = heap_caps_aligned_calloc(128, GFX_W * GFX_H, 2, MALLOC_CAP_SPIRAM);
    if (!full || !part || !pic) return false;
    for (int y = 0; y < GFX_H; y++)
        for (int x = 0; x < GFX_W; x++) pic[y * GFX_W + x] = (uint16_t)(x * 7 + y * 131);
    esp_cache_msync(pic, GFX_W * GFX_H * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    esp_cache_msync(part, n * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    uint16_t* save = fb_back;
    ppa_srm_oper_config_t op = {
        .in  = {.buffer = pic, .pic_w = GFX_W, .pic_h = GFX_H, .block_w = GFX_W, .block_h = GFX_H,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .out = {.buffer = full, .buffer_size = n * 2, .pic_w = panel_w, .pic_h = panel_h,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = rotation, .scale_x = 1, .scale_y = 1, .mode = PPA_TRANS_MODE_BLOCKING,
    };
    ppa_do_scale_rotate_mirror(ppa, &op);
    fb_back = part;
    srm_block(pic, GFX_W, GFX_H, PPA_SRM_COLOR_MODE_RGB565, 100, 40, 300, 200, 100, 40, 300, 200);
    fb_back = save;
    esp_cache_msync(full, n * 2, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    esp_cache_msync(part, n * 2, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    int same = 0, set = 0;
    for (size_t i = 0; i < n; i++) {
        if (part[i]) {
            set++;
            if (part[i] == full[i]) same++;
        }
    }
    ESP_LOGI(TAG, "selftest: rotation %d, block pixels %d, matching %d", (int)rotation, set, same);
    free(full);
    free(part);
    free(pic);
    return set > 0 && same >= set * 99 / 100;
}
