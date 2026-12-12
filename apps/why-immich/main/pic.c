// Pictures: Immich's previews are JPEG (the P4's JPEG engine decodes them), its thumbnails WebP by default (libwebp,
// in software: a 250-pixel thumbnail takes a few milliseconds).
#include "pic.h"
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "gfx.h"
#include "jpeg_decoder.h"
#include "src/webp/decode.h"

static const char* TAG = "pic";

static bool webp_decode(const uint8_t* data, size_t len, picture_t* out) {
    int w, h;
    if (!WebPGetInfo(data, len, &w, &h) || w <= 0 || h <= 0 || w > 8192 || h > 8192) return false;
    uint8_t*  rgb = heap_caps_malloc((size_t)w * h * 3, MALLOC_CAP_SPIRAM);
    uint16_t* px  = heap_caps_aligned_alloc(64, (size_t)w * h * 2, MALLOC_CAP_SPIRAM);  // the PPA reads it
    bool      ok  = rgb && px && WebPDecodeRGBInto(data, len, rgb, (size_t)w * h * 3, w * 3);
    if (ok) {
        const uint8_t* s = rgb;
        for (size_t i = 0; i < (size_t)w * h; i++, s += 3)
            px[i] = (uint16_t)(((s[0] & 0xF8) << 8) | ((s[1] & 0xFC) << 3) | (s[2] >> 3));
        out->px     = px;
        out->w      = w;
        out->h      = h;
        out->stride = w;
        out->rows   = h;
        px          = NULL;
    }
    free(rgb);
    free(px);
    return ok;
}

// tjpgd (espressif/esp_jpeg), in software: baseline JPEGs of any size
static bool sw_jpeg(const uint8_t* data, size_t len, picture_t* out) {
    esp_jpeg_image_cfg_t    cfg = {.indata = (uint8_t*)data, .indata_size = len, .out_format = JPEG_IMAGE_FORMAT_RGB565,
                                   .out_scale = JPEG_IMAGE_SCALE_0};
    esp_jpeg_image_output_t info;
    if (esp_jpeg_get_image_info(&cfg, &info) != ESP_OK || !info.width || !info.height || info.width > 4096 ||
        info.height > 4096)
        return false;
    uint16_t* px = heap_caps_aligned_alloc(64, (size_t)info.width * info.height * 2, MALLOC_CAP_SPIRAM);
    if (!px) return false;
    static uint8_t* work;  // tjpgd's tables: the default 3100 bytes are too few for Immich's thumbnails
    if (!work) work = heap_caps_malloc(16384, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    cfg.advanced.working_buffer      = work;
    cfg.advanced.working_buffer_size = work ? 16384 : 0;
    cfg.outbuf      = (uint8_t*)px;
    cfg.outbuf_size = (size_t)info.width * info.height * 2;
    esp_err_t e = esp_jpeg_decode(&cfg, &info);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "JPEG decode failed (%ux%u): %s", info.width, info.height, esp_err_to_name(e));
        free(px);
        return false;
    }
    out->px     = px;
    out->w      = info.width;
    out->h      = info.height;
    out->stride = info.width;
    out->rows   = info.height;
    return true;
}

bool pic_decode(const uint8_t* data, size_t len, picture_t* out) {
    memset(out, 0, sizeof(*out));
    if (len >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) {
        if (webp_decode(data, len, out)) return true;
        ESP_LOGW(TAG, "WebP decode failed (%u bytes)", (unsigned)len);
        return false;
    }
    if (len >= 3 && data[0] == 0xFF && data[1] == 0xD8) {
        if (jpg_decode(data, len, out)) return true;
        return sw_jpeg(data, len, out);  // what the JPEG engine refuses (e.g. 250 x 250 face thumbnails)
    }
    ESP_LOGW(TAG, "not a JPEG or WebP (%02x %02x %02x %02x)", len > 0 ? data[0] : 0, len > 1 ? data[1] : 0,
             len > 2 ? data[2] : 0, len > 3 ? data[3] : 0);
    return false;
}

static uint16_t recip[17];  // 65536 / n

