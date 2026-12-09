#pragma once
#include <stdbool.h>
#include <stddef.h>

#define STORE_DIR        "/int/sshterm"
#define STORE_KEYS_DIR   STORE_DIR "/keys"
#define STORE_KNOWNHOSTS STORE_DIR "/known_hosts"
#define SD_EXPORT_DIR    "/sd/sshterm"

#define MAX_HOSTS 64
#define MAX_KEYS  16
#define NAME_LEN  32

typedef struct {
    char name[NAME_LEN];
    char user[NAME_LEN];
    char host[64];
    int  port;
    char key[NAME_LEN];  // key name, "" = password only
    int  via;            // HOST_VIA_*
} host_t;

enum { HOST_VIA_AUTO = 0, HOST_VIA_DIRECT = 1, HOST_VIA_TAILSCALE = 2 };

typedef struct {
    int  theme;
    int  font;
    bool status_bar;
    int  scrollback;  // lines
    bool tailscale;
    char ts_name[NAME_LEN];  // device name on the tailnet
} settings_t;

extern host_t     hosts[MAX_HOSTS];
extern int        hosts_count;
extern settings_t settings;

bool store_init(void);  // mount /int, create the folders, load everything
void hosts_save(void);
void settings_save(void);

// Keys: STORE_KEYS_DIR/<name> (OpenSSH private key) and <name>.pub
int  keys_list(char names[][NAME_LEN], int max);
bool key_exists(const char* name);
void key_path(const char* name, char* out, size_t len, bool pub);
bool key_read_pub(const char* name, char* out, size_t len);  // "ssh-ed25519 AAAA... comment"
bool key_is_encrypted(const char* name);
bool key_delete(const char* name);
bool name_valid(const char* name);

// SD card (never formatted; only the folder SD_EXPORT_DIR is written)
bool sd_mount(void);
