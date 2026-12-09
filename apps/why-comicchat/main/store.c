#include "store.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bsp/storage.h"
#include "esp_log.h"
#include "esp_random.h"
#include "font.h"
#include "theme.h"

static const char* TAG = "store";

server_t   servers[MAX_SERVERS];
int        servers_count;
settings_t settings = {.theme = 0, .text_font = 1, .text_theme = 0, .realname = "Comic Chat on a WHY2025 badge", .character = -1, .background = 3};

static const server_t default_servers[] = {
    {"Libera.Chat", "irc.libera.chat", 6697, true, "#comicchat", "", SERVER_IRC, "", "", ""},
    {"OFTC", "irc.oftc.net", 6697, true, "", "", SERVER_IRC, "", "", ""},
    {"hackint", "irc.hackint.org", 6697, true, "", "", SERVER_IRC, "", "", ""},
};

static void strip(char* s) { s[strcspn(s, "\r\n")] = 0; }

static void load_settings(void) {
    FILE* f = fopen(STORE_DIR "/settings.txt", "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        strip(line);
        int v;
        if (sscanf(line, "theme=%d", &v) == 1 && v >= 0 && v < themes_count) settings.theme = v;
        if (sscanf(line, "character=%d", &v) == 1 && v >= -1 && v < 250) settings.character = v;
        if (sscanf(line, "background=%d", &v) == 1 && v >= 0 && v < 64) settings.background = v;
        if (sscanf(line, "text_mode=%d", &v) == 1) settings.text_mode = v != 0;
        if (sscanf(line, "text_font=%d", &v) == 1 && v >= 0 && v < fonts_count) settings.text_font = v;
        if (sscanf(line, "text_theme=%d", &v) == 1 && v >= 0 && v < themes_count) settings.text_theme = v;
        if (!strncmp(line, "nick=", 5)) strlcpy(settings.nick, line + 5, sizeof(settings.nick));
        if (!strncmp(line, "realname=", 9)) strlcpy(settings.realname, line + 9, sizeof(settings.realname));
    }
    fclose(f);
}

void settings_save(void) {
    FILE* f = fopen(STORE_DIR "/settings.tmp", "w");
    if (!f) return;
    fprintf(f, "theme=%d\nnick=%s\nrealname=%s\ncharacter=%d\nbackground=%d\ntext_mode=%d\ntext_font=%d\ntext_theme=%d\n",
            settings.theme, settings.nick, settings.realname, settings.character, settings.background,
            settings.text_mode ? 1 : 0, settings.text_font, settings.text_theme);
    fclose(f);
    unlink(STORE_DIR "/settings.txt");
    rename(STORE_DIR "/settings.tmp", STORE_DIR "/settings.txt");
}

static void load_servers(void) {
    servers_count = 0;
    FILE* f = fopen(STORE_DIR "/servers.txt", "r");
    if (!f) {
        servers_count = sizeof(default_servers) / sizeof(default_servers[0]);
        memcpy(servers, default_servers, sizeof(default_servers));
        return;
    }
    char line[700];
    while (servers_count < MAX_SERVERS && fgets(line, sizeof(line), f)) {
        strip(line);
        if (!line[0] || line[0] == '#') continue;
        char* fields[10] = {0};
        char* p          = line;
        for (int i = 0; i < 10; i++) {
            fields[i] = p;
            p         = p ? strchr(p, '\t') : NULL;
            if (p) *p++ = 0;
        }
        if (!fields[1] || !fields[1][0]) continue;
        server_t s = {.port = 6697, .tls = true};
        strlcpy(s.name, fields[0], sizeof(s.name));
        strlcpy(s.host, fields[1], sizeof(s.host));
        if (fields[2] && atoi(fields[2]) > 0) s.port = atoi(fields[2]);
        if (fields[3]) s.tls = atoi(fields[3]) != 0;
        if (fields[4]) strlcpy(s.channel, fields[4], sizeof(s.channel));
        if (fields[5]) strlcpy(s.password, fields[5], sizeof(s.password));
        if (fields[6]) s.kind = atoi(fields[6]) == SERVER_LOUNGE ? SERVER_LOUNGE : SERVER_IRC;
        if (fields[7]) strlcpy(s.path, fields[7], sizeof(s.path));
        if (fields[8]) strlcpy(s.user, fields[8], sizeof(s.user));
        if (fields[9]) strlcpy(s.token, fields[9], sizeof(s.token));
        servers[servers_count++] = s;
    }
    fclose(f);
}

void servers_save(void) {
    FILE* f = fopen(STORE_DIR "/servers.tmp", "w");
    if (!f) return;
    fprintf(f, "# name\thost\tport\ttls\tchannels\tpassword\tkind (0 IRC, 1 The Lounge)\tpath\tuser\ttoken\n");
    for (int i = 0; i < servers_count; i++)
        fprintf(f, "%s\t%s\t%d\t%d\t%s\t%s\t%d\t%s\t%s\t%s\n", servers[i].name, servers[i].host, servers[i].port,
                servers[i].tls ? 1 : 0, servers[i].channel, servers[i].password, servers[i].kind, servers[i].path,
                servers[i].user, servers[i].token);
    fclose(f);
    unlink(STORE_DIR "/servers.txt");
    rename(STORE_DIR "/servers.tmp", STORE_DIR "/servers.txt");
}

bool store_init(void) {
    bool ok = true;
    // The launcher formatted this partition; never format here (format_if_mount_failed = false in the BSP).
    esp_err_t res = bsp_storage_mount(BSP_STORAGE_TYPE_INTERNAL, "/int");
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "mounting /int failed: %s", esp_err_to_name(res));
        ok = false;
    } else {
        mkdir(STORE_DIR, 0700);
        load_settings();
    }
    load_servers();
    if (!settings.nick[0]) {  // first start: a nick of our own
        snprintf(settings.nick, sizeof(settings.nick), "badge%04u", (unsigned)(esp_random() % 10000));
        if (ok) settings_save();
    }
    return ok;
}
