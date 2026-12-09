#include "sched.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "net.h"

static const char* TAG = "sched";

event_t* events;
int      events_count;
room_t   rooms[32];
int      rooms_count;
track_t  tracks[32];
int      tracks_count;
day_t    days[16];
int      days_count;
char     sched_version[96];
char     sched_title[96];

static char dir[32] = "/int/fahrplan";

const char* sched_dir(void) { return dir; }

// ---- memory: everything in PSRAM ----

static void* pmalloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }

// Strings of the Fahrplan in blocks, freed all at once when a new Fahrplan is read
typedef struct block {
    struct block* next;
    size_t        used, size;
    char          data[];
} block_t;

static char* arena_alloc(block_t** arena, size_t n) {
    block_t* b = *arena;
    if (!b || b->used + n > b->size) {
        size_t size = n > 60000 ? n : 60000;
        block_t* nb = pmalloc(sizeof(block_t) + size);
        if (!nb) return NULL;
        nb->next = b;
        nb->used = 0;
        nb->size = size;
        *arena = b = nb;
    }
    char* p = b->data + b->used;
    b->used += n;
    return p;
}

static void arena_free(block_t* b) {
    while (b) {
        block_t* n = b->next;
        free(b);
        b = n;
    }
}

static const char* adup(block_t** arena, const char* s) {
    if (!s) return "";
    size_t n = strlen(s) + 1;
    char*  p = arena_alloc(arena, n);
    if (!p) return "";
    memcpy(p, s, n);
    return p;
}

// ---- time ----

static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t  era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

// "2026-12-27T11:00:00+01:00" (or Z, or a date only) -> unix time, 0 on error
static time_t parse_iso(const char* s) {
    if (!s) return 0;
    int y, mo, d, h = 0, mi = 0, se = 0;
    if (sscanf(s, "%d-%d-%d", &y, &mo, &d) != 3) return 0;
    const char* t = strchr(s, 'T');
    int         off = 0;
    if (t) {
        sscanf(t + 1, "%d:%d:%d", &h, &mi, &se);
        const char* z = t + 1;
        while (*z && *z != '+' && *z != '-' && *z != 'Z') z++;
        int oh = 0, om = 0;
        if ((*z == '+' || *z == '-') && sscanf(z + 1, "%d:%d", &oh, &om) >= 1) off = (oh * 60 + om) * (*z == '-' ? -1 : 1);
    }
    return (time_t)(days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + se - off * 60);
}

// ---- text ----

static uint32_t parse_color(const char* s) {
    if (!s || s[0] != '#' || strlen(s) < 7) return 0x8B949E;
    return (uint32_t)strtoul(s + 1, NULL, 16) & 0xFFFFFF;
}

// Markdown of the descriptions as plain text: links show their text, no ** or __, bullets as •,
// no carriage returns, at most one empty line.
static const char* clean_text(block_t** arena, const char* s) {
    if (!s || !*s) return "";
    size_t n   = strlen(s);
    char*  out = arena_alloc(arena, n * 3 / 2 + 8);  // "- " (2) -> "• " (4)
    if (!out) return "";
    char* o           = out;
    int   newlines    = 0;
    bool  line_start  = true;
    for (const char* p = s; *p;) {
        if (*p == '\r') { p++; continue; }
        if (!strncmp(p, "\xE2\x80\xA8", 3)) { p += 3; *o++ = '\n'; newlines++; line_start = true; continue; }  // U+2028
        if (*p == '\n') {
            if (newlines < 2) *o++ = '\n';
            newlines++;
            line_start = true;
            p++;
            continue;
        }
        if (line_start) {
            while (*p == ' ' && p[1] == ' ') p++;
            if (*p == '#') {  // heading
                while (*p == '#') p++;
                while (*p == ' ') p++;
            } else if ((*p == '-' || *p == '*' || *p == '+') && p[1] == ' ') {
                memcpy(o, "\xE2\x80\xA2 ", 4);  // •
                o += 4;
                p += 2;
            }
            line_start = false;
            if (!*p) break;
            continue;
        }
        newlines = 0;
        if ((p[0] == '*' && p[1] == '*') || (p[0] == '_' && p[1] == '_')) { p += 2; continue; }
        if (*p == '[') {  // [text](url) -> text
            const char* close = strchr(p, ']');
            const char* nl    = strchr(p, '\n');
            if (close && (!nl || close < nl) && close[1] == '(') {
                const char* end = strchr(close, ')');
                if (end && (!nl || end < nl)) {
                    memcpy(o, p + 1, close - p - 1);
                    o += close - p - 1;
                    p = end + 1;
                    continue;
                }
            }
        }
        *o++ = *p++;
    }
    while (o > out && (o[-1] == '\n' || o[-1] == ' ')) o--;
    *o = 0;
    return out;
}

