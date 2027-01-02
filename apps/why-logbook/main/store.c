#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "app.h"

settings_t settings;

// ---- settings ----

static const settings_t defaults = {
    .strength = 50, .size = ON_TANMATSU ? 18 : 20, .spacing = 100, .smooth = 1, .numbers = 1,
    .beside = ON_TANMATSU, .split = 50,
    .read_font = "Atkinson Hyperlegible", .source_font = "JetBrains Mono",
};

#define NUMBER(n, lo, hi) {#n, &settings.n, lo, hi, NULL, 0}
#define STRING(n)         {#n, NULL, 0, 0, settings.n, sizeof(settings.n)}
static const struct {
    const char* name;
    int*        value;
    int         lo, hi;
    char*       str;
    size_t      size;
} fields[] = {
    NUMBER(lang, 0, 1), NUMBER(theme, 0, 99), NUMBER(accent, 0, 99), NUMBER(pattern, 0, 99), NUMBER(strength, 0, 100),
    NUMBER(size, 12, 40), NUMBER(spacing, 80, 160), NUMBER(smooth, 0, 1), NUMBER(numbers, 0, 1),
    NUMBER(view, 0, 2), NUMBER(beside, 0, 1), NUMBER(split, 20, 80), NUMBER(dav_auto, 0, 1),
    STRING(read_font), STRING(source_font), STRING(dav_url), STRING(dav_user), STRING(dav_pass),
};
#define FIELDS (int)(sizeof(fields) / sizeof(fields[0]))

static void config_path(char* out, size_t size, const char* name) {
    snprintf(out, size, "%s/%s", plat_config_dir(), name);
}

// Never leaves half a file: written beside it first. FAT cannot rename over a file, so between the two steps the
// new text is only in the .tmp; recover() finishes that after a crash.
static bool write_file(const char* path, const char* text, size_t len) {
    char tmp[420];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) return false;
    FILE* f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(text, 1, len, f) == len;
    ok      = fflush(f) == 0 && ok;
    ok      = fsync(fileno(f)) == 0 && ok;
    ok      = fclose(f) == 0 && ok;
    if (!ok) {
        unlink(tmp);
        return false;
    }
    unlink(path);
    return rename(tmp, path) == 0;
}

void settings_load(void) {
    settings = defaults;
    char path[200], line[400];
    config_path(path, sizeof(path), "settings.txt");
    FILE* f = fopen(path, "r");
    if (!f) {
        strcat(path, ".tmp");
        f = fopen(path, "r");
    }
    while (f && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq++ = 0;
        for (int i = 0; i < FIELDS; i++) {
            if (strcmp(fields[i].name, line)) continue;
            if (fields[i].str) {
                snprintf(fields[i].str, fields[i].size, "%s", eq);
            } else {
                int v = atoi(eq);
                if (v >= fields[i].lo && v <= fields[i].hi) *fields[i].value = v;
            }
        }
    }
    if (f) fclose(f);
}

void settings_save(void) {
    char path[200], text[1500];
    int  n = 0;
    for (int i = 0; i < FIELDS; i++) {
        if (fields[i].str) n += snprintf(text + n, sizeof(text) - n, "%s=%s\n", fields[i].name, fields[i].str);
        else n += snprintf(text + n, sizeof(text) - n, "%s=%d\n", fields[i].name, *fields[i].value);
    }
    config_path(path, sizeof(path), "settings.txt");
    write_file(path, text, n);
}

void settings_apply(void) {
    fonts_select(fonts_find(settings.read_font), fonts_find(settings.source_font), settings.smooth);
    theme_apply(settings.theme < theme_count ? settings.theme : 0,
                settings.accent < accent_count ? settings.accent : 0,
                settings.pattern < pattern_count ? settings.pattern : 0, settings.strength);
}

void settings_reset_look(void) {
    settings_t old = settings;
    settings       = defaults;
    settings.view  = old.view;
    settings.lang  = old.lang;
    settings.dav_auto = old.dav_auto;
    memcpy(settings.dav_url, old.dav_url, sizeof(old.dav_url));
    memcpy(settings.dav_user, old.dav_user, sizeof(old.dav_user));
    memcpy(settings.dav_pass, old.dav_pass, sizeof(old.dav_pass));
}

