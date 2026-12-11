// Autotest only: decode the test clip without audio or display, to compare builds
#ifdef MEDIACCC_AUTOTEST
#include <string.h>
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "libavcodec/avcodec.h"
#include "libavformat/avformat.h"
#include "stream.h"

static SemaphoreHandle_t bench_done;
bool                     bench_prof;
void                     prof_start(int core);
void                     prof_stop(const char* name);

#include "cache_tune.h"
static void bench_task(void* arg) {
    const char* path = arg;
    // configurations: autoload off / on, alternating, then the row preload
    static const struct { bool autoload, preload; } cfgs[] = {{1, 0}};
    for (int k = 0; k < sizeof(cfgs) / sizeof(cfgs[0]); k++) {
    cache_tune_autoload(false, cfgs[k].autoload);
    ESP_LOGI("bench", "config %d: autoload %d preload %d", k, cfgs[k].autoload, cfgs[k].preload);
    for (int mode = 1; mode < 3; mode++) {
        source_t*        src = source_open_file(path);
        AVFormatContext* fc  = avformat_alloc_context();
        fc->pb               = source_avio(src);
        if (avformat_open_input(&fc, NULL, NULL, NULL) < 0) {
            ESP_LOGE("bench", "cannot open");
            break;
        }
        avformat_find_stream_info(fc, NULL);
        int             vs = av_find_best_stream(fc, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
        const AVCodec*  c  = avcodec_find_decoder(fc->streams[vs]->codecpar->codec_id);
        AVCodecContext* cc = avcodec_alloc_context3(c);
        avcodec_parameters_to_context(cc, fc->streams[vs]->codecpar);
        cc->thread_count = 1;
        avcodec_open2(cc, c, NULL);
        cc->skip_loop_filter = mode ? AVDISCARD_ALL : AVDISCARD_DEFAULT;
        cc->skip_frame       = mode == 2 ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
        AVPacket* p   = av_packet_alloc();
        AVFrame*  f   = av_frame_alloc();
        int       pk = 0, fr = 0;
        int64_t   us = 0;
        if (mode == 2 && bench_prof) prof_start(1);
        while (pk < 200 && av_read_frame(fc, p) >= 0) {
            if (p->stream_index == vs) {
                int64_t t = esp_timer_get_time();
                avcodec_send_packet(cc, p);
                while (avcodec_receive_frame(cc, f) >= 0) fr++, av_frame_unref(f);
                us += esp_timer_get_time() - t;
                pk++;
            }
            av_packet_unref(p);
        }
        if (mode == 2 && bench_prof) prof_stop("bench mode 2");
        ESP_LOGI("bench", "mode %d (%s): %d packets, %d frames, %.1f ms per packet, %.1f packets/s", mode,
                 mode == 0 ? "full" : mode == 1 ? "no deblock" : "no deblock, no B", pk, fr, us / 1000.0 / pk, pk * 1e6 / us);
        av_frame_free(&f);
        av_packet_free(&p);
        avcodec_free_context(&cc);
        fc->pb = NULL;
        avformat_close_input(&fc);
        source_close(src);
    }
    }
    xSemaphoreGive(bench_done);
    vTaskSuspend(NULL);  // deleted with its caps by nobody: a test only
}

void bench_run(const char* path) {
    bench_done = xSemaphoreCreateBinary();
    if (xTaskCreatePinnedToCore(bench_task, "bench", 40960, (void*)path, 5, NULL, 1) != pdPASS) {
        ESP_LOGW("bench", "no internal RAM for the stack: in PSRAM");
        xTaskCreatePinnedToCoreWithCaps(bench_task, "bench", 40960, (void*)path, 5, NULL, 1, MALLOC_CAP_SPIRAM);
    }
    xSemaphoreTake(bench_done, portMAX_DELAY);
}
#endif