static const char* jstr(const cJSON* o, const char* key) {
    const cJSON* v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

// ---- reading the Fahrplan ----

static block_t* arena;

int sched_find(const char* guid) {
    for (int i = 0; i < events_count; i++)
        if (!strcmp(events[i].guid, guid)) return i;
    return -1;
}

const room_t* sched_room(const char* name) {
    for (int i = 0; i < rooms_count; i++)
        if (!strcmp(rooms[i].name, name)) return &rooms[i];
    return NULL;
}

static int room_order(const char* name) {
    for (int i = 0; i < rooms_count; i++)
        if (!strcmp(rooms[i].name, name)) return i;
    return rooms_count;
}

static int cmp_events(const void* a, const void* b) {
    const event_t *x = a, *y = b;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    return room_order(x->room) - room_order(y->room);
}

static char* read_file(const char* path, size_t* len) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* buf = n > 0 ? pmalloc(n + 1) : NULL;
    if (buf && fread(buf, 1, n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    if (buf) {
        buf[n] = 0;
        if (len) *len = n;
    }
    return buf;
}

static cJSON* conference_of(cJSON* root) {
    return cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root, "schedule"), "conference");
}

bool sched_load(void) {
    char path[64];
    snprintf(path, sizeof(path), "%s/schedule.json", dir);
    char* text = read_file(path, NULL);
    if (!text) return false;
    int64_t t0   = esp_log_timestamp();
    cJSON*  root = cJSON_Parse(text);
    free(text);
    cJSON* conf = conference_of(root);
    if (!conf) {
        ESP_LOGE(TAG, "%s: not a Fahrplan", path);
        cJSON_Delete(root);
        return false;
    }

    // build everything new, then swap: the old Fahrplan stays when this fails
    block_t* na = NULL;
    room_t   nrooms[32];
    track_t  ntracks[32];
    day_t    ndays[16];
    int      nr = 0, nt = 0, nd = 0, ne = 0;
    char     version[96], title[96];
    strlcpy(version, jstr(cJSON_GetObjectItemCaseSensitive(root, "schedule"), "version") ?: "", sizeof(version));
    strlcpy(title, jstr(conf, "title") ?: "Fahrplan", sizeof(title));

    const cJSON* it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(conf, "rooms")) {
        if (nr >= 32 || !jstr(it, "name")) continue;
        char hall[48] = "";
        strlcpy(hall, jstr(it, "description_en") ?: "", sizeof(hall));
        hall[strcspn(hall, "\r\n")] = 0;
        nrooms[nr++] = (room_t){adup(&na, jstr(it, "name")), adup(&na, hall)};
    }
    cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(conf, "tracks")) {
        if (nt >= 32 || !jstr(it, "name")) continue;
        ntracks[nt++] = (track_t){adup(&na, jstr(it, "name")), parse_color(jstr(it, "color"))};
    }
    int          total = 0;
    const cJSON* day;
    cJSON_ArrayForEach(day, cJSON_GetObjectItemCaseSensitive(conf, "days")) {
        const cJSON* room;
        cJSON_ArrayForEach(room, cJSON_GetObjectItemCaseSensitive(day, "rooms")) total += cJSON_GetArraySize(room);
    }
    event_t* nevents = pmalloc((total ? total : 1) * sizeof(event_t));
    if (!nevents) {
        cJSON_Delete(root);
        arena_free(na);
        return false;
    }
    cJSON_ArrayForEach(day, cJSON_GetObjectItemCaseSensitive(conf, "days")) {
        const cJSON* idx = cJSON_GetObjectItemCaseSensitive(day, "index");
        int          di  = cJSON_IsNumber(idx) ? idx->valueint : nd + 1;
        if (nd < 16) ndays[nd++] = (day_t){di, parse_iso(jstr(day, "day_start")), parse_iso(jstr(day, "day_end")),
                                           parse_iso(jstr(day, "date"))};
        const cJSON* room;
        cJSON_ArrayForEach(room, cJSON_GetObjectItemCaseSensitive(day, "rooms")) {
            const cJSON* e;
            cJSON_ArrayForEach(e, room) {
                if (ne >= total || !jstr(e, "guid") || !jstr(e, "title")) continue;
                event_t* ev = &nevents[ne++];
                memset(ev, 0, sizeof(*ev));
                ev->guid        = adup(&na, jstr(e, "guid"));
                ev->title       = adup(&na, jstr(e, "title"));
                ev->subtitle    = adup(&na, jstr(e, "subtitle"));
                ev->room        = adup(&na, jstr(e, "room") ?: room->string);
                ev->language    = adup(&na, jstr(e, "language"));
                ev->track       = adup(&na, jstr(e, "track"));
                ev->type        = adup(&na, jstr(e, "type"));
                ev->url         = adup(&na, jstr(e, "url"));
                ev->abstract    = clean_text(&na, jstr(e, "abstract"));
                ev->description = clean_text(&na, jstr(e, "description"));
                ev->day         = di;
                ev->start       = parse_iso(jstr(e, "date"));
                ev->end         = parse_iso(jstr(e, "end"));
                if (ev->end <= ev->start) {
                    int dh = 0, dm = 0;
                    sscanf(jstr(e, "duration") ?: "", "%d:%d", &dh, &dm);
                    ev->end = ev->start + dh * 3600 + dm * 60;
                }
                ev->color = 0x8B949E;
                for (int t = 0; t < nt; t++)
                    if (!strcmp(ntracks[t].name, ev->track)) ev->color = ntracks[t].color;
                // speakers, comma separated
                char         names[256] = "";
                const cJSON* p;
                cJSON_ArrayForEach(p, cJSON_GetObjectItemCaseSensitive(e, "persons")) {
                    const char* name = jstr(p, "public_name") ?: jstr(p, "name");
                    if (!name) continue;
                    if (names[0]) strlcat(names, ", ", sizeof(names));
                    strlcat(names, name, sizeof(names));
                }
                ev->persons = adup(&na, names);
            }
        }
    }
    cJSON_Delete(root);

    // swap in
    free(events);
    arena_free(arena);
    arena        = na;
    events       = nevents;
    events_count = ne;
    memcpy(rooms, nrooms, sizeof(room_t) * nr);
    rooms_count = nr;
    memcpy(tracks, ntracks, sizeof(track_t) * nt);
    tracks_count = nt;
    memcpy(days, ndays, sizeof(day_t) * nd);
    days_count = nd;
    strlcpy(sched_version, version, sizeof(sched_version));
    strlcpy(sched_title, title, sizeof(sched_title));
    qsort(events, events_count, sizeof(event_t), cmp_events);
    ESP_LOGI(TAG, "%d events, %d rooms, %d days, read in %d ms", events_count, rooms_count, days_count,
             (int)(esp_log_timestamp() - t0));
    return true;
}

