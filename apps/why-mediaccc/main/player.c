// Playing a media.ccc.de MP4 (H.264 720x576 + AAC) with FFmpeg's decoders.
//
//   core 0: "demux" reads packets and queues them (in PSRAM): audio never waits for the video decoder
//           "audio" decodes AAC and writes it to I2S: its position is the clock
//           "show"  waits for each picture's time, repacks it into the PPA's YUV420 order and shows it
//   core 1: "video" decodes H.264 (the slow part); when it is behind the clock it skips more
//
// When the decoder falls behind, pictures that are late are dropped. Unless the quality is Q_FULL the decoder skips
// the deblocking filter and B-frames (see quality_t), which halves its work.
#include "player.h"
#include "cache_tune.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/audio.h"
#include "driver/i2s_common.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gfx.h"
#include "libavcodec/avcodec.h"
#include "libavformat/avformat.h"
#include "stream.h"

static const char* TAG = "player";

// FFmpeg's H.264 SEI code refers to this; the AV1 film grain code is not built.
struct AVFilmGrainAFGS1Params;
void ff_aom_uninit_film_grain_params(struct AVFilmGrainAFGS1Params* s) { (void)s; }

#define AUDIO_LATENCY 0.085  // seconds between i2s_channel_write and the speaker (the DMA buffers)
#define MAX_TRACKS    4

// A packet in a queue: a copy in PSRAM (FFmpeg's own would land in internal RAM when small)
typedef struct {
    uint32_t gen;
    int      size, flags;
    int64_t  pts, dts;
    uint8_t  data[];
} pkt_t;
#define FLUSH ((pkt_t*)1)  // drop the decoder's state
#define END   ((pkt_t*)2)  // the file ended
#define TRACK ((pkt_t*)3)  // audio: open the decoder for the newly chosen track

static AVFormatContext*  fc;
static source_t*         src;
static AVCodecContext *  vdec, *adec;
static int               vs = -1, as[MAX_TRACKS], n_as, cur_as;
static QueueHandle_t     aq, vq, fq;  // audio packets (demux -> audio), video packets (demux -> video), pictures (video -> show)
static volatile pstate_t state;
static char              err[96];
static volatile bool     stop_req, paused, seek_req, track_req, eof;
static volatile double   seek_to;
static double            duration;
static volatile quality_t quality = Q_ADAPTIVE;
static SemaphoreHandle_t  done_sem;
static i2s_chan_handle_t  i2s;
static int                rate = 48000;
static volatile uint32_t  gen;  // +1 at every seek: older pictures and audio are dropped
static volatile uint32_t  video_gen = (uint32_t)-1;  // the gen of the first picture decoded after a start or seek
static volatile double    key_pts   = -1;  // the newest key frame queued for the video decoder (seconds)
static volatile uint32_t  key_gen;

// the clock: audio time at the moment last_write was taken, extrapolated with the timer while playing
static SemaphoreHandle_t clk_mx;
static double            clk_base = -1;  // < 0: unknown (after a start or seek, until audio or a picture sets it)
static int64_t           clk_t;
static bool              clk_audio;      // the audio drives it (else the timer)

static float frames_fps;
static int   frames_shown, frames_dropped, fps_count;
static int64_t fps_t0;

static double clock_now(void) {
    if (!clk_mx) return -1;
    xSemaphoreTake(clk_mx, portMAX_DELAY);
    double c = clk_base;
    if (c >= 0 && !paused) c += (esp_timer_get_time() - clk_t) / 1e6;
    xSemaphoreGive(clk_mx);
    return c;
}

static void clock_set(double t) {
    xSemaphoreTake(clk_mx, portMAX_DELAY);
    clk_base = t;
    clk_t    = esp_timer_get_time();
    xSemaphoreGive(clk_mx);
}

static void set_error(const char* what, int e) {
    char buf[64] = "";
    if (e) av_strerror(e, buf, sizeof(buf));
    snprintf(err, sizeof(err), "%s%s%s", what, e ? ": " : "", buf);
    ESP_LOGE(TAG, "%s", err);
    state = PS_ERROR;
}

// ---- audio (core 0) ----

static int16_t* pcm;  // stereo s16
#define PCM_FRAMES 2048

static void write_pcm(int frames) {
    size_t done = 0, bytes = frames * 4;
    while (done < bytes && !stop_req) {
        size_t w = 0;
        if (i2s_channel_write(i2s, (uint8_t*)pcm + done, bytes - done, &w, pdMS_TO_TICKS(200)) != ESP_OK && w == 0) break;
        done += w;
    }
}

