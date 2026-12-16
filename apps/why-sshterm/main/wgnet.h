// Plain WireGuard for the SSH terminal: one tunnel to one peer (a wg-quick style client config), next to Tailscale.
// The config lives in internal flash (WG_CONF_FILE, it holds the private key) and can be imported from the SD card.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "store.h"

#define WG_CONF_FILE STORE_DIR "/wireguard.conf"
#define WG_KEY_LEN   45  // base64 of 32 bytes + NUL

typedef struct {
    char private_key[WG_KEY_LEN];
    char address[48];        // this badge in the tunnel, "10.0.0.2/24" (the first IPv4 address is used)
    char peer_public_key[WG_KEY_LEN];
    char preshared_key[WG_KEY_LEN];  // "" = none
    char endpoint[80];       // "vpn.example.org:51820"
    char allowed_ips[160];   // "10.0.0.0/24, 192.168.1.0/24"; hosts in these ranges go through the tunnel
    int  keepalive;          // seconds, 0 = off
    int  listen_port;        // 0 = any
} wg_conf_t;

typedef enum {
    WG_OFF,        // switched off in the settings
    WG_UNSET,      // switched on, but the config is incomplete (wgnet_state_text says what is missing)
    WG_WAITING,    // waiting for WiFi
    WG_STARTING,   // resolving the endpoint, handshake
    WG_CONNECTED,  // handshake done
    WG_ERROR,      // see wgnet_state_text()
} wg_state_t;

extern wg_conf_t wg_conf;

void wgnet_load(void);   // WG_CONF_FILE into wg_conf (called by store_init)
bool wgnet_save(void);
// Parse a wg-quick config file (e.g. from the SD card) into *out; false and err set if it has no [Interface]/[Peer].
bool wgnet_parse(const char* path, wg_conf_t* out, char* err, size_t err_len);
// Missing piece of the config ("no private key", ...) or NULL when it can be started.
const char* wgnet_incomplete(const wg_conf_t* c);
void        wgnet_generate_key(void);  // new private key in wg_conf (not saved)
bool        wgnet_public_key(const char* private_b64, char* out);  // out >= WG_KEY_LEN

void        wgnet_start(void);  // if enabled and complete (background)
void        wgnet_stop(void);
wg_state_t  wgnet_state(void);
const char* wgnet_state_text(void);

// Is this IPv4 address (host byte order) reached through the tunnel (inside AllowedIPs or our own subnet)?
// With include_default false a 0.0.0.0/0 entry does not count (auto route: only hosts in a smaller range).
bool wgnet_routes(uint32_t ip, bool include_default);
// Connected TCP socket through the tunnel, or -1 (err gets a reason).
int  wgnet_connect(uint32_t ip, int port, int timeout_ms, char* err, size_t err_len);