// ---- update check ----

static volatile upd_state_t upd_state = UPD_IDLE;
static volatile bool        upd_new;
static char                 upd_error[64];
static SemaphoreHandle_t    upd_sem;
static char                 new_etag[96];

upd_state_t sched_update_state(void) { return upd_state; }
const char* sched_update_error(void) { return upd_error; }
void        sched_update_request(void) {
    if (upd_sem) xSemaphoreGive(upd_sem);
}

bool sched_update_take_new(void) {
    if (!upd_new) return false;
    upd_new = false;
    return true;
}

static esp_err_t http_event(esp_http_client_event_t* e) {
    if (e->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(e->header_key, "ETag"))
        strlcpy(new_etag, e->header_value, sizeof(new_etag));
    return ESP_OK;
}

static void read_etag(char* etag, size_t size) {
    char path[64];
    snprintf(path, sizeof(path), "%s/schedule.etag", dir);
    etag[0] = 0;
    FILE* f = fopen(path, "r");
    if (!f) return;
    if (fgets(etag, size, f)) etag[strcspn(etag, "\r\n")] = 0;
    fclose(f);
}

static bool write_file(const char* path, const char* data, size_t len) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, len, f) == len;
    return fclose(f) == 0 && ok;
}

// One check: UPD_NEW, UPD_SAME or UPD_FAILED
static upd_state_t check_once(void) {
    char json[64], tmp[64], etag_path[64], etag[96];
    snprintf(json, sizeof(json), "%s/schedule.json", dir);
    snprintf(tmp, sizeof(tmp), "%s/schedule.tmp", dir);
    snprintf(etag_path, sizeof(etag_path), "%s/schedule.etag", dir);
    struct stat st;
    if (stat(json, &st) == 0) read_etag(etag, sizeof(etag));
    else etag[0] = 0;  // no Fahrplan saved: always download

    new_etag[0]                   = 0;
    esp_http_client_config_t cfg  = {
         .url               = SCHED_URL,
         .crt_bundle_attach = esp_crt_bundle_attach,
         .event_handler     = http_event,
         .timeout_ms        = 20000,
         .buffer_size       = 8192,
         .user_agent        = "why2025-badge-fahrplan",
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        strlcpy(upd_error, "out of memory", sizeof(upd_error));
        return UPD_FAILED;
    }
    if (etag[0]) esp_http_client_set_header(c, "If-None-Match", etag);
    upd_state_t result = UPD_FAILED;
    char*       buf    = NULL;
    esp_err_t   err    = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        snprintf(upd_error, sizeof(upd_error), "connect: %s", esp_err_to_name(err));
        goto done;
    }
    int64_t length = esp_http_client_fetch_headers(c);
    int     status = esp_http_client_get_status_code(c);
    if (status == 304) {
        result = UPD_SAME;
        goto done;
    }
    if (status != 200) {
        snprintf(upd_error, sizeof(upd_error), "HTTP %d", status);
        goto done;
    }
    size_t cap = length > 0 ? (size_t)length + 1 : 1 << 20, len = 0;
    buf        = pmalloc(cap);
    for (;;) {
        if (!buf) {
            strlcpy(upd_error, "out of memory", sizeof(upd_error));
            goto done;
        }
        if (len + 4096 + 1 > cap) {
            char* nb = heap_caps_realloc(buf, cap * 2, MALLOC_CAP_SPIRAM);
            if (!nb) {
                free(buf);
                buf = NULL;
                continue;
            }
            buf = nb;
            cap *= 2;
        }
        int n = esp_http_client_read(c, buf + len, cap - len - 1);
        if (n < 0) {
            strlcpy(upd_error, "download broke off", sizeof(upd_error));
            goto done;
        }
        if (n == 0) break;
        len += n;
    }
    if (length > 0 && (int64_t)len != length) {
        strlcpy(upd_error, "download incomplete", sizeof(upd_error));
        goto done;
    }
    buf[len] = 0;
    // only a Fahrplan that reads replaces the one saved
    cJSON* root = cJSON_Parse(buf);
    bool   good = conference_of(root) != NULL;
    cJSON_Delete(root);
    if (!good) {
        strlcpy(upd_error, "not a Fahrplan", sizeof(upd_error));
        goto done;
    }
    if (!write_file(tmp, buf, len)) {
        strlcpy(upd_error, "could not save it", sizeof(upd_error));
        unlink(tmp);
        goto done;
    }
    unlink(json);
    rename(tmp, json);
    write_file(etag_path, new_etag, strlen(new_etag));
    ESP_LOGI(TAG, "new Fahrplan: %u bytes, ETag %s", (unsigned)len, new_etag);
    result = UPD_NEW;
