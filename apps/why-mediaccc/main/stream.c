// The demuxer's input. For a URL a task fetches ahead into a ring buffer (6 MB in PSRAM: minutes of a talk) and
// reconnects with a Range request when the player jumps outside of what is buffered.
#include "stream.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "http.h"
#include "libavutil/error.h"
#include "libavutil/mem.h"

static const char* TAG = "stream";

#define RING        (6 << 20)
#define KEEP_BEHIND (1 << 20)   // what stays behind the read position (the demuxer seeks back a little)
#define WAIT_AHEAD  (512 << 10) // a read this far past the buffered data waits instead of reconnecting
#define IO_BUF      32768

struct source {
    AVIOContext* avio;
    FILE*        f;
    // URL
    char*             url;
    uint8_t*          ring;
    SemaphoreHandle_t mx, data_sem, space_sem, done_sem;
    int64_t           size, read_pos, win_start, win_end;
    uint32_t          gen;      // +1 when the reader moves outside the window: the task reconnects
    volatile bool     abort, closing, eof, stalled;
    int64_t           rate_t0, rate_bytes;
    int               kbps;
};

// ---- file ----

static int file_read(void* opaque, uint8_t* buf, int n) {
    source_t* s = opaque;
    if (s->abort) return AVERROR_EXIT;
    size_t r = fread(buf, 1, n, s->f);
    if (r > 0) s->read_pos += r;
    return r > 0 ? (int)r : AVERROR_EOF;
}

static int64_t file_seek(void* opaque, int64_t off, int whence) {
    source_t* s = opaque;
    if (whence & AVSEEK_SIZE) return s->size;
    whence &= ~AVSEEK_FORCE;
    if (fseek(s->f, (long)off, whence) != 0) return -1;
    s->read_pos = ftell(s->f);
    return s->read_pos;
}

source_t* source_open_file(const char* path) {
    source_t* s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->f = fopen(path, "rb");
    if (!s->f) {
        free(s);
        return NULL;
    }
    setvbuf(s->f, NULL, _IOFBF, 65536);
    fseek(s->f, 0, SEEK_END);
    s->size = ftell(s->f);
    fseek(s->f, 0, SEEK_SET);
    s->avio = avio_alloc_context(av_malloc(IO_BUF), IO_BUF, 0, s, file_read, NULL, file_seek);
    return s;
}

// ---- URL ----

static void ring_copy_out(source_t* s, int64_t pos, uint8_t* dst, int n) {
    size_t i = pos % RING, first = RING - i < (size_t)n ? RING - i : (size_t)n;
    memcpy(dst, s->ring + i, first);
    if (first < (size_t)n) memcpy(dst + first, s->ring, n - first);
}

static void ring_copy_in(source_t* s, int64_t pos, const uint8_t* src, int n) {
    size_t i = pos % RING, first = RING - i < (size_t)n ? RING - i : (size_t)n;
    memcpy(s->ring + i, src, first);
    if (first < (size_t)n) memcpy(s->ring, src + first, n - first);
}

static int url_read(void* opaque, uint8_t* buf, int n) {
    source_t* s     = opaque;
    int64_t   since = esp_timer_get_time();
    for (;;) {
        if (s->abort) return AVERROR_EXIT;
        xSemaphoreTake(s->mx, portMAX_DELAY);
        if (s->size >= 0 && s->read_pos >= s->size) {
            xSemaphoreGive(s->mx);
            return AVERROR_EOF;
        }
        if (s->read_pos >= s->win_start && s->read_pos < s->win_end) {
            int64_t avail = s->win_end - s->read_pos;
            int     k     = avail < n ? (int)avail : n;
            ring_copy_out(s, s->read_pos, buf, k);
            s->read_pos += k;
            xSemaphoreGive(s->mx);
            xSemaphoreGive(s->space_sem);
            return k;
        }
        if (!(s->read_pos >= s->win_end && s->read_pos < s->win_end + WAIT_AHEAD)) {
            // outside of what is (being) fetched: start again from here
            s->win_start = s->win_end = s->read_pos;
            s->gen++;
            s->eof = false;
            xSemaphoreGive(s->space_sem);
        }
        bool eof = s->eof;
        xSemaphoreGive(s->mx);
        if (eof) return AVERROR_EOF;
        if (esp_timer_get_time() - since > 30000000) return AVERROR(EIO);
        xSemaphoreTake(s->data_sem, pdMS_TO_TICKS(100));
    }
}

static int64_t url_seek(void* opaque, int64_t off, int whence) {
    source_t* s = opaque;
    if (whence & AVSEEK_SIZE) {
        // the size comes with the first response: wait for it (up to 15 s), or the demuxer takes the stream as
        // unseekable (no duration, no moov at the end)
        for (int i = 0; i < 150 && s->size < 0 && !s->eof && !s->abort; i++) xSemaphoreTake(s->data_sem, pdMS_TO_TICKS(100));
        xSemaphoreGive(s->data_sem);  // what was taken here may be awaited by a reader as well
        return s->size;
    }
    whence &= ~AVSEEK_FORCE;
    xSemaphoreTake(s->mx, portMAX_DELAY);
    int64_t p = whence == SEEK_SET ? off : whence == SEEK_CUR ? s->read_pos + off : s->size >= 0 ? s->size + off : -1;
    if (p >= 0) s->read_pos = p;
    xSemaphoreGive(s->mx);
    return p;
}