static pkt_t* pkt_copy(const AVPacket* p) {
    pkt_t* k = heap_caps_malloc(sizeof(pkt_t) + p->size + AV_INPUT_BUFFER_PADDING_SIZE, MALLOC_CAP_SPIRAM);
    if (!k) return NULL;
    k->gen = gen, k->size = p->size, k->flags = p->flags, k->pts = p->pts, k->dts = p->dts;
    memcpy(k->data, p->data, p->size);
    memset(k->data + p->size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    return k;
}

static void pkt_free(pkt_t* k) {
    if ((uintptr_t)k > 16) free(k);
}

static void pkt_to_av(const pkt_t* k, AVPacket* p) {
    av_packet_unref(p);
    p->data = (uint8_t*)k->data, p->size = k->size, p->flags = k->flags, p->pts = k->pts, p->dts = k->dts;
}

static void drain(QueueHandle_t q) {
    pkt_t* k;
    while (q && xQueueReceive(q, &k, 0) == pdTRUE) pkt_free(k);
}

static AVCodecContext* open_decoder(int stream);

static void audio_task(void* arg) {
    AVFrame*  fr     = av_frame_alloc();
    AVPacket* ap     = av_packet_alloc();
    uint32_t  my_gen = gen;
    bool      ended  = false;
    while (!stop_req) {
        if (paused) {  // silence, and the clock stands still
            memset(pcm, 0, 256 * 4);
            write_pcm(256);
            continue;
        }
        pkt_t* k = NULL;
        if (xQueueReceive(aq, &k, pdMS_TO_TICKS(ended ? 20 : 50)) != pdTRUE) {
            if (ended || eof) {
                memset(pcm, 0, 256 * 4);
                write_pcm(256);
            }
            continue;
        }
        if (k == END) {
            ended = true;
            continue;
        }
        if (k == FLUSH) {
            if (adec) avcodec_flush_buffers(adec);
            my_gen = gen;
            ended  = false;
            continue;
        }
        if (k == TRACK) {
            avcodec_free_context(&adec);
            adec = open_decoder(as[cur_as]);
            continue;
        }
        if (k->gen != gen || !adec) {
            pkt_free(k);
            continue;
        }
        // preroll: with video, the sound starts together with the first picture (or after 4 s without one)
        for (int64_t t0 = esp_timer_get_time(); vq && video_gen != gen && !stop_req && k->gen == gen &&
                                                 esp_timer_get_time() - t0 < 4000000;)
            vTaskDelay(1);
        pkt_to_av(k, ap);
#ifdef MEDIACCC_AUTOTEST
        static int64_t a_dec, a_conv, a_write, a_t0;
        static int     a_pk;
        int64_t        a0 = esp_timer_get_time();
        if (!a_t0) a_t0 = a0;
        if (a0 - a_t0 > 2000000) {
            ESP_LOGI(TAG, "audio: %d packets, decode %lld ms, convert %lld ms, write %lld ms in %lld ms (%s, %d Hz, %d ch, profile %d)",
                     a_pk, a_dec / 1000, a_conv / 1000, a_write / 1000, (a0 - a_t0) / 1000, adec->codec->name,
                     adec->sample_rate, adec->ch_layout.nb_channels, adec->profile);
            a_dec = a_conv = a_write = a_pk = 0, a_t0 = a0;
        }
        a_pk++;
#define A_MARK(v) do { int64_t a1 = esp_timer_get_time(); v += a1 - a0; a0 = a1; } while (0)
#else
#define A_MARK(v)
#endif
        int e = avcodec_send_packet(adec, ap);
        av_packet_unref(ap);
        pkt_free(k);
        if (e < 0) continue;
        while (!stop_req && avcodec_receive_frame(adec, fr) >= 0) {
            A_MARK(a_dec);
            if (my_gen != gen) {
                av_frame_unref(fr);
                break;
            }
            int     ch = fr->ch_layout.nb_channels, n = fr->nb_samples;
            double  t  = fr->best_effort_timestamp == AV_NOPTS_VALUE ? -1 : fr->best_effort_timestamp *
                                                                             av_q2d(fc->streams[as[cur_as]]->time_base);
            for (int off = 0; off < n; off += PCM_FRAMES) {
                int k = n - off < PCM_FRAMES ? n - off : PCM_FRAMES;
                for (int i = 0; i < k; i++) {
                    float l, r;
                    if (fr->format == AV_SAMPLE_FMT_FLTP) {
                        l = ((float*)fr->data[0])[off + i];
                        r = ch > 1 ? ((float*)fr->data[1])[off + i] : l;
                    } else if (fr->format == AV_SAMPLE_FMT_S16P) {
                        l = ((int16_t*)fr->data[0])[off + i] / 32768.f;
                        r = ch > 1 ? ((int16_t*)fr->data[1])[off + i] / 32768.f : l;
                    } else if (fr->format == AV_SAMPLE_FMT_FLT) {
                        l = ((float*)fr->data[0])[(off + i) * ch];
                        r = ch > 1 ? ((float*)fr->data[0])[(off + i) * ch + 1] : l;
                    } else {
                        l = r = 0;
                    }
                    int li = (int)lrintf(l * 32767.f), ri = (int)lrintf(r * 32767.f);
                    pcm[i * 2]     = li > 32767 ? 32767 : li < -32768 ? -32768 : li;
                    pcm[i * 2 + 1] = ri > 32767 ? 32767 : ri < -32768 ? -32768 : ri;
                }
                A_MARK(a_conv);
                write_pcm(k);
                A_MARK(a_write);
                if (t >= 0 && my_gen == gen) {  // what was written up to now, minus what is still in the DMA buffers
                    double end = t + (off + k) / (double)rate - AUDIO_LATENCY;
                    if (end >= 0) clock_set(end);
                }
            }
            av_frame_unref(fr);
            A_MARK(a_dec);
        }
    }
    av_frame_free(&fr);
    av_packet_free(&ap);
    xSemaphoreGive(done_sem);
    vTaskDelete(NULL);
}

// ---- pictures (core 0) ----

static uint8_t* yuv[2];  // the PPA's YUV420: even lines U Y Y, odd lines V Y Y
static int      yuv_i;

// Repack FFmpeg's planar YUV 4:2:0 into the PPA's order, 32 bits at a time where it can. When the picture is
// shown smaller than it is high, only the line pairs that are shown are taken (less memory traffic, and the
// PPA then does not scale vertically).
static inline int src_pair(int oy, int h, int oh) { return (int)((int64_t)(oy / 2) * (h / 2) / (oh / 2)) * 2; }

// One line pair: source lines y, y + 1 to output lines o0, o0 + row
static void repack_pair(uint8_t* const data[], const int linesize[], int w, int y, uint8_t* o0, int row) {
    const uint8_t* y0 = data[0] + y * linesize[0];
    const uint8_t* y1 = y0 + linesize[0];
    const uint8_t* u  = data[1] + (y / 2) * linesize[1];
    const uint8_t* v  = data[2] + (y / 2) * linesize[2];
    uint8_t*       o1 = o0 + row;
    int            x  = 0;
    // 8 pixels: 8 Y + 4 U (or V) in, 12 bytes out per line, as 32-bit loads and stores. FFmpeg's planes are
    // 32-byte aligned and w * 3 / 2 is a multiple of 4 for even widths divisible by 8.
    if (!(((uintptr_t)y0 | (uintptr_t)y1 | (uintptr_t)u | (uintptr_t)v | (uintptr_t)o0 | (uintptr_t)o1) & 3)) {
        for (; x + 8 <= w; x += 8) {
            uint32_t ya = *(const uint32_t*)(y0 + x), yb = *(const uint32_t*)(y0 + x + 4);
            uint32_t za = *(const uint32_t*)(y1 + x), zb = *(const uint32_t*)(y1 + x + 4);
            uint32_t uu = *(const uint32_t*)(u + x / 2), vv = *(const uint32_t*)(v + x / 2);
            // line 0: u0 y0 y1 u1 | y2 y3 u2 y4 | y5 u3 y6 y7
            ((uint32_t*)o0)[0] = (uu & 0xff) | (ya & 0xffff) << 8 | (uu & 0xff00) << 16;
            ((uint32_t*)o0)[1] = ya >> 16 | (uu & 0xff0000) | (yb & 0xff) << 24;
            ((uint32_t*)o0)[2] = (yb >> 8 & 0xff) | (uu >> 24) << 8 | (yb >> 16) << 16;
            ((uint32_t*)o1)[0] = (vv & 0xff) | (za & 0xffff) << 8 | (vv & 0xff00) << 16;
            ((uint32_t*)o1)[1] = za >> 16 | (vv & 0xff0000) | (zb & 0xff) << 24;
            ((uint32_t*)o1)[2] = (zb >> 8 & 0xff) | (vv >> 24) << 8 | (zb >> 16) << 16;
            o0 += 12, o1 += 12;
        }
    }
    for (; x < w; x += 2) {
        *o0++ = u[x / 2], *o0++ = y0[x], *o0++ = y0[x + 1];
        *o1++ = v[x / 2], *o1++ = y1[x], *o1++ = y1[x + 1];
    }
}

static int show_height(int h, int show_h) { return show_h > 0 && show_h < h ? show_h & ~1 : h; }

// Returns the height repacked
static int repack(const AVFrame* f, uint8_t* out, int show_h) {
    int w = f->width & ~1, h = f->height & ~1, row = w * 3 / 2;
    int oh = show_height(h, show_h);
    for (int oy = 0; oy < oh; oy += 2) repack_pair((uint8_t* const*)f->data, f->linesize, w, src_pair(oy, h, oh), out + oy * row, row);
    return oh;
}

// Repacking while the picture is decoded: FFmpeg reports each band of 16 lines as soon as it is final
// (draw_horiz_band), and those lines are then still in the cache; repacked later, by the show task, every byte
// came from the PSRAM again (about 30 ms a picture, competing with the decoder for the PSRAM). The bands come in
// decoding order, so each picture gets a buffer of its own, found back by its picture buffer when it is shown.
#define NHB 10
typedef struct {
    uint8_t*       buf;
    const uint8_t* tag;       // the picture's buffer (AVFrame buf[0]->data)
    int            pairs;     // line pairs done
    uint32_t       seq;       // for least recently used
    volatile bool  complete;  // all lines repacked
    bool           pinned;    // on the screen (the PPA reads it again when the UI changes)
} hb_t;
static hb_t         hb[NHB];
typedef struct {
    int      b, lim;  // buffer, lines decoded so far
    uint8_t* data[3];
    int      linesize[3];
} band_t;
static QueueHandle_t bandq;
static void          pack_task(void* arg);
static int          hb_cur = -1, hb_w, hb_h, hb_oh;
static uint32_t     hb_seq;
static portMUX_TYPE hb_mux = portMUX_INITIALIZER_UNLOCKED;
#ifdef MEDIACCC_AUTOTEST
static int hb_hits, hb_misses;
#endif

static void hb_band(AVCodecContext* c, const AVFrame* src, int offset[AV_NUM_DATA_POINTERS], int y, int type,
                    int height) {
    (void)c, (void)offset, (void)type;
    if (!hb_oh || !src->buf[0]) return;
    const uint8_t* tag = src->buf[0]->data;
    if (hb_cur < 0 || hb[hb_cur].tag != tag || (y == 0 && hb[hb_cur].pairs)) {
        // a new picture: the least recently used buffer that is not on the screen
        portENTER_CRITICAL(&hb_mux);
        int best = -1;
        for (int i = 0; i < NHB; i++) {
            if (hb[i].tag == tag) hb[i].tag = NULL;  // an earlier picture in the same memory: gone
            if (hb[i].buf && !hb[i].pinned && (best < 0 || hb[i].seq < hb[best].seq)) best = i;
        }
        if (best >= 0) {
            hb[best].tag = tag, hb[best].pairs = 0, hb[best].complete = false, hb[best].seq = ++hb_seq;
        }
        portEXIT_CRITICAL(&hb_mux);
        hb_cur = best;
        if (best < 0) return;
        if (y != 0) {  // joined halfway (a band went missing): this picture is repacked by the show task
            hb[best].tag = NULL;
            return;
        }
    }
    // the repacking itself: on core 0, right away, while the lines are still in the (shared) L2 cache
    band_t bd = {.b = hb_cur, .lim = y + height};
    memcpy(bd.data, src->data, sizeof(bd.data));
    memcpy(bd.linesize, src->linesize, sizeof(bd.linesize));
    if (!bandq || xQueueSend(bandq, &bd, 0) != pdTRUE) hb[hb_cur].tag = NULL, hb_cur = -1;  // show task repacks it
}

static void pack_task(void* arg) {
    band_t bd;
    for (;;) {
        if (xQueueReceive(bandq, &bd, portMAX_DELAY) != pdTRUE) continue;
        if (bd.b < 0) break;  // stop
        hb_t* b   = &hb[bd.b];
        int   row = hb_w * 3 / 2, n = hb_oh / 2;
        while (b->pairs < n) {
            int sy = src_pair(b->pairs * 2, hb_h, hb_oh);
            if (sy + 2 > bd.lim) break;
            repack_pair(bd.data, bd.linesize, hb_w, sy, b->buf + b->pairs * 2 * row, row);
            b->pairs++;
        }
        if (b->pairs == n && !b->complete) {
            __sync_synchronize();  // the lines before the flag, for the show task
            b->complete = true;
        }
    }
    vTaskDelete(NULL);
}

// The repacked buffer of a picture, pinned while it is on the screen; NULL: not (completely) repacked
static uint8_t* hb_take(const AVFrame* f) {
    uint8_t* r = NULL;
    if (!f->buf[0]) return NULL;
    portENTER_CRITICAL(&hb_mux);
    int k = -1;
    for (int i = 0; i < NHB; i++)
        if (hb[i].tag == f->buf[0]->data && hb[i].complete) k = i;
    if (k >= 0) {
        for (int i = 0; i < NHB; i++) hb[i].pinned = false;
        hb[k].pinned = true;
        r            = hb[k].buf;
    }
    portEXIT_CRITICAL(&hb_mux);
    return r;
}

static void hb_unpin(void) {
    portENTER_CRITICAL(&hb_mux);
    for (int i = 0; i < NHB; i++) hb[i].pinned = false;
    portEXIT_CRITICAL(&hb_mux);
}

static void show_task(void* arg) {
    while (!stop_req) {
        AVFrame* f = NULL;
        if (xQueueReceive(fq, &f, pdMS_TO_TICKS(50)) != pdTRUE) continue;
        uint32_t my_gen = (uint32_t)(uintptr_t)f->opaque;
        double   pts    = f->best_effort_timestamp == AV_NOPTS_VALUE ? -1
                                                                     : f->best_effort_timestamp * av_q2d(fc->streams[vs]->time_base);
        bool show = true;
        for (;;) {
            if (stop_req || my_gen != gen) {
                show = false;
                break;
            }
            double c = clock_now();
            if (c < 0) {  // no clock yet (no audio): this picture starts it
                if (!clk_audio && pts >= 0) clock_set(pts);
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            if (paused || pts < 0) {
                if (pts < 0) break;
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            double d = pts - c;
            if (d < -0.1) {  // late: show it now (the decoder catches up at the next key frame)
                frames_dropped++;
                break;
            }
            if (d <= 0.005) break;
            // at least one tick (10 ms): a delay of 0 ticks would spin and starve the demux on this core
            TickType_t ticks = pdMS_TO_TICKS(d > 0.02 ? 20 : (int)(d * 1000));
            vTaskDelay(ticks ? ticks : 1);
        }
        if (show) {
#ifdef MEDIACCC_AUTOTEST
            int64_t ta = esp_timer_get_time();
#endif
            uint8_t* buf = hb_take(f);
            int      oh  = hb_oh;
            if (buf) {
#ifdef MEDIACCC_AUTOTEST
                hb_hits++;
#endif
            } else {
#ifdef MEDIACCC_AUTOTEST
                hb_misses++;
#endif
                buf = yuv[yuv_i];
                yuv_i ^= 1;
                oh = repack(f, buf, gfx_video_height());
            }
            esp_cache_msync(buf, (((f->width & ~1) * oh * 3 / 2) + 127) & ~127, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
#ifdef MEDIACCC_AUTOTEST
            int64_t tb = esp_timer_get_time();
#endif
            gfx_video_frame(buf, f->width & ~1, oh, true);
            if (buf == yuv[yuv_i ^ 1]) hb_unpin();  // the fallback buffer is on the screen now
#ifdef MEDIACCC_AUTOTEST
            {
                static int64_t rp, pr, t0;
                static int     n;
                int64_t        tc = esp_timer_get_time();
                rp += tb - ta, pr += tc - tb, n++;
                extern volatile int gfx_dbg_ppa_us, gfx_dbg_flip_us;
                static int64_t ppa_sum, flip_sum;
                ppa_sum += gfx_dbg_ppa_us, flip_sum += gfx_dbg_flip_us;
                if (tc - t0 > 3000000) {
                    ESP_LOGI(TAG, "show: %d frames (%d repacked while decoding, %d after), repack %.1f ms, present %.1f ms (PPA %.1f, flip %.1f)", n,
                             hb_hits, hb_misses, rp / 1000.0 / n, pr / 1000.0 / n, ppa_sum / 1000.0 / n, flip_sum / 1000.0 / n);
                    hb_hits = hb_misses = 0;
                    rp = pr = ppa_sum = flip_sum = n = 0, t0 = tc;
                }
            }
#endif
            frames_shown++;
            fps_count++;
            int64_t now = esp_timer_get_time();
            if (now - fps_t0 > 2000000) {
                frames_fps = fps_count * 1e6f / (now - fps_t0);
                fps_count  = 0;
                fps_t0     = now;
            }
        }
        av_frame_free(&f);
    }
    AVFrame* f;
    while (xQueueReceive(fq, &f, 0) == pdTRUE) av_frame_free(&f);
    xSemaphoreGive(done_sem);
    vTaskDelete(NULL);
}

// ---- demux (core 0) and video (core 1) ----

static AVCodecContext* open_decoder(int stream) {
    const AVCodec*  c  = avcodec_find_decoder(fc->streams[stream]->codecpar->codec_id);
    AVCodecContext* cc = c ? avcodec_alloc_context3(c) : NULL;
    if (!cc) return NULL;
    avcodec_parameters_to_context(cc, fc->streams[stream]->codecpar);
    cc->thread_count = 1;  // frame threading (a picture on each core) was not faster: the cores wait for the PSRAM
    if (avcodec_open2(cc, c, NULL) < 0) avcodec_free_context(&cc);
    return cc;
}

static quality_t applied_q;
static int       applied_late = -1;

static void apply_quality(int late) {
    if (!vdec) return;
    quality_t q = quality;
    if (q == applied_q && late == applied_late) return;
    applied_q = q, applied_late = late;
    vdec->skip_loop_filter = q == Q_FULL && !late ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
    // Behind, or steady: all B-frames go (the reference B-frames too: in these streams only other B-frames refer to
    // them). Further behind: only key frames. Otherwise the B-frames nothing refers to go, unless the quality is full.
    vdec->skip_frame = late >= 2                    ? AVDISCARD_NONKEY
                     : late || q == Q_STEADY ? AVDISCARD_BIDIR
                     : q != Q_FULL           ? AVDISCARD_NONREF
                                             : AVDISCARD_DEFAULT;
#ifdef MEDIACCC_AUTOTEST
    if (vdec->skip_frame == AVDISCARD_BIDIR && q != Q_STEADY) vdec->skip_frame = AVDISCARD_NONREF;  // measurements: fixed skipping, comparable ms per packet
#endif
}

static void send_marker(QueueHandle_t q, pkt_t* m) {
    if (q) xQueueSend(q, &m, portMAX_DELAY);
}

// Runs in the demux task: older packets are dropped, both decoders flush
static void do_seek(double t) {
    if (t < 0) t = 0;
    if (duration > 0 && t > duration - 1) t = duration - 1;
    gen++;
    int     s  = vs >= 0 ? vs : as[cur_as];
    int64_t ts = (int64_t)(t / av_q2d(fc->streams[s]->time_base));
    int     e  = av_seek_frame(fc, s, ts, AVSEEK_FLAG_BACKWARD);
    if (e < 0) ESP_LOGW(TAG, "seek to %.1f: %d", t, e);
    drain(aq);
    drain(vq);
    send_marker(aq, FLUSH);
    if (vs >= 0) send_marker(vq, FLUSH);
    clock_set(-1);
    eof = false;
    if (state == PS_ENDED) state = PS_PLAYING;
}

static bool queue_pkt(QueueHandle_t q, pkt_t* k) {
    while (!stop_req && !seek_req && !track_req)
        if (xQueueSend(q, &k, pdMS_TO_TICKS(50)) == pdTRUE) return true;
    pkt_free(k);
    return false;
}

static void demux_task(void* arg) {
    double    start = *(double*)arg;
    AVPacket* p     = av_packet_alloc();
    if (start > 1) do_seek(start);
    state = PS_PLAYING;
    while (!stop_req) {
        if (seek_req) {
            seek_req = false;
            do_seek(seek_to);
        }
        if (track_req) {
            track_req = false;
            double t  = clock_now();
            fc->streams[as[cur_as]]->discard = AVDISCARD_ALL;
            cur_as                           = (cur_as + 1) % n_as;
            fc->streams[as[cur_as]]->discard = AVDISCARD_DEFAULT;
            do_seek(t >= 0 ? t : 0);
            send_marker(aq, TRACK);
        }
        if (eof) {
            vTaskDelay(pdMS_TO_TICKS(50));
            double c = clock_now();
            if (uxQueueMessagesWaiting(fq) == 0 && (vq == NULL || uxQueueMessagesWaiting(vq) == 0) &&
                (c < 0 || c >= duration - 0.5 || vs < 0 || n_as == 0))
                state = PS_ENDED;
            continue;
        }
        int e = av_read_frame(fc, p);
        if (e < 0) {
            if (e == AVERROR_EXIT) break;
            ESP_LOGI(TAG, "end of input (%d)", e);
            eof = true;
            send_marker(aq, END);
            continue;
        }
        QueueHandle_t q = n_as && p->stream_index == as[cur_as] ? aq : p->stream_index == vs && vq ? vq : NULL;
        if (q) {
            pkt_t* k = pkt_copy(p);
            if (k && q == vq && (p->flags & AV_PKT_FLAG_KEY) && p->pts != AV_NOPTS_VALUE) {
                key_pts = p->pts * av_q2d(fc->streams[vs]->time_base);
                key_gen = k->gen;
            }
            if (k) queue_pkt(q, k);
        }
        av_packet_unref(p);
    }
    av_packet_free(&p);
#ifdef MEDIACCC_AUTOTEST
    ESP_LOGI(TAG, "demux task: %u bytes of stack never used", (unsigned)uxTaskGetStackHighWaterMark(NULL));
#endif
    xSemaphoreGive(done_sem);
    vTaskDelete(NULL);
}

static void video_task(void* arg) {
    cache_tune_autoload(false, true);  // from this core: see cache_tune.c
    AVPacket* p      = av_packet_alloc();
    AVFrame*  fr     = av_frame_alloc();
    int       late   = 0;
    int64_t   late_t = 0;
#ifdef MEDIACCC_AUTOTEST
    int64_t dec_us = 0, stat_t = 0;
    int     dec_n = 0, pkts_n = 0;
#endif
    while (!stop_req) {
        pkt_t* k = NULL;
        if (xQueueReceive(vq, &k, pdMS_TO_TICKS(50)) != pdTRUE) continue;
        if (k == FLUSH) {
            avcodec_flush_buffers(vdec);
            hb_cur = -1;
            late = 0;
            continue;
        }
        if ((uintptr_t)k <= 16) continue;
        uint32_t my_gen = k->gen;
        if (my_gen != gen) {
            pkt_free(k);
            continue;
        }
        // Behind the clock? Skip the B-frames (and the deblocking); more than a second behind and a key frame that
        // is not in the future is queued already: skip to it. Otherwise keep decoding: late pictures are still
        // shown, so the motion stays fluent while the picture runs a little behind the sound.
        double c   = clock_now();
        double pts = k->pts == AV_NOPTS_VALUE ? -1 : k->pts * av_q2d(fc->streams[vs]->time_base);
        bool   key = k->flags & AV_PKT_FLAG_KEY;
        if (late == 2 && key) late = 1;  // there it is
        if (c >= 0 && pts >= 0 && late < 2) {
            double kp = key_gen == my_gen ? key_pts : -1;
            if (pts < c - 1.0 && kp > pts && kp <= c + 0.3) late = 2;
            else if (pts < c - 0.2) late = 1;
            else if (esp_timer_get_time() - late_t > 2000000) late = 0;
            if (late) late_t = esp_timer_get_time();
        }
        apply_quality(late);
        pkt_to_av(k, p);
#ifdef MEDIACCC_AUTOTEST
        int64_t t0 = esp_timer_get_time();
        pkts_n++;
        if (t0 - stat_t > 2000000) {
            if (stat_t)
                ESP_LOGI(TAG, "video: %d packets, %d frames, %.1f ms per packet, %.0f%% busy, aq %d, vq %d, late %d", pkts_n,
                         dec_n, dec_us / 1000.0 / pkts_n, dec_us * 100.0 / (t0 - stat_t), (int)uxQueueMessagesWaiting(aq),
                         (int)uxQueueMessagesWaiting(vq), late);
            dec_us = 0, dec_n = 0, pkts_n = 0, stat_t = t0;
        }
#endif
        int e = avcodec_send_packet(vdec, p);
        av_packet_unref(p);
        pkt_free(k);
        if (e < 0) continue;
        while (avcodec_receive_frame(vdec, fr) >= 0) {
#ifdef MEDIACCC_AUTOTEST
            dec_n++;
            dec_us += esp_timer_get_time() - t0;
#endif
            AVFrame* out = av_frame_clone(fr);
            av_frame_unref(fr);
            if (!out) continue;
            out->opaque = (void*)(uintptr_t)my_gen;
            video_gen   = my_gen;
            while (!stop_req && my_gen == gen && xQueueSend(fq, &out, pdMS_TO_TICKS(50)) != pdTRUE) {}
            if (stop_req || my_gen != gen) av_frame_free(&out);
#ifdef MEDIACCC_AUTOTEST
            t0 = esp_timer_get_time();
#endif
        }
#ifdef MEDIACCC_AUTOTEST
        dec_us += esp_timer_get_time() - t0;
#endif
    }
    av_packet_free(&p);
    av_frame_free(&fr);
#ifdef MEDIACCC_AUTOTEST
    ESP_LOGI(TAG, "video task: %u bytes of stack never used", (unsigned)uxTaskGetStackHighWaterMark(NULL));
#endif
    xSemaphoreGive(done_sem);
    vTaskDelete(NULL);
}

// ---- control ----

static bool   video_on;
static double start_at;
static int    tasks;

static void*        io_interrupt;
static TaskHandle_t video_th, demux_th, audio_th, show_th;

#ifdef MEDIACCC_AUTOTEST
#define MEMLOG(what) ESP_LOGI(TAG, "mem %s: internal %u (largest %u), DMA %u", what, \
                              (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), \
                              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), \
                              (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA))
#else
#define MEMLOG(what)
#endif
bool player_start(const char* s, bool is_url, bool video, double start) {
    player_stop();
    if (!clk_mx) clk_mx = xSemaphoreCreateMutex();
    if (!done_sem) done_sem = xSemaphoreCreateCounting(8, 0);
    err[0]   = 0;
    state    = PS_OPENING;
    stop_req = paused = seek_req = track_req = eof = false;
    clk_base = -1;
    video_gen = (uint32_t)-1;
    key_pts   = -1;
    frames_shown = frames_dropped = fps_count = 0;
    frames_fps = 0;
    fps_t0     = esp_timer_get_time();
    src        = is_url ? source_open_url(s) : source_open_file(s);
    if (!src) {
        set_error(is_url ? "no stream" : "file not found", 0);
        return false;
    }
    MEMLOG("source open");
    fc     = avformat_alloc_context();
    fc->pb = source_avio(src);
    int e  = avformat_open_input(&fc, NULL, NULL, NULL);
    if (e < 0) {
        fc = NULL;
        set_error("cannot open", e);
        source_close(src);
        src = NULL;
        return false;
    }
    duration = fc->duration > 0 ? fc->duration / (double)AV_TIME_BASE : 0;
    vs       = -1;
    n_as     = 0;
    cur_as   = 0;
    for (unsigned i = 0; i < fc->nb_streams; i++) {
        AVCodecParameters* cp = fc->streams[i]->codecpar;
        fc->streams[i]->discard = AVDISCARD_ALL;
        if (cp->codec_type == AVMEDIA_TYPE_VIDEO && cp->codec_id == AV_CODEC_ID_H264 && vs < 0 && video) vs = i;
        if (cp->codec_type == AVMEDIA_TYPE_AUDIO && cp->codec_id == AV_CODEC_ID_AAC && n_as < MAX_TRACKS) as[n_as++] = i;
    }
    video_on = vs >= 0;
    if (vs >= 0) {
        fc->streams[vs]->discard = AVDISCARD_DEFAULT;
        vdec         = open_decoder(vs);
        applied_late = -1;
        apply_quality(0);
        if (!vdec) video_on = false, vs = -1;
    }
    if (n_as) {
        fc->streams[as[0]]->discard = AVDISCARD_DEFAULT;
        adec = open_decoder(as[0]);
        rate = fc->streams[as[0]]->codecpar->sample_rate;
    }
    clk_audio = adec != NULL;
    ESP_LOGI(TAG, "%.0f s, video %s %dx%d, %d audio track(s), %d Hz", duration, video_on ? "yes" : "no",
             vs >= 0 ? fc->streams[vs]->codecpar->width : 0, vs >= 0 ? fc->streams[vs]->codecpar->height : 0, n_as,
             rate);
    if (!video_on && !adec) {
        set_error("nothing to play", 0);
        player_stop();
        return false;
    }
    // audio out
    if (!pcm) pcm = heap_caps_malloc(PCM_FRAMES * 4, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (bsp_audio_get_i2s_handle(&i2s) == ESP_OK && i2s_channel_disable(i2s) == ESP_OK) {
        bsp_audio_set_rate(rate);
        i2s_channel_enable(i2s);
    }
    bsp_audio_set_volume(100);
    bsp_audio_set_amplifier(true);
    if (video_on) {
        int w = fc->streams[vs]->codecpar->width & ~1, h = fc->streams[vs]->codecpar->height & ~1;
        for (int i = 0; i < 2; i++) {
            size_t need = ((size_t)w * h * 3 / 2 + 127) & ~(size_t)127;  // whole cache lines (up to 128 B), for esp_cache_msync
            if (!yuv[i] || heap_caps_get_allocated_size(yuv[i]) < need) {
                free(yuv[i]);
                yuv[i] = heap_caps_aligned_alloc(128, need, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
            }
        }
        // the band buffers: only the lines that are shown
        hb_w = w, hb_h = h, hb_oh = show_height(h, gfx_video_height()), hb_cur = -1;
        size_t need = ((size_t)w * hb_oh * 3 / 2 + 127) & ~(size_t)127;
        for (int i = 0; i < NHB; i++) {
            if (hb[i].buf && heap_caps_get_allocated_size(hb[i].buf) < need) {
                free(hb[i].buf);
                hb[i].buf = NULL;
            }
            if (!hb[i].buf) hb[i].buf = heap_caps_aligned_alloc(128, need, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
            hb[i].tag = NULL, hb[i].complete = hb[i].pinned = false;
        }
        vdec->draw_horiz_band = hb_band;
        if (!bandq) {
            bandq = xQueueCreate(64, sizeof(band_t));
            if (bandq) xTaskCreatePinnedToCoreWithCaps(pack_task, "pack", 4096, NULL, 8, NULL, 0, MALLOC_CAP_SPIRAM);
        }
    }
    MEMLOG("decoders open");
    aq       = xQueueCreate(256, sizeof(pkt_t*));  // about 5 s of AAC
    vq       = video_on ? xQueueCreate(400, sizeof(pkt_t*)) : NULL;
    fq       = xQueueCreate(4, sizeof(AVFrame*));
    if (!aq || (video_on && !vq) || !fq) {
        player_stop();
        set_error("out of memory", 0);
        return false;
    }
    start_at = start;
    tasks    = 0;
    // demux and video: static stacks, so that a long stream session (WiFi, TLS) cannot take the RAM they need
    static StackType_t  demux_stack[32768 / sizeof(StackType_t)];
    static StaticTask_t demux_tcb;
    demux_th = xTaskCreateStaticPinnedToCore(demux_task, "demux", sizeof(demux_stack) / sizeof(StackType_t), &start_at, 5,
                                             demux_stack, &demux_tcb, 0);
    tasks++;
    if (video_on) {
        static StackType_t  video_stack[45056 / sizeof(StackType_t)];  // about 34 KB used
        static StaticTask_t video_tcb;
        video_th = xTaskCreateStaticPinnedToCore(video_task, "video", sizeof(video_stack) / sizeof(StackType_t), NULL, 5,
                                                 video_stack, &video_tcb, 1);
        tasks++;
    }
    // audio and show: static stacks too; a stack allocated at each start or seek would split up the internal RAM,
    // and the WiFi driver needs large pieces of it
    static StackType_t  audio_stack[8192 / sizeof(StackType_t)], show_stack[6144 / sizeof(StackType_t)];
    static StaticTask_t audio_tcb, show_tcb;
    audio_th = xTaskCreateStaticPinnedToCore(audio_task, "audio", sizeof(audio_stack) / sizeof(StackType_t), NULL, 7,
                                             audio_stack, &audio_tcb, 0);
    tasks++;
    if (video_on) {
        show_th = xTaskCreateStaticPinnedToCore(show_task, "show", sizeof(show_stack) / sizeof(StackType_t), NULL, 6,
                                                show_stack, &show_tcb, 0);
        tasks++;
    }
    MEMLOG("tasks started");
    return true;
}

void player_stop(void) {
    if (!fc && !src) return;
    stop_req = true;
    source_abort(src);
    for (int i = 0; i < tasks; i++) xSemaphoreTake(done_sem, pdMS_TO_TICKS(20000));
    tasks = 0;
    // the static stacks and TCBs are used again by the next start: wait until those tasks are really gone
    TaskHandle_t* ths[] = {&video_th, &demux_th, &audio_th, &show_th};
    for (int t = 0; t < 4; t++) {
        for (int i = 0; *ths[t] && i < 100 && eTaskGetState(*ths[t]) != eDeleted; i++) vTaskDelay(1);
        *ths[t] = NULL;
    }
    if (aq) {
        drain(aq);
        vQueueDelete(aq);
        aq = NULL;
    }
    if (vq) {
        drain(vq);
        vQueueDelete(vq);
        vq = NULL;
    }
    if (fq) {
        AVFrame* f;
        while (xQueueReceive(fq, &f, 0) == pdTRUE) av_frame_free(&f);
        vQueueDelete(fq);
        fq = NULL;
    }
    avcodec_free_context(&vdec);
    avcodec_free_context(&adec);
    if (fc) {
        fc->pb = NULL;
        avformat_close_input(&fc);
    }
    source_close(src);
    src = NULL;
    if (state != PS_ERROR) state = PS_IDLE;
    bsp_audio_set_amplifier(false);
}

void   player_pause(bool on) {
    if (on == paused) return;
    double c = clock_now();
    paused   = on;
    if (c >= 0) clock_set(c);
}
bool     player_paused(void) { return paused; }
void     player_seek(double t) {
    seek_to  = t;
    seek_req = true;
}
double player_time(void) {
    double c = clock_now();
    return c >= 0 ? c : seek_req ? seek_to : start_at;
}
double      player_duration(void) { return duration; }
pstate_t    player_state(void) { return state; }
const char* player_error(void) { return err; }
bool        player_has_video(void) { return video_on; }
int         player_audio_tracks(void) { return n_as; }
int         player_audio_track(void) { return cur_as; }
void        player_next_audio_track(void) {
    if (n_as > 1) track_req = true;
}
void player_set_quality(quality_t q) { quality = q; }

bool player_buffering(void) {
    if (!src || state != PS_PLAYING || paused) return false;
    int64_t rp, bt;
    int     kbps;
    bool    stalled;
    source_status(src, &rp, &bt, &kbps, &stalled);
    return clock_now() < 0 || (bt <= rp && source_size(src) != bt);
}

void player_stats(float* fps, int* dropped, int* kbps, double* buffered_s) {
    *fps     = frames_fps;
    *dropped = frames_dropped;
    *kbps    = 0;
    *buffered_s = 0;
    if (!src) return;
    int64_t rp, bt;
    bool    stalled;
    source_status(src, &rp, &bt, kbps, &stalled);
    int64_t size = source_size(src);
    if (size > 0 && duration > 0 && bt > rp) *buffered_s = (bt - rp) * duration / size;
}
