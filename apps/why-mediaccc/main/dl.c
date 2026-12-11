// Downloads to the SD card, for watching without WiFi: /sd/mediaccc/<guid>/ holds meta.json (the talk), video.mp4
// (video.mp4.part until it is complete; a download goes on where it stopped), sub-<lang>.vtt, timeline.jpg,
// thumbs.vtt and the thumbnail sprites. Only this folder is ever written or deleted.
#include "dl.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "http.h"
#include "net.h"
#include "vtt.h"

static const char* TAG = "dl";

typedef struct {
    char  guid[40];
    char  title[160];
    char* meta;
    char  video[384];
    char  timeline[256];
    char  thumbs[256];
    int   nsubs;
    rec_t subs[8];
} job_t;

#define MAX_JOBS 24
static job_t*            jobs[MAX_JOBS];
static int               njobs;
static SemaphoreHandle_t mx, wake;
static volatile bool     cancel_cur;
static char              cur_guid[40], cur_title[160];
static volatile int64_t  cur_done, cur_total;
static volatile int      cur_kbps;

void dl_dir(const char* guid, char* out, int len) { snprintf(out, len, DL_ROOT "/%s", guid); }

static bool exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static int64_t file_size(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 ? st.st_size : -1;
}

// Fetch url to path; with resume from path.part. true when complete.
static bool fetch(const char* url, const char* path, bool track) {
    if (exists(path)) return true;
    char part[200];
    snprintf(part, sizeof(part), "%s.part", path);
    for (int attempt = 0; attempt < 30 && !cancel_cur; attempt++) {
        if (!net_is_connected()) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        int64_t have = file_size(part);
        if (have < 0) have = 0;
        int            st;
        int64_t        total;
        http_stream_t* s = http_open(url, have, &st, &total);
        if (!s) {
            if (st == 416) {  // already all there
                rename(part, path);
                return true;
            }
            ESP_LOGW(TAG, "%s: HTTP %d", url, st);
            if (st == 404) return false;
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        FILE* f = fopen(part, have ? "ab" : "wb");
        if (!f) {
            http_close(s);
            ESP_LOGE(TAG, "cannot write %s (%d)", part, errno);
            return false;
        }
        setvbuf(f, NULL, _IOFBF, 32768);
        static EXT_RAM_BSS_ATTR uint8_t buf[16384];
        int64_t        got = have, t0 = esp_timer_get_time(), b0 = have;
        if (track) cur_total = total, cur_done = have;
        bool ok = false;
        for (;;) {
            if (cancel_cur) break;
            int n = http_read(s, buf, sizeof(buf));
            if (n == 0) {
                ok = total < 0 || got >= total;
                break;
            }
            if (n < 0 || fwrite(buf, 1, n, f) != (size_t)n) break;
            got += n;
            if (track) {
                cur_done    = got;
                int64_t now = esp_timer_get_time();
                if (now - t0 > 2000000) {
                    cur_kbps = (int)((got - b0) * 8 * 1000 / (now - t0));
                    t0 = now, b0 = got;
                }
            }
        }
        http_close(s);
        fclose(f);
        if (ok) {
            unlink(path);
            if (rename(part, path) != 0) return false;
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return false;
}

static void write_text(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static char* read_text(const char* path, size_t max) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0 || (size_t)n > max) {
        fclose(f);
        return NULL;
    }
    char* b = heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM);
    if (b && fread(b, 1, n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    if (b) b[n] = 0;
    fclose(f);
    return b;
}

static void run_job(job_t* j) {
    char dir[80], path[200];
    dl_dir(j->guid, dir, sizeof(dir));
    mkdir(DL_ROOT, 0777);
    mkdir(dir, 0777);
    snprintf(path, sizeof(path), "%s/meta.json", dir);
    if (j->meta) write_text(path, j->meta);
    // the small files first, so a partial download already has its subtitles and timeline
    for (int i = 0; i < j->nsubs && !cancel_cur; i++) {
        snprintf(path, sizeof(path), "%s/sub-%s.vtt", dir, j->subs[i].lang);
        fetch(j->subs[i].url, path, false);
    }
    if (j->timeline[0]) {
        snprintf(path, sizeof(path), "%s/timeline.jpg", dir);
        fetch(j->timeline, path, false);
    }
    if (j->video[0] && !cancel_cur) {
        snprintf(path, sizeof(path), "%s/video.mp4", dir);
        fetch(j->video, path, true);
    }
    // the sprites for the seek preview: the files named in thumbs.vtt, next to it on the server
    if (j->thumbs[0] && !cancel_cur) {
        snprintf(path, sizeof(path), "%s/thumbs.vtt", dir);
        if (fetch(j->thumbs, path, false)) {
            char* text = read_text(path, 1 << 20);
            vtt_t v;
            if (text && vtt_parse(text, &v)) {
                char last[96] = "", base[256];
                snprintf(base, sizeof(base), "%s", j->thumbs);
                char* slash = strrchr(base, '/');
                if (slash) slash[1] = 0;
                for (int i = 0; i < v.n && !cancel_cur; i++) {
                    char* t = v.cues[i].text;
                    char  file[96];
                    snprintf(file, sizeof(file), "%.*s", (int)strcspn(t, "?#"), t);
                    if (!file[0] || strcmp(file, last) == 0 || strchr(file, '/')) continue;
                    snprintf(last, sizeof(last), "%s", file);
                    char url[400], out[200];
                    snprintf(url, sizeof(url), "%s%s", base, file);
                    snprintf(out, sizeof(out), "%s/%s", dir, file);
                    fetch(url, out, false);
                }
                vtt_free(&v);
            }
            free(text);
        }
    }
}

static void dl_task(void* arg) {
    for (;;) {
        xSemaphoreTake(mx, portMAX_DELAY);
        job_t* j = njobs ? jobs[0] : NULL;
        if (j) {
            snprintf(cur_guid, sizeof(cur_guid), "%s", j->guid);
            snprintf(cur_title, sizeof(cur_title), "%s", j->title);
            cur_done = cur_total = 0;
            cur_kbps             = 0;
            cancel_cur           = false;
        }
        xSemaphoreGive(mx);
        if (!j) {
            xSemaphoreTake(wake, portMAX_DELAY);
            continue;
        }
        ESP_LOGI(TAG, "downloading %s", j->title);
        run_job(j);
        xSemaphoreTake(mx, portMAX_DELAY);
        cur_guid[0] = 0;
        for (int i = 0; i < njobs; i++)
            if (jobs[i] == j) {
                memmove(&jobs[i], &jobs[i + 1], (njobs - i - 1) * sizeof(job_t*));
                njobs--;
                break;
            }
        xSemaphoreGive(mx);
        free(j->meta);
        free(j);
    }
}

void dl_init(void) {
    mx   = xSemaphoreCreateMutex();
    wake = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCore(dl_task, "dl", 6144, NULL, 3, NULL, 0);
}

bool dl_add(const event_t* e, const recs_t* r) {
    if (!r->video.url[0]) return false;
    job_t* j = heap_caps_calloc(1, sizeof(job_t), MALLOC_CAP_SPIRAM);
    if (!j) return false;
    snprintf(j->guid, sizeof(j->guid), "%s", e->guid);
    snprintf(j->title, sizeof(j->title), "%s", e->title);
    j->meta = api_event_to_json(e, r);
    snprintf(j->video, sizeof(j->video), "%s", r->video.url);
    snprintf(j->timeline, sizeof(j->timeline), "%s", e->timeline_url ? e->timeline_url : "");
    snprintf(j->thumbs, sizeof(j->thumbs), "%s", e->thumbs_url ? e->thumbs_url : "");
    j->nsubs = r->nsubs;
    memcpy(j->subs, r->subs, sizeof(j->subs));
    xSemaphoreTake(mx, portMAX_DELAY);
    bool ok = njobs < MAX_JOBS;
    for (int i = 0; i < njobs; i++)
        if (strcmp(jobs[i]->guid, j->guid) == 0) ok = false;
    if (ok) jobs[njobs++] = j;
    xSemaphoreGive(mx);
    if (!ok) {
        free(j->meta);
        free(j);
        return false;
    }
    xSemaphoreGive(wake);
    return true;
}

dl_state_t dl_state(const char* guid, int* percent) {
    if (percent) *percent = 0;
    dl_state_t st = DL_NONE;
    xSemaphoreTake(mx, portMAX_DELAY);
    if (strcmp(cur_guid, guid) == 0) {
        st = DL_ACTIVE;
        if (percent && cur_total > 0) *percent = (int)(cur_done * 100 / cur_total);
    } else {
        for (int i = 0; i < njobs; i++)
            if (strcmp(jobs[i]->guid, guid) == 0) st = DL_QUEUED;
    }
    xSemaphoreGive(mx);
    if (st != DL_NONE) return st;
    char dir[80], path[200];
    dl_dir(guid, dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/video.mp4", dir);
    if (exists(path)) return DL_DONE;
    snprintf(path, sizeof(path), "%s/meta.json", dir);
    return exists(path) ? DL_PARTIAL : DL_NONE;
}

void dl_cancel(const char* guid) {
    xSemaphoreTake(mx, portMAX_DELAY);
    if (strcmp(cur_guid, guid) == 0) cancel_cur = true;
    for (int i = 1; i < njobs; i++)
        if (strcmp(jobs[i]->guid, guid) == 0) {
            free(jobs[i]->meta);
            free(jobs[i]);
            memmove(&jobs[i], &jobs[i + 1], (njobs - i - 1) * sizeof(job_t*));
            njobs--;
            break;
        }
    xSemaphoreGive(mx);
}

bool dl_delete(const char* guid) {
    dl_cancel(guid);
    for (int i = 0; i < 50 && strcmp(cur_guid, guid) == 0; i++) vTaskDelay(pdMS_TO_TICKS(100));
    char dir[80];
    dl_dir(guid, dir, sizeof(dir));
    if (strlen(guid) < 8 || strchr(guid, '/') || strchr(guid, '.')) return false;  // only our own folders
    DIR* d = opendir(dir);
    if (!d) return false;
    struct dirent* de;
    char           path[320];
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        unlink(path);
    }
    closedir(d);
    return rmdir(dir) == 0;
}

int dl_count_active(void) { return njobs; }

const char* dl_current(int* percent, int* kbps) {
    if (!cur_guid[0]) return NULL;
    *percent = cur_total > 0 ? (int)(cur_done * 100 / cur_total) : 0;
    *kbps    = cur_kbps;
    return cur_title;
}

static int cmp_mtime(const void* a, const void* b) { return 0; }

int dl_list(dl_item_t** out) {
    *out    = NULL;
    DIR* d  = opendir(DL_ROOT);
    if (!d) return 0;
    int        n = 0, cap = 0;
    dl_item_t* items = NULL;
    struct dirent* de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.' || strlen(de->d_name) < 8) continue;
        char path[200];
        snprintf(path, sizeof(path), DL_ROOT "/%s/meta.json", de->d_name);
        char* json = read_text(path, 256 << 10);
        if (!json) continue;
        event_t e;
        recs_t  r;
        if (api_event_from_json(json, &e, &r)) {
            if (n == cap) {
                cap             = cap ? cap * 2 : 32;
                dl_item_t* ni   = heap_caps_realloc(items, cap * sizeof(dl_item_t), MALLOC_CAP_SPIRAM);
                if (!ni) break;
                items = ni;
            }
            dl_item_t* it = &items[n++];
            snprintf(it->guid, sizeof(it->guid), "%s", de->d_name);
            snprintf(it->title, sizeof(it->title), "%s", e.title);
            snprintf(it->conf, sizeof(it->conf), "%s", e.conf);
            snprintf(path, sizeof(path), DL_ROOT "/%s/video.mp4", de->d_name);
            it->complete = exists(path);
            api_free_events(NULL, 0);
            event_t* tmp = heap_caps_malloc(sizeof(event_t), MALLOC_CAP_SPIRAM);
            if (tmp) {
                *tmp = e;
                api_free_events(tmp, 1);
            }
        }
        free(json);
    }
    closedir(d);
    (void)cmp_mtime;
    *out = items;
    return n;
}
