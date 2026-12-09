#include "store.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bsp/storage.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "theme.h"

static const char* TAG = "store";

settings_t settings = {.theme = 0};
star_t*    stars;
int        stars_count;
static int stars_cap;

static void strip(char* s) { s[strcspn(s, "\r\n")] = 0; }

static void load_settings(void) {
    FILE* f = fopen(STORE_DIR "/settings.txt", "r");
    if (!f) return;
    char line[160];
    while (fgets(line, sizeof(line), f)) {
        strip(line);
        int v;
        if (sscanf(line, "theme=%d", &v) == 1 && v >= 0 && v < themes_count) settings.theme = v;
        if (sscanf(line, "day=%d", &v) == 1 && v >= 0 && v < 16) settings.day = v;
        if (sscanf(line, "time=%d", &v) == 1 && v >= 0 && v < TIME_COUNT) settings.time = v;
        if (!strncmp(line, "room=", 5)) strlcpy(settings.room, line + 5, sizeof(settings.room));
        if (!strncmp(line, "language=", 9)) strlcpy(settings.language, line + 9, sizeof(settings.language));
        if (!strncmp(line, "track=", 6)) strlcpy(settings.track, line + 6, sizeof(settings.track));
    }
    fclose(f);
}

void settings_save(void) {
    FILE* f = fopen(STORE_DIR "/settings.tmp", "w");
    if (!f) return;
    fprintf(f, "theme=%d\nday=%d\ntime=%d\nroom=%s\nlanguage=%s\ntrack=%s\n", settings.theme, settings.day,
            settings.time, settings.room, settings.language, settings.track);
    fclose(f);
    unlink(STORE_DIR "/settings.txt");
    rename(STORE_DIR "/settings.tmp", STORE_DIR "/settings.txt");
}

static bool stars_grow(void) {
    if (stars_count < stars_cap) return true;
    int     cap = stars_cap ? stars_cap * 2 : 32;
    star_t* n   = heap_caps_realloc(stars, cap * sizeof(star_t), MALLOC_CAP_SPIRAM);
    if (!n) return false;
    stars     = n;
    stars_cap = cap;
    return true;
}

// stars.txt: guid <tab> start (unix time) <tab> room <tab> title
static void load_stars(void) {
    FILE* f = fopen(STORE_DIR "/stars.txt", "r");
    if (!f) return;
    char line[320];
    while (fgets(line, sizeof(line), f)) {
        strip(line);
        if (!line[0] || line[0] == '#') continue;
        char* fields[4] = {0};
        char* p         = line;
        for (int i = 0; i < 4; i++) {
            fields[i] = p;
            p         = p ? strchr(p, '\t') : NULL;
            if (p) *p++ = 0;
        }
        if (!fields[0][0] || star_find(fields[0]) >= 0 || !stars_grow()) continue;
        star_t* s = &stars[stars_count++];
        memset(s, 0, sizeof(*s));
        strlcpy(s->guid, fields[0], sizeof(s->guid));
        if (fields[1]) s->start = (time_t)atoll(fields[1]);
        if (fields[2]) strlcpy(s->room, fields[2], sizeof(s->room));
        if (fields[3]) strlcpy(s->title, fields[3], sizeof(s->title));
    }
    fclose(f);
}

void stars_save(void) {
    FILE* f = fopen(STORE_DIR "/stars.tmp", "w");
    if (!f) return;
    fprintf(f, "# guid\tstart\troom\ttitle\n");
    for (int i = 0; i < stars_count; i++)
        fprintf(f, "%s\t%lld\t%s\t%s\n", stars[i].guid, (long long)stars[i].start, stars[i].room, stars[i].title);
    fclose(f);
    unlink(STORE_DIR "/stars.txt");
    rename(STORE_DIR "/stars.tmp", STORE_DIR "/stars.txt");
}

int star_find(const char* guid) {
    for (int i = 0; i < stars_count; i++)
        if (!strcmp(stars[i].guid, guid)) return i;
    return -1;
}

// copy without tabs and newlines, which would break the file
static void clean_copy(char* dst, const char* src, size_t size) {
    strlcpy(dst, src ? src : "", size);
    for (char* p = dst; *p; p++)
        if (*p == '\t' || *p == '\n' || *p == '\r') *p = ' ';
}

void star_add(const char* guid, time_t start, const char* room, const char* title) {
    int i = star_find(guid);
    if (i < 0) {
        if (!stars_grow()) return;
        i = stars_count++;
        memset(&stars[i], 0, sizeof(stars[i]));
        strlcpy(stars[i].guid, guid, sizeof(stars[i].guid));
    }
    stars[i].start = start;
    clean_copy(stars[i].room, room, sizeof(stars[i].room));
    clean_copy(stars[i].title, title, sizeof(stars[i].title));
}

void star_remove(const char* guid) {
    int i = star_find(guid);
    if (i < 0) return;
    memmove(&stars[i], &stars[i + 1], (stars_count - i - 1) * sizeof(star_t));
    stars_count--;
}

bool store_init(void) {
    // The launcher formatted this partition; never format here (format_if_mount_failed = false in the BSP).
    esp_err_t res = bsp_storage_mount(BSP_STORAGE_TYPE_INTERNAL, "/int");
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "mounting /int failed: %s", esp_err_to_name(res));
        return false;
    }
    mkdir(STORE_DIR, 0700);
    load_settings();
    load_stars();
    return true;
}