done:
    free(buf);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return result;
}

static void update_task(void* arg) {
    bool checked = false;  // once successfully: from then on only on request
    for (;;) {
        // at start right away; after a failure before the first success again after a minute
        if (checked) xSemaphoreTake(upd_sem, portMAX_DELAY);
        else xSemaphoreTake(upd_sem, upd_state == UPD_IDLE ? 0 : pdMS_TO_TICKS(60000));
        upd_state = UPD_WAIT_WIFI;
        if (!net_wait_connected(30000)) {
            upd_state = UPD_NO_WIFI;
            continue;
        }
        upd_state     = UPD_BUSY;
        upd_state_t r = check_once();
        if (r == UPD_NEW) upd_new = true;
        if (r != UPD_FAILED) checked = true;
        upd_state = r;
    }
}

static void* hook_malloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }

void sched_init(void) {
    // cJSON makes thousands of small nodes: keep them out of the internal RAM
    cJSON_Hooks hooks = {.malloc_fn = hook_malloc, .free_fn = free};
    cJSON_InitHooks(&hooks);
    // the SD card when there is one (a new folder of its own), else the internal flash
    struct stat st;
    mkdir("/sd/fahrplan", 0777);
    if (stat("/sd/fahrplan", &st) == 0 && S_ISDIR(st.st_mode)) strlcpy(dir, "/sd/fahrplan", sizeof(dir));
    else mkdir(dir, 0777);
    ESP_LOGI(TAG, "Fahrplan kept in %s", dir);
}

void sched_update_start(void) {
    upd_sem = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCore(update_task, "fahrplan", 8192, NULL, 4, NULL, 1);
}