// ---- notes ----

bool clock_ok(void) { return time(NULL) > 1767225600; }  // 2026-01-01

bool store_valid(const char* p) {
    size_t n = strlen(p);
    if (n >= PATH_MAX_ || n < 4 || strcasecmp(p + n - 3, ".md")) return false;
    const char* name = !strncmp(p, "journal/", 8) ? p + 8 : !strncmp(p, "notes/", 6) ? p + 6 : NULL;
    if (!name || *name == '.' || !*name) return false;
    for (const char* c = name; *c; c++)
        if ((uint8_t)*c < 32 || strchr("/\\:*?\"<>|", *c)) return false;
    return true;
}

bool store_join(const char* path, char* out, size_t size) {
    return snprintf(out, size, "%s/%s", plat_notes_dir(), path) < (int)size;
}

static void recover(const char* folder) {
    char dir[300], tmp[600], path[600];
    snprintf(dir, sizeof(dir), "%s/%s", plat_notes_dir(), folder);
    DIR* d = opendir(dir);
    for (struct dirent* e; d && (e = readdir(d));) {
        size_t n = strlen(e->d_name);
        if (n < 8 || strcmp(e->d_name + n - 7, ".md.tmp")) continue;
        snprintf(tmp, sizeof(tmp), "%s/%s", dir, e->d_name);
        snprintf(path, sizeof(path), "%s/%.*s", dir, (int)n - 4, e->d_name);
        struct stat st;
        if (stat(path, &st) == 0) unlink(tmp);  // the old text is still there: the new one may be cut off
        else rename(tmp, path);
    }
    if (d) closedir(d);
}

bool store_init(void) {
    static const char* const folders[] = {"", "/journal", "/notes", "/trash", "/screenshots", "/fonts"};
    char        path[300];
    struct stat st;
    for (int i = 0; i < 6; i++) {
        snprintf(path, sizeof(path), "%s%s", plat_notes_dir(), folders[i]);
        mkdir(path, 0755);
        if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    }
    recover("journal");
    recover("notes");
    return true;
}

bool store_exists(const char* path) {
    char        full[400];
    struct stat st;
    return store_join(path, full, sizeof(full)) && stat(full, &st) == 0;
}

// The first heading, else the file's name; that also for a conflict's copy, whose heading is the same as the other's
static void title_of(const char* full, const char* name, char* out, size_t size) {
    char  head[300];
    FILE* f = strstr(name, " (conflict") ? NULL : fopen(full, "rb");
    int   n = f ? fread(head, 1, sizeof(head) - 1, f) : 0;
    if (f) fclose(f);
    head[n] = 0;
    for (char* l = head; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
        if (*l != '#') continue;
        while (*l == '#') l++;
        if (*l++ != ' ') continue;
        size_t k = strcspn(l, "\r\n");
        if (k >= size) k = size - 1;
        while (k && ((uint8_t)l[k] & 0xC0) == 0x80) k--;
        memcpy(out, l, k);
        out[k] = 0;
        if (k) return;
        break;
    }
    snprintf(out, size, "%.*s", (int)strlen(name) - 3, name);
}

static int newest_first(const void* a, const void* b) {
    const note_t *x = a, *y = b;
    if (x->mtime != y->mtime) return x->mtime < y->mtime ? 1 : -1;
    return strcmp(y->path, x->path);
}

