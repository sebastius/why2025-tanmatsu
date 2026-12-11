// The media.ccc.de API (https://api.media.ccc.de/public/...): conferences, talks, recordings
#include "api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "http.h"

static const char* TAG = "api";

static void* ps_malloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }

void api_init(void) {
    cJSON_Hooks h = {.malloc_fn = ps_malloc, .free_fn = free};
    cJSON_InitHooks(&h);
}

static char* dup(const char* s) {
    if (!s) s = "";
    size_t n = strlen(s) + 1;
    char*  d = ps_malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

static const char* str(cJSON* o, const char* key) {
    cJSON* v = cJSON_GetObjectItem(o, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}

static cJSON* get_json(const char* url, size_t max) {
    char*  body;
    size_t len;
    int    st = http_get(url, &body, &len, max);
    if (st != 200 || !body) {
        ESP_LOGW(TAG, "%s: HTTP %d", url, st);
        free(body);
        return NULL;
    }
    cJSON* j = cJSON_ParseWithLength(body, len);
    free(body);
    if (!j) ESP_LOGW(TAG, "%s: no JSON", url);
    return j;
}

static int cmp_conf(const void* a, const void* b) { return strcmp(((const conf_t*)b)->date, ((const conf_t*)a)->date); }

int api_conferences(conf_t** out) {
    *out    = NULL;
    cJSON* j = get_json(API_BASE "conferences", 4 << 20);
    if (!j) return -1;
    cJSON* arr = cJSON_GetObjectItem(j, "conferences");
    int    n   = cJSON_GetArraySize(arr), k = 0;
    conf_t* c  = heap_caps_calloc(n ? n : 1, sizeof(conf_t), MALLOC_CAP_SPIRAM);
    cJSON*  it;
    cJSON_ArrayForEach(it, arr) {
        if (!c) break;
        const char* last = str(it, "event_last_released_at");
        if (!last[0]) continue;  // nothing released (yet)
        c[k].slug  = dup(str(it, "slug"));
        c[k].title = dup(str(it, "title"));
        char d[11];
        snprintf(d, sizeof(d), "%.10s", last);
        c[k].date = dup(d);
        c[k].url  = dup(str(it, "url"));
        k++;
    }
    cJSON_Delete(j);
    if (c) qsort(c, k, sizeof(conf_t), cmp_conf);
    *out = c;
    return c ? k : -1;
}

static void persons(cJSON* ev, char* out, size_t len) {
    out[0] = 0;
    cJSON* p;
    cJSON_ArrayForEach(p, cJSON_GetObjectItem(ev, "persons")) {
        if (!cJSON_IsString(p)) continue;
        size_t l = strlen(out);
        snprintf(out + l, len - l, "%s%s", l ? ", " : "", p->valuestring);
    }
}

static void parse_event(cJSON* it, event_t* e) {
    memset(e, 0, sizeof(*e));
    snprintf(e->guid, sizeof(e->guid), "%s", str(it, "guid"));
    e->title    = dup(str(it, "title"));
    e->subtitle = dup(str(it, "subtitle"));
    char p[256];
    persons(it, p, sizeof(p));
    e->persons = dup(p);
    e->desc    = dup(str(it, "description"));
    e->conf    = dup(str(it, "conference_title"));
    char d[11];
    const char* date = str(it, "date");
    if (!date[0]) date = str(it, "release_date");
    snprintf(d, sizeof(d), "%.10s", date);
    e->date         = dup(d);
    e->lang         = dup(str(it, "original_language"));
    e->url          = dup(str(it, "url"));
    e->thumb_url    = dup(str(it, "thumb_url"));
    e->timeline_url = dup(str(it, "timeline_url"));
    e->thumbs_url   = dup(str(it, "thumbnails_url"));
    e->slug         = dup(str(it, "slug"));
    cJSON* v        = cJSON_GetObjectItem(it, "duration");
    if (!cJSON_IsNumber(v)) v = cJSON_GetObjectItem(it, "length");
    e->duration = cJSON_IsNumber(v) ? v->valueint : 0;
    v           = cJSON_GetObjectItem(it, "view_count");
    e->views    = cJSON_IsNumber(v) ? v->valueint : 0;
}

static int cmp_event(const void* a, const void* b) {
    return strcmp(((const event_t*)b)->date, ((const event_t*)a)->date);
}

int api_events(const char* url, event_t** out, bool sort_by_date) {
    *out    = NULL;
    cJSON* j = get_json(url, 6 << 20);
    if (!j) return -1;
    cJSON*   arr = cJSON_GetObjectItem(j, "events");
    int      n   = cJSON_GetArraySize(arr), k = 0;
    event_t* e   = heap_caps_calloc(n ? n : 1, sizeof(event_t), MALLOC_CAP_SPIRAM);
    cJSON*   it;
    cJSON_ArrayForEach(it, arr) {
        if (!e) break;
        parse_event(it, &e[k++]);
    }
    cJSON_Delete(j);
    if (e && sort_by_date) qsort(e, k, sizeof(event_t), cmp_event);
    *out = e;
    return e ? k : -1;
}

bool api_recordings(const char* event_url, recs_t* r) {
    memset(r, 0, sizeof(*r));
    cJSON* j = get_json(event_url, 1 << 20);
    if (!j) return false;
    cJSON* it;
    int    best = -1;  // 2: h264-sd, 1: h264-hd
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(j, "recordings")) {
        const char* mime   = str(it, "mime_type");
        const char* folder = str(it, "folder");
        cJSON*      h      = cJSON_GetObjectItem(it, "height");
        cJSON*      sz     = cJSON_GetObjectItem(it, "size");
        if (strcmp(mime, "text/vtt") == 0 && r->nsubs < 8) {
            rec_t* s = &r->subs[r->nsubs++];
            snprintf(s->url, sizeof(s->url), "%s", str(it, "recording_url"));
            snprintf(s->lang, sizeof(s->lang), "%s", str(it, "language"));
            continue;
        }
        if (strcmp(mime, "video/mp4") != 0) continue;
        int rank = strcmp(folder, "h264-sd") == 0 ? 2 : strncmp(folder, "h264-hd", 7) == 0 ? 1 : 0;
        if (rank <= best) continue;
        best = rank;
        snprintf(r->video.url, sizeof(r->video.url), "%s", str(it, "recording_url"));
        snprintf(r->video.lang, sizeof(r->video.lang), "%s", str(it, "language"));
        r->video.height  = cJSON_IsNumber(h) ? h->valueint : 0;
        r->video.size_mb = cJSON_IsNumber(sz) ? sz->valueint : 0;
    }
    r->has_video = best == 2;
    r->hd_only   = best == 1;
    cJSON_Delete(j);
    return best > 0;
}

void api_free_conferences(conf_t* c, int n) {
    for (int i = 0; c && i < n; i++) {
        free(c[i].slug);
        free(c[i].title);
        free(c[i].date);
        free(c[i].url);
    }
    free(c);
}

static void free_event(event_t* e) {
    char** f[] = {&e->title, &e->subtitle, &e->persons, &e->desc, &e->conf, &e->date, &e->lang,
                  &e->url, &e->thumb_url, &e->timeline_url, &e->thumbs_url, &e->slug};
    for (size_t i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
        free(*f[i]);
        *f[i] = NULL;
    }
}

void api_free_events(event_t* e, int n) {
    for (int i = 0; e && i < n; i++) free_event(&e[i]);
    free(e);
}

char* api_event_to_json(const event_t* e, const recs_t* r) {
    cJSON* j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "guid", e->guid);
    cJSON_AddStringToObject(j, "title", e->title);
    cJSON_AddStringToObject(j, "subtitle", e->subtitle);
    cJSON* p = cJSON_AddArrayToObject(j, "persons");
    cJSON_AddItemToArray(p, cJSON_CreateString(e->persons));
    cJSON_AddStringToObject(j, "description", e->desc);
    cJSON_AddStringToObject(j, "conference_title", e->conf);
    cJSON_AddStringToObject(j, "date", e->date);
    cJSON_AddStringToObject(j, "original_language", e->lang);
    cJSON_AddStringToObject(j, "url", e->url);
    cJSON_AddStringToObject(j, "thumb_url", e->thumb_url);
    cJSON_AddStringToObject(j, "timeline_url", e->timeline_url);
    cJSON_AddStringToObject(j, "thumbnails_url", e->thumbs_url);
    cJSON_AddStringToObject(j, "slug", e->slug);
    cJSON_AddNumberToObject(j, "duration", e->duration);
    cJSON_AddNumberToObject(j, "view_count", e->views);
    cJSON_AddStringToObject(j, "video_lang", r->video.lang);
    cJSON_AddBoolToObject(j, "hd_only", r->hd_only);
    cJSON* subs = cJSON_AddArrayToObject(j, "subtitles");
    for (int i = 0; i < r->nsubs; i++) cJSON_AddItemToArray(subs, cJSON_CreateString(r->subs[i].lang));
    char* s = cJSON_Print(j);
    cJSON_Delete(j);
    return s;
}

bool api_event_from_json(const char* json, event_t* e, recs_t* r) {
    cJSON* j = cJSON_Parse(json);
    if (!j) return false;
    parse_event(j, e);
    memset(r, 0, sizeof(*r));
    snprintf(r->video.lang, sizeof(r->video.lang), "%s", str(j, "video_lang"));
    r->hd_only   = cJSON_IsTrue(cJSON_GetObjectItem(j, "hd_only"));
    r->has_video = !r->hd_only;
    cJSON* it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(j, "subtitles")) {
        if (cJSON_IsString(it) && r->nsubs < 8) snprintf(r->subs[r->nsubs++].lang, sizeof(r->subs[0].lang), "%s", it->valuestring);
    }
    cJSON_Delete(j);
    return true;
}
