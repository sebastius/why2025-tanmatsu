#include "store.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bsp/storage.h"
#include "esp_log.h"
#include "font.h"
#include "theme.h"

static const char* TAG = "store";

host_t     hosts[MAX_HOSTS];
int        hosts_count;
settings_t settings = {.theme = 0, .font = 1, .status_bar = true, .scrollback = 1000, .ts_name = "why2025-badge"};

static bool sd_mounted;

bool name_valid(const char* n) {
    if (!n[0]) return false;
    for (const char* p = n; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' ||
              *p == '_' || *p == '.'))
            return false;
    }
    return n[0] != '.';
}

static void load_settings(void) {
    FILE* f = fopen(STORE_DIR "/settings.txt", "r");
    if (!f) return;
    char line[64];
    while (fgets(line, sizeof(line), f)) {
        int v;
        if (sscanf(line, "theme=%d", &v) == 1 && v >= 0 && v < themes_count) settings.theme = v;
        if (sscanf(line, "font=%d", &v) == 1 && v >= 0 && v < fonts_count) settings.font = v;
        if (sscanf(line, "status_bar=%d", &v) == 1) settings.status_bar = v != 0;
        if (sscanf(line, "scrollback=%d", &v) == 1 && v >= 0 && v <= 5000) settings.scrollback = v;
        if (sscanf(line, "tailscale=%d", &v) == 1) settings.tailscale = v != 0;
        if (!strncmp(line, "ts_name=", 8)) {
            strlcpy(settings.ts_name, line + 8, sizeof(settings.ts_name));
            settings.ts_name[strcspn(settings.ts_name, "\r\n")] = 0;
        }
    }
    fclose(f);
}

void settings_save(void) {
    FILE* f = fopen(STORE_DIR "/settings.txt", "w");
    if (!f) return;
    fprintf(f, "theme=%d\nfont=%d\nstatus_bar=%d\nscrollback=%d\ntailscale=%d\nts_name=%s\n", settings.theme,
            settings.font, settings.status_bar ? 1 : 0, settings.scrollback, settings.tailscale ? 1 : 0, settings.ts_name);
    fclose(f);
}

static void load_hosts(void) {
    hosts_count = 0;
    FILE* f     = fopen(STORE_DIR "/hosts.txt", "r");
    if (!f) return;
    char line[256];
    while (hosts_count < MAX_HOSTS && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0] || line[0] == '#') continue;
        host_t h  = {.port = 22};
        char*  fields[6] = {0};
        char*  p  = line;
        for (int i = 0; i < 6; i++) {
            fields[i] = p;
            p         = p ? strchr(p, '\t') : NULL;
            if (p) *p++ = 0;
        }
        if (!fields[0] || !fields[2]) continue;
        strlcpy(h.name, fields[0], sizeof(h.name));
        if (fields[1]) strlcpy(h.user, fields[1], sizeof(h.user));
        strlcpy(h.host, fields[2], sizeof(h.host));
        if (fields[3] && atoi(fields[3]) > 0) h.port = atoi(fields[3]);
        if (fields[4]) strlcpy(h.key, fields[4], sizeof(h.key));
        if (fields[5] && atoi(fields[5]) >= 0 && atoi(fields[5]) <= 2) h.via = atoi(fields[5]);
        hosts[hosts_count++] = h;
    }
    fclose(f);
}

void hosts_save(void) {
    FILE* f = fopen(STORE_DIR "/hosts.tmp", "w");
    if (!f) return;
    fprintf(f, "# name\tuser\thost\tport\tkey\tvia (0 auto, 1 direct, 2 tailscale)\n");
    for (int i = 0; i < hosts_count; i++)
        fprintf(f, "%s\t%s\t%s\t%d\t%s\t%d\n", hosts[i].name, hosts[i].user, hosts[i].host, hosts[i].port, hosts[i].key,
                hosts[i].via);
    fclose(f);
    unlink(STORE_DIR "/hosts.txt");
    rename(STORE_DIR "/hosts.tmp", STORE_DIR "/hosts.txt");
}

bool store_init(void) {
    // The launcher formatted this partition; never format here (format_if_mount_failed = false in the BSP).
    esp_err_t res = bsp_storage_mount(BSP_STORAGE_TYPE_INTERNAL, "/int");
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "mounting /int failed: %s", esp_err_to_name(res));
        return false;
    }
    mkdir(STORE_DIR, 0700);
    mkdir(STORE_KEYS_DIR, 0700);
    load_settings();
    load_hosts();
    return true;
}

void key_path(const char* name, char* out, size_t len, bool pub) {
    snprintf(out, len, STORE_KEYS_DIR "/%s%s", name, pub ? ".pub" : "");
}

bool key_exists(const char* name) {
    char p[128];
    key_path(name, p, sizeof(p), false);
    struct stat st;
    return stat(p, &st) == 0;
}

int keys_list(char names[][NAME_LEN], int max) {
    DIR* d = opendir(STORE_KEYS_DIR);
    if (!d) return 0;
    int            n = 0;
    struct dirent* e;
    while (n < max && (e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l < 5 || strcmp(e->d_name + l - 4, ".pub") != 0 || l - 4 >= NAME_LEN) continue;
        memcpy(names[n], e->d_name, l - 4);
        names[n][l - 4] = 0;
        if (key_exists(names[n])) n++;
    }
    closedir(d);
    // sort by name
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && strcasecmp(names[j - 1], names[j]) > 0; j--) {
            char t[NAME_LEN];
            strcpy(t, names[j]);
            strcpy(names[j], names[j - 1]);
            strcpy(names[j - 1], t);
        }
    return n;
}

bool key_read_pub(const char* name, char* out, size_t len) {
    char p[128];
    key_path(name, p, sizeof(p), true);
    FILE* f = fopen(p, "r");
    if (!f) return false;
    bool ok = fgets(out, len, f) != NULL;
    fclose(f);
    if (ok) out[strcspn(out, "\r\n")] = 0;
    return ok;
}

bool key_is_encrypted(const char* name) {
    // OpenSSH format: the cipher name follows the magic; "none" means unencrypted.
    char p[128];
    key_path(name, p, sizeof(p), false);
    FILE* f = fopen(p, "r");
    if (!f) return false;
    char text[600] = {0};
    fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    // decode just enough base64 of the body to see the cipher name
    char* b = strstr(text, "-----\n");
    if (!b) return false;
    b += 6;
    static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint8_t            raw[64];
    int                n = 0, bits = 0;
    uint32_t           acc = 0;
    for (; *b && n < (int)sizeof(raw); b++) {
        const char* q = strchr(tbl, *b);
        if (!q || !*b) continue;
        acc = (acc << 6) | (uint32_t)(q - tbl);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            raw[n++] = (uint8_t)(acc >> bits);
        }
    }
    // "openssh-key-v1\0" (15) + uint32 len + cipher name
    if (n < 15 + 4 + 4 || memcmp(raw, "openssh-key-v1", 14) != 0) return false;
    uint32_t cl = (raw[15] << 24) | (raw[16] << 16) | (raw[17] << 8) | raw[18];
    return !(cl == 4 && memcmp(raw + 19, "none", 4) == 0);
}

bool key_delete(const char* name) {
    char p[128];
    key_path(name, p, sizeof(p), false);
    bool ok = unlink(p) == 0;
    key_path(name, p, sizeof(p), true);
    unlink(p);
    return ok;
}

bool sd_mount(void) {
    if (sd_mounted) return true;
    // The BSP never formats the card (format_if_mount_failed = false).
    sd_mounted = bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd") == ESP_OK;
    return sd_mounted;
}
