// Screenshots: of the last picture shown, as a PNG. Ctrl + P saves one on the card, the web page shows one, and
// tools/logbook_test.py gets them over the serial console.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "app.h"
#ifdef HOST
#include <zlib.h>
#else
#include "miniz.h"  // in the chip's ROM
#endif

#define PIXELS (GFX_W * GFX_H)
// Other tasks ask; the app copies the next picture it shows, between two drawings
static uint16_t*     last;
static volatile bool wanted;

void shot_remember(void) {
    if (!wanted) return;
    memcpy(last, canvas, PIXELS * 2);
    wanted = false;
}

static bool take(uint16_t* px) {
    static volatile bool busy;
    plat_lock();
    bool ok = !busy && (last || (last = plat_alloc(PIXELS * 2)));
    if (ok) busy = wanted = true;
    plat_unlock();
    if (!ok) return false;
    for (int i = 0; i < 300 && wanted; i++) plat_sleep(10);  // every screen draws itself at least once a second
    ok     = !wanted;
    wanted = false;
    if (ok) memcpy(px, last, PIXELS * 2);
    busy = false;
    return ok;
}

static uint32_t crc(uint32_t c, const uint8_t* p, size_t n) {
    static const uint32_t t[16] = {0,          0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4,
                                   0x4db26158, 0x5005713c, 0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c,
                                   0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c};
    c = ~c;
    while (n--) {
        c ^= *p++;
        c = c >> 4 ^ t[c & 15];
        c = c >> 4 ^ t[c & 15];
    }
    return ~c;
}
static void be32(uint8_t* p, uint32_t v) { p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = v; }

static uint8_t* chunk(uint8_t* p, const char* type, const uint8_t* data, size_t n) {
    be32(p, n);
    memcpy(p + 4, type, 4);
    if (data) memcpy(p + 8, data, n);  // else the data is there already
    be32(p + 8 + n, crc(0, p + 4, n + 4));
    return p + 12 + n;
}

typedef struct {
    uint8_t* p;
    size_t   n, cap;
} sink_t;

#ifndef HOST
static mz_bool put(const void* data, int len, void* arg) {
    sink_t* s = arg;
    if (s->n + len > s->cap) return MZ_FALSE;
    memcpy(s->p + s->n, data, len);
    s->n += len;
    return MZ_TRUE;
}
#endif

static bool encode(const uint16_t* px, uint8_t** out, size_t* len) {
    const size_t cap = 1024 * 1024 + 256;
    uint8_t*     png = plat_alloc(cap);
    uint8_t*     row = plat_alloc(1 + GFX_W * 3);
    bool         ok  = png && row;
    sink_t s = {png ? png + 41 : NULL, 0, cap - 64};  // after the signature, IHDR and the IDAT's own header
#ifdef HOST
    z_stream z = {0};
    ok         = ok && deflateInit(&z, 6) == Z_OK;
    z.next_out  = s.p;
    z.avail_out = s.cap;
#else
    tdefl_compressor* z = ok ? plat_alloc(sizeof(tdefl_compressor)) : NULL;
    ok = z && tdefl_init(z, put, &s, TDEFL_WRITE_ZLIB_HEADER | 64) == TDEFL_STATUS_OKAY;
#endif
    for (int y = 0; ok && y < GFX_H; y++) {
        // Filter 1: the difference with the pixel to the left
        uint8_t r = 0, g = 0, b = 0;
        row[0] = 1;
        for (int x = 0; x < GFX_W; x++) {
            uint16_t c  = px[y * GFX_W + x];
            uint8_t  nr = (c >> 11) * 255 / 31, ng = ((c >> 5) & 63) * 255 / 63, nb = (c & 31) * 255 / 31;
            row[1 + x * 3] = nr - r, row[2 + x * 3] = ng - g, row[3 + x * 3] = nb - b;
            r = nr, g = ng, b = nb;
        }
        bool end = y == GFX_H - 1;
#ifdef HOST
        z.next_in  = row;
        z.avail_in = 1 + GFX_W * 3;
        int res    = deflate(&z, end ? Z_FINISH : Z_NO_FLUSH);
        ok         = res == (end ? Z_STREAM_END : Z_OK);
#else
        tdefl_status res = tdefl_compress_buffer(z, row, 1 + GFX_W * 3, end ? TDEFL_FINISH : TDEFL_NO_FLUSH);
        ok               = res == (end ? TDEFL_STATUS_DONE : TDEFL_STATUS_OKAY);
#endif
    }
#ifdef HOST
    s.n = z.total_out;
    deflateEnd(&z);
#else
    free(z);
#endif
    free(row);
    if (!ok) {
        free(png);
        return false;
    }
    uint8_t ihdr[13] = {0, 0, 0, 0, 0, 0, 0, 0, 8, 2};
    be32(ihdr, GFX_W);
    be32(ihdr + 4, GFX_H);
    memcpy(png, "\x89PNG\r\n\x1a\n", 8);
    uint8_t* p = chunk(png + 8, "IHDR", ihdr, 13);
    p          = chunk(p, "IDAT", NULL, s.n);
    p          = chunk(p, "IEND", NULL, 0);
    *out       = png;
    *len       = p - png;
    return true;
}

bool shot_png(uint8_t** out, size_t* len) {
    uint16_t* px = plat_alloc(PIXELS * 2);
    bool      ok = px && take(px) && encode(px, out, len);
    free(px);
    return ok;
}

bool shot_save(char* name, size_t size) {
    uint8_t* png;
    size_t   len;
    *name = 0;
    if (!encode(canvas, &png, &len)) return false;  // in the app's own task: it is still what was shown
    char full[400], rel[120];
    bool ok = false;
    for (int i = 1; i < 10000; i++) {
        struct stat st;
        snprintf(name, size, "logbook-%04d.png", i);
        snprintf(rel, sizeof(rel), "screenshots/%s", name);
        store_join(rel, full, sizeof(full));
        if (stat(full, &st) == 0) continue;
        FILE* f = fopen(full, "wb");
        if (f) {
            ok = fwrite(png, 1, len, f) == len;
            ok = fclose(f) == 0 && ok;
        }
        break;
    }
    free(png);
    return ok;
}

void shot_serial(void) {
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint8_t*          png;
    size_t            len;
    if (!shot_png(&png, &len)) {
        printf("\n@@S-ERR\n");
        return;
    }
    printf("\n@@S %u %08x\n", (unsigned)len, (unsigned)crc(0, png, len));
    for (size_t i = 0; i < len;) {
        char line[84];
        int  n = 0;
        line[n++] = '@', line[n++] = 'D';
        for (int k = 0; k < 19 && i < len; k++, i += 3) {
            uint32_t v = png[i] << 16 | (i + 1 < len ? png[i + 1] << 8 : 0) | (i + 2 < len ? png[i + 2] : 0);
            line[n++]  = b64[v >> 18];
            line[n++]  = b64[v >> 12 & 63];
            line[n++]  = i + 1 < len ? b64[v >> 6 & 63] : '=';
            line[n++]  = i + 2 < len ? b64[v & 63] : '=';
        }
        line[n++] = '\n';
        fwrite(line, 1, n, stdout);
    }
    printf("@@S-END\n");
    fflush(stdout);
    free(png);
}

#ifdef HOST
bool shot_now(uint8_t** out, size_t* len) { return encode(canvas, out, len); }
#endif