// One target row: the average of the source block under each target pixel (a box filter)
static void scale_rows(const picture_t* p, int sx, int sy, int sw, int sh, uint16_t* dst, int dst_stride, int w, int h,
                       int clip_x0, int clip_x1, int dx0) {
    if (!recip[1]) {
        recip[1] = 65535;
        for (int n = 2; n <= 16; n++) recip[n] = 65536 / n;
    }
    for (int j = 0; j < h; j++) {
        int y0 = sy + (int)((int64_t)j * sh / h);
        int y1 = sy + (int)((int64_t)(j + 1) * sh / h);
        if (y1 <= y0) y1 = y0 + 1;
        uint16_t* d = dst + (size_t)j * dst_stride;
        for (int i = clip_x0; i < clip_x1; i++) {
            int x0 = sx + (int)((int64_t)i * sw / w);
            int x1 = sx + (int)((int64_t)(i + 1) * sw / w);
            if (x1 <= x0) x1 = x0 + 1;
            // at most 4 x 4 samples per pixel, spread over the block: enough for photos, and quick
            int      stepx = (x1 - x0 + 3) / 4, stepy = (y1 - y0 + 3) / 4;
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int yy = y0; yy < y1; yy += stepy) {
                const uint16_t* row = p->px + (size_t)yy * p->stride;
                for (int xx = x0; xx < x1; xx += stepx) {
                    uint16_t c = row[xx];
                    r += c >> 11;
                    g += (c >> 5) & 0x3F;
                    b += c & 0x1F;
                    n++;
                }
            }
            uint32_t q = recip[n];
            r = (r * q + 32768) >> 16, g = (g * q + 32768) >> 16, b = (b * q + 32768) >> 16;
            if (r > 31) r = 31;
            if (g > 63) g = 63;
            if (b > 31) b = 31;
            d[i - dx0] = (uint16_t)((r << 11) | (g << 5) | b);
        }
    }
}

void pic_draw(const picture_t* p, int sx, int sy, int sw, int sh, int x, int y, int w, int h) {
    if (!p->px || w <= 0 || h <= 0 || sw <= 0 || sh <= 0) return;
    // clip the target to the canvas, a row range at a time
    int j0 = y < 0 ? -y : 0, j1 = y + h > GFX_H ? GFX_H - y : h;
    int i0 = x < 0 ? -x : 0, i1 = x + w > GFX_W ? GFX_W - x : w;
    if (j0 >= j1 || i0 >= i1) return;
    int ssy = sy + (int)((int64_t)j0 * sh / h);
    int ssh = (int)((int64_t)j1 * sh / h) - (int)((int64_t)j0 * sh / h);
    if (ssh <= 0) ssh = 1;
    scale_rows(p, sx, ssy, sw, ssh, gfx_canvas + (size_t)(y + j0) * GFX_W + x, GFX_W, w, j1 - j0, i0, i1, 0);
}

void pic_draw_fit(const picture_t* p, int x, int y, int w, int h) {
    if (!p->px) return;
    int dw = w, dh = (int)((int64_t)p->h * w / p->w);
    if (dh > h) {
        dh = h;
        dw = (int)((int64_t)p->w * h / p->h);
    }
    int dx = x + (w - dw) / 2, dy = y + (h - dh) / 2;
    // a picture made smaller: the PPA (a 1440 x 1080 preview in about 80 ms, the CPU's box filter took 360 ms); the box filter when the
    // PPA can't, and for enlarging
    if (p->w > dw && gfx_hw_scale(p->px, p->stride, p->rows, 0, 0, p->w, p->h, dx, dy, dw, dh)) return;
    pic_draw(p, 0, 0, p->w, p->h, dx, dy, dw, dh);
}

static void fill_crop(const picture_t* p, int w, int h, int* sx, int* sy, int* sw, int* sh) {
    // the largest part of the picture with the box's shape, from its middle
    *sw = p->w;
    *sh = (int)((int64_t)p->w * h / w);
    if (*sh > p->h) {
        *sh = p->h;
        *sw = (int)((int64_t)p->h * w / h);
    }
    *sx = (p->w - *sw) / 2;
    *sy = (p->h - *sh) / 2;
}

void pic_draw_fill(const picture_t* p, int x, int y, int w, int h) {
    if (!p->px) return;
    int sx, sy, sw, sh;
    fill_crop(p, w, h, &sx, &sy, &sw, &sh);
    pic_draw(p, sx, sy, sw, sh, x, y, w, h);
}

void pic_render_fill(const picture_t* p, uint16_t* dst, int w, int h) {
    int sx, sy, sw, sh;
    fill_crop(p, w, h, &sx, &sy, &sw, &sh);
    scale_rows(p, sx, sy, sw, sh, dst, w, w, h, 0, w, 0);
}
