#include "store.h"
#include <dirent.h>
#include <stddef.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bsp/storage.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "font.h"
#include "theme.h"
#include "wgnet.h"

static const char* TAG = "store";

EXT_RAM_BSS_ATTR host_t hosts[MAX_HOSTS];
int        hosts_count;
settings_t settings = {.theme = 0, .font = 1, .status_bar = true, .scrollback = 1000, .ts_name = "why2025-badge",
                       .keepalive = 30, .auto_reconnect = true, .bell = BELL_FLASH};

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

void host_defaults(host_t* h, int type) {
    memset(h, 0, sizeof(*h));
    h->type = type;
    h->port = 22;
    h->ser  = (serial_cfg_t){.port       = SER_USB,
                             .baud       = 115200,
                             .data_bits  = 8,
                             .tx_pin     = 7,  // addon connector GPIO0
                             .rx_pin     = 5,  // addon connector GPIO1
                             .rts_pin    = -1,
                             .cts_pin    = -1,
                             .rx_newline = RXNL_ASIS,
                             .dtr        = true,
                             .rts        = true};
}

// ---- key = value files ----

static char* kv_split(char* line, char** val) {
    line[strcspn(line, "\r\n")] = 0;
    char* eq = strchr(line, '=');
    if (!eq || line[0] == '#') return NULL;
    *eq  = 0;
    *val = eq + 1;
    return line;
}

static void load_settings(void) {
    FILE* f = fopen(STORE_DIR "/settings.txt", "r");
    if (!f) return;
    char line[96];
    while (fgets(line, sizeof(line), f)) {
        char* v;
        char* k = kv_split(line, &v);
        if (!k) continue;
        int n = atoi(v);
        if (!strcmp(k, "theme") && n >= 0 && n < themes_count) settings.theme = n;
        if (!strcmp(k, "font") && n >= 0 && n < fonts_count) settings.font = n;
        if (!strcmp(k, "status_bar")) settings.status_bar = n != 0;
        if (!strcmp(k, "scrollback") && n >= 0 && n <= 5000) settings.scrollback = n;
        if (!strcmp(k, "tailscale")) settings.tailscale = n != 0;
        if (!strcmp(k, "wireguard")) settings.wireguard = n != 0;
        if (!strcmp(k, "ts_name")) strlcpy(settings.ts_name, v, sizeof(settings.ts_name));
        if (!strcmp(k, "keepalive") && n >= 0 && n <= 3600) settings.keepalive = n;
        if (!strcmp(k, "auto_reconnect")) settings.auto_reconnect = n != 0;
        if (!strcmp(k, "bell")) settings.bell = n & 7;
    }
    fclose(f);
}

void settings_save(void) {
    FILE* f = fopen(STORE_DIR "/settings.txt", "w");
    if (!f) return;
    fprintf(f,
            "theme=%d\nfont=%d\nstatus_bar=%d\nscrollback=%d\ntailscale=%d\nts_name=%s\nwireguard=%d\nkeepalive=%d\n"
            "auto_reconnect=%d\nbell=%d\n",
            settings.theme, settings.font, settings.status_bar ? 1 : 0, settings.scrollback, settings.tailscale ? 1 : 0,
            settings.ts_name, settings.wireguard ? 1 : 0, settings.keepalive, settings.auto_reconnect ? 1 : 0,
            settings.bell);
    fclose(f);
}

// ---- address book ----
// hosts.conf: one [host] block per entry with key = value lines (unknown keys are skipped, so new options can be
// added). The old hosts.txt (tab separated, SSH only) is read when there is no hosts.conf yet.

#define HOSTS_CONF STORE_DIR "/hosts.conf"