int store_scan(note_t** out) {
    static const char* const folders[] = {"journal", "notes"};
    int n = 0, cap = 0;
    *out  = NULL;
    plat_lock();
    for (int k = 0; k < 2; k++) {
        char dir[300];
        store_join(folders[k], dir, sizeof(dir));
        DIR* d = opendir(dir);
        for (struct dirent* e; d && (e = readdir(d));) {
            char path[300], full[600];
            snprintf(path, sizeof(path), "%s/%s", folders[k], e->d_name);
            struct stat st;
            if (!store_valid(path) || !store_join(path, full, sizeof(full)) || stat(full, &st)) continue;
            if (n == cap) {
                note_t* p = plat_realloc(*out, (cap + 64) * sizeof(note_t));
                if (!p) break;
                *out = p;
                cap += 64;
            }
            note_t* t = &(*out)[n++];
            snprintf(t->path, sizeof(t->path), "%s", path);
            t->mtime   = st.st_mtime;
            t->journal = k == 0;
            title_of(full, e->d_name, t->title, sizeof(t->title));
        }
        if (d) closedir(d);
    }
    plat_unlock();
    if (n) qsort(*out, n, sizeof(note_t), newest_first);
    return n;
}

bool store_read(const char* path, char** out, int* len) {
    char full[400];
    *out = NULL;
    *len = 0;
    if (!store_valid(path) || !store_join(path, full, sizeof(full))) return false;
    plat_lock();
    FILE* f  = fopen(full, "rb");
    bool  ok = false;
    if (f) {
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        rewind(f);
        if (size >= 0 && size <= 2 * 1024 * 1024 && (*out = plat_alloc(size + 1))) {
            ok = fread(*out, 1, size, f) == (size_t)size;
            *len = size;
        }
        fclose(f);
    }
    plat_unlock();
    if (!ok) free(*out), *out = NULL;
    return ok;
}

bool store_write(const char* path, const char* text, int len) {
    char full[400];
    if (!store_valid(path) || !store_join(path, full, sizeof(full))) return false;
    plat_lock();
    bool ok = write_file(full, text, len);
    plat_unlock();
    return ok;
}

bool store_trash(const char* path) {
    char full[400], to[400], rel[PATH_MAX_ + 40];
    if (!store_valid(path) || !store_join(path, full, sizeof(full))) return false;
    plat_lock();
    bool ok = false;
    for (int i = 0; i < 1000 && !ok; i++) {
        const char* name = strchr(path, '/') + 1;
        struct stat st;
        if (i) snprintf(rel, sizeof(rel), "trash/%.*s (%d).md", (int)strlen(name) - 3, name, i + 1);
        else snprintf(rel, sizeof(rel), "trash/%s", name);
        store_join(rel, to, sizeof(to));
        if (stat(to, &st) == 0) continue;
        ok = rename(full, to) == 0;
        if (!ok) break;
    }
    plat_unlock();
    return ok;
}

bool store_rename(const char* from, const char* to) {
    char a[400], b[400];
    if (!store_valid(from) || !store_valid(to) || store_exists(to)) return false;
    store_join(from, a, sizeof(a));
    store_join(to, b, sizeof(b));
    plat_lock();
    bool ok = rename(a, b) == 0;
    plat_unlock();
    return ok;
}

bool store_name(const char* title, char* path, size_t size) {
    char name[90];
    int  n = 0;
    for (const char* p = title; *p && n < 80;) {
        const char* q = p;
        uint32_t    c = utf8_next(&q);
        if (c < 32 || (c < 128 && strchr("/\\:*?\"<>|#", (char)c))) c = ' ';
        if (!(c == ' ' && (n == 0 || name[n - 1] == ' ')) && !(n == 0 && c == '.')) n += utf8_put(name + n, c);
        p = q;
    }
    while (n && (name[n - 1] == ' ' || name[n - 1] == '.')) n--;
    name[n] = 0;
    if (!n) {
        time_t    now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        if (clock_ok()) strftime(name, sizeof(name), "Note %Y-%m-%d %H%M", &tm);
        else strcpy(name, "Note");
    }
    for (int i = 1; i < 1000; i++) {
        if (i == 1) snprintf(path, size, "notes/%s.md", name);
        else snprintf(path, size, "notes/%s (%d).md", name, i);
        if (!store_exists(path)) return store_valid(path);
    }
    return false;
}

void store_day(time_t day, char* path, size_t size) {
    struct tm tm;
    localtime_r(&day, &tm);
    strftime(path, size, "journal/%Y-%m-%d.md", &tm);
}