static void fetch_task(void* arg) {
    source_t*      s    = arg;
    uint8_t*       tmp  = heap_caps_malloc(16384, MALLOC_CAP_SPIRAM);  // the internal RAM is for the WiFi driver
    http_stream_t* conn = NULL;
    uint32_t       gen  = (uint32_t)-1;
    int            fails = 0;
    while (!s->closing && tmp) {
        xSemaphoreTake(s->mx, portMAX_DELAY);
        bool    moved = s->gen != gen;
        int64_t at    = s->win_end;
        // room: the ring holds win_start..win_end; what is more than KEEP_BEHIND behind the reader may go
        int64_t keep_from = s->read_pos - KEEP_BEHIND;
        if (keep_from > s->win_start && keep_from <= s->win_end) s->win_start = keep_from;
        int64_t room = RING - (s->win_end - s->win_start);
        bool    done = s->size >= 0 && s->win_end >= s->size;
        if (moved) gen = s->gen;
        xSemaphoreGive(s->mx);
        if (moved || (done && conn)) {
            http_close(conn);
            conn = NULL;
        }
        if (done || room < (int64_t)16384) {
            xSemaphoreTake(s->space_sem, pdMS_TO_TICKS(200));
            continue;
        }
        if (!conn) {
            int     st;
            int64_t total;
            conn = http_open(s->url, at, &st, &total);
            if (!conn) {
                ESP_LOGW(TAG, "open at %lld: HTTP %d", (long long)at, st);
                s->stalled = true;
                if (st == 416) {  // past the end
                    s->eof = true;
                    xSemaphoreGive(s->data_sem);
                }
                vTaskDelay(pdMS_TO_TICKS(++fails > 5 ? 3000 : 500));
                continue;
            }
            if (total > 0) s->size = total;
            fails = 0;
        }
        int n = http_read(conn, tmp, 16384);
        if (n <= 0) {
            http_close(conn);
            conn = NULL;
            if (n == 0 && s->size < 0) {
                s->eof = true;
                xSemaphoreGive(s->data_sem);
            }
            continue;  // an error: reconnect where we are
        }
        s->stalled = false;
        xSemaphoreTake(s->mx, portMAX_DELAY);
        if (s->gen == gen && s->win_end == at) {
            ring_copy_in(s, at, tmp, n);
            s->win_end += n;
        }
        int64_t now = esp_timer_get_time();
        s->rate_bytes += n;
        if (now - s->rate_t0 > 2000000) {
            s->kbps       = (int)(s->rate_bytes * 8 * 1000 / (now - s->rate_t0));
            s->rate_t0    = now;
            s->rate_bytes = 0;
        }
        xSemaphoreGive(s->mx);
        xSemaphoreGive(s->data_sem);
    }
    http_close(conn);
    free(tmp);
    xSemaphoreGive(s->done_sem);
    vTaskDeleteWithCaps(NULL);
}

source_t* source_open_url(const char* url) {
    source_t* s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->url       = strdup(url);
    s->ring      = heap_caps_malloc(RING, MALLOC_CAP_SPIRAM);
    s->mx        = xSemaphoreCreateMutex();
    s->data_sem  = xSemaphoreCreateBinary();
    s->space_sem = xSemaphoreCreateBinary();
    s->done_sem  = xSemaphoreCreateBinary();
    s->size      = -1;
    s->rate_t0   = esp_timer_get_time();
    if (!s->url || !s->ring || !s->mx || !s->data_sem || !s->space_sem || !s->done_sem ||
        // its stack in PSRAM: allocated at each open, it would split up the internal RAM the WiFi driver needs.
        // Priority 1, as the user interface: a fast download (TLS) can take all of core 0's spare time, and it then
        // shares it with the interface instead of starving it; the ring buffer covers the slower refill
        xTaskCreatePinnedToCoreWithCaps(fetch_task, "fetch", 6144, s, 1, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        free(s->ring);
        free(s->url);
        free(s);
        return NULL;
    }
    s->avio = avio_alloc_context(av_malloc(IO_BUF), IO_BUF, 0, s, url_read, NULL, url_seek);
    return s;
}

// ---- both ----

AVIOContext* source_avio(source_t* s) { return s->avio; }
int64_t      source_size(source_t* s) { return s->size; }

void source_status(source_t* s, int64_t* read_pos, int64_t* buffered_to, int* kbps, bool* stalled) {
    if (s->f) {
        *read_pos = s->read_pos, *buffered_to = s->size, *kbps = 0, *stalled = false;
        return;
    }
    xSemaphoreTake(s->mx, portMAX_DELAY);
    *read_pos    = s->read_pos;
    *buffered_to = s->win_end;
    *kbps        = s->kbps;
    *stalled     = s->stalled;
    xSemaphoreGive(s->mx);
}

void source_abort(source_t* s) {
    if (!s) return;
    s->abort = true;
    if (s->data_sem) xSemaphoreGive(s->data_sem);
}

void source_close(source_t* s) {
    if (!s) return;
    if (s->avio) {
        av_freep(&s->avio->buffer);
        avio_context_free(&s->avio);
    }
    if (s->f) {
        fclose(s->f);
    } else {
        s->closing = true;
        xSemaphoreGive(s->space_sem);
        xSemaphoreTake(s->done_sem, portMAX_DELAY);
        vSemaphoreDelete(s->mx);
        vSemaphoreDelete(s->data_sem);
        vSemaphoreDelete(s->space_sem);
        vSemaphoreDelete(s->done_sem);
        free(s->ring);
        free(s->url);
    }
    free(s);
}