typedef enum { F_STR, F_INT, F_BOOL } ftype_t;
typedef struct {
    const char* key;
    ftype_t     type;
    size_t      off, len;
} field_t;
#define FS(k, m) {k, F_STR, offsetof(host_t, m), sizeof(((host_t*)0)->m)}
#define FI(k, m) {k, F_INT, offsetof(host_t, m), 0}
#define FB(k, m) {k, F_BOOL, offsetof(host_t, m), 0}
static const field_t host_fields[] = {
    FI("type", type),
    FS("name", name),
    FS("user", user),
    FS("host", host),
    FI("port", port),
    FS("key", key),
    FI("via", via),
    FS("jump", jump),
    FS("command", command),
    FB("command_exec", command_exec),
    FS("mac", mac),
    FS("wol_broadcast", wol_bcast),
    FI("wol_wait", wol_wait),
    FB("log", log),
    FI("serial_port", ser.port),
    FI("baud", ser.baud),
    FI("data_bits", ser.data_bits),
    FI("parity", ser.parity),
    FI("stop_bits", ser.stop_bits),
    FI("flow", ser.flow),
    FI("tx_pin", ser.tx_pin),
    FI("rx_pin", ser.rx_pin),
    FI("rts_pin", ser.rts_pin),
    FI("cts_pin", ser.cts_pin),
    FB("invert_tx", ser.invert_tx),
    FB("invert_rx", ser.invert_rx),
    FI("enter", ser.enter),
    FI("rx_newline", ser.rx_newline),
    FI("backspace", ser.backspace),
    FB("local_echo", ser.local_echo),
    FB("hex", ser.hex),
    FB("dtr", ser.dtr),
    FB("rts", ser.rts),
    FI("usb_device", ser.usb_device),
    FI("char_delay", ser.char_delay),
};

static void host_sanitize(host_t* h) {
    if (h->type != HOST_SERIAL) h->type = HOST_SSH;
    if (h->port <= 0 || h->port > 65535) h->port = 22;
    if (h->via < 0 || h->via >= HOST_VIA_COUNT) h->via = HOST_VIA_AUTO;
    serial_cfg_t* c = &h->ser;
    if (c->port < 0 || c->port >= SER_PORT_COUNT) c->port = SER_USB;
    if (c->baud < 50 || c->baud > 12000000) c->baud = 115200;
    if (c->data_bits < 5 || c->data_bits > 8) c->data_bits = 8;
    if (c->parity < 0 || c->parity > PAR_SPACE) c->parity = PAR_NONE;
    if (c->stop_bits < 0 || c->stop_bits > STOP_2) c->stop_bits = STOP_1;
    if (c->flow < 0 || c->flow > FLOW_XONXOFF) c->flow = FLOW_NONE;
    if (c->enter < 0 || c->enter > NL_CRLF) c->enter = NL_CR;
    if (c->rx_newline < 0 || c->rx_newline > RXNL_CR_CRLF) c->rx_newline = RXNL_ASIS;
    if (c->backspace < 0 || c->backspace > BS_BS) c->backspace = BS_DEL;
    if (c->usb_device < 0 || c->usb_device > 7) c->usb_device = 0;
    if (c->char_delay < 0 || c->char_delay > 1000) c->char_delay = 0;
    if (h->wol_wait < 0 || h->wol_wait > 600) h->wol_wait = 0;
}

static void load_hosts_txt(void) {
    FILE* f = fopen(STORE_DIR "/hosts.txt", "r");
    if (!f) return;
    char line[256];
    while (hosts_count < MAX_HOSTS && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0] || line[0] == '#') continue;
        host_t h;
        host_defaults(&h, HOST_SSH);
        char* fields[7] = {0};
        char* p         = line;
        for (int i = 0; i < 7; i++) {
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
        if (fields[5]) h.via = atoi(fields[5]);
        if (fields[6]) strlcpy(h.jump, fields[6], sizeof(h.jump));
        host_sanitize(&h);
        hosts[hosts_count++] = h;
    }
    fclose(f);
}

static void load_hosts(void) {
    hosts_count = 0;
    FILE* f     = fopen(HOSTS_CONF, "r");
    if (!f) {
        load_hosts_txt();
        return;
    }
    char*   line = malloc(512);
    host_t* cur  = NULL;
    while (line && fgets(line, 512, f)) {
        if (!strncmp(line, "[host]", 6)) {
            if (cur) host_sanitize(cur);
            cur = hosts_count < MAX_HOSTS ? &hosts[hosts_count++] : NULL;
            if (cur) host_defaults(cur, HOST_SSH);
            continue;
        }
        char* v;
        char* k = cur ? kv_split(line, &v) : NULL;
        if (!k) continue;
        for (size_t i = 0; i < sizeof(host_fields) / sizeof(host_fields[0]); i++) {
            const field_t* fd = &host_fields[i];
            if (strcmp(fd->key, k)) continue;
            void* dst = (char*)cur + fd->off;
            if (fd->type == F_STR) strlcpy(dst, v, fd->len);
            else if (fd->type == F_INT) *(int*)dst = atoi(v);
            else *(bool*)dst = atoi(v) != 0;
        }
    }
    if (cur) host_sanitize(cur);
    // entries without a name or address are dropped
    int n = 0;
    for (int i = 0; i < hosts_count; i++)
        if (hosts[i].name[0] && (hosts[i].type == HOST_SERIAL || hosts[i].host[0])) hosts[n++] = hosts[i];
    hosts_count = n;
    free(line);
    fclose(f);
}

void hosts_save(void) {
    FILE* f = fopen(STORE_DIR "/hosts.tmp", "w");
    if (!f) return;
    fprintf(f, "# SSH terminal address book (type 0 = SSH, 1 = serial)\n");
    for (int i = 0; i < hosts_count; i++) {
        const host_t* h = &hosts[i];
        fprintf(f, "\n[host]\n");
        for (size_t j = 0; j < sizeof(host_fields) / sizeof(host_fields[0]); j++) {
            const field_t* fd  = &host_fields[j];
            const void*    src = (const char*)h + fd->off;
            if (fd->type == F_STR) {
                if (((const char*)src)[0]) fprintf(f, "%s=%s\n", fd->key, (const char*)src);
            } else if (fd->type == F_INT) {
                fprintf(f, "%s=%d\n", fd->key, *(const int*)src);
            } else {
                fprintf(f, "%s=%d\n", fd->key, *(const bool*)src ? 1 : 0);
            }
        }
    }
    bool ok = fclose(f) == 0;
    if (!ok) return;
    unlink(HOSTS_CONF);
    rename(STORE_DIR "/hosts.tmp", HOSTS_CONF);
}

// ---- snippets: snippets.txt, "name<TAB>text" per line ----

EXT_RAM_BSS_ATTR snippet_t snippets[MAX_SNIPPETS];
int                        snippets_count;

static void load_snippets(void) {
    snippets_count = 0;
    FILE* f        = fopen(STORE_DIR "/snippets.txt", "r");
    if (!f) {  // a few to start with
        static const snippet_t first[] = {{"tmux attach", "tmux new -A -s main\\n"},
                                          {"Disk space", "df -h\\n"},
                                          {"System load", "uptime\\n"},
                                          {"Exit", "exit\\n"}};
        memcpy(snippets, first, sizeof(first));
        snippets_count = sizeof(first) / sizeof(first[0]);
        return;
    }
    char line[256];
    while (snippets_count < MAX_SNIPPETS && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char* tab = strchr(line, '\t');
        if (!tab || line[0] == '#') continue;
        *tab = 0;
        strlcpy(snippets[snippets_count].name, line, NAME_LEN);
        strlcpy(snippets[snippets_count].text, tab + 1, sizeof(snippets[0].text));
        snippets_count++;
    }
    fclose(f);
}

void snippets_save(void) {
    FILE* f = fopen(STORE_DIR "/snippets.txt", "w");
    if (!f) return;
    fprintf(f, "# name<TAB>text (escapes: \\n \\r \\t \\e \\xNN \\\\)\n");
    for (int i = 0; i < snippets_count; i++) fprintf(f, "%s\t%s\n", snippets[i].name, snippets[i].text);
    fclose(f);
}

int snippet_decode(const char* in, char* out, int out_len) {
    int n = 0;
    for (const char* p = in; *p && n < out_len - 1; p++) {
        char c = *p;
        if (c == '\\' && p[1]) {
            p++;
            switch (*p) {
                case 'n': c = '\r'; break;  // Enter, as the keyboard sends it
                case 'r': c = '\r'; break;
                case 'l': c = '\n'; break;  // a bare line feed
                case 't': c = '\t'; break;
                case 'e': c = 0x1b; break;
                case 'x': {
                    int v = 0, k = 0;
                    while (k < 2 && p[1] && strchr("0123456789abcdefABCDEF", p[1])) {
                        char h = *++p;
                        v      = v * 16 + (h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10);
                        k++;
                    }
                    c = (char)v;
                    break;
                }
                default: c = *p; break;
            }
        }
        out[n++] = c;
    }
    out[n] = 0;
    return n;
}

const host_t* host_find(const char* name) {
    for (int i = 0; i < hosts_count; i++)
        if (!strcmp(hosts[i].name, name)) return &hosts[i];
    return NULL;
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
    load_snippets();
    wgnet_load();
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
