// Tailscale (MicroLink) for the SSH terminal: the badge joins your tailnet as its own node.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    TS_OFF,         // switched off in the settings
    TS_WAITING,     // waiting for WiFi
    TS_STARTING,    // talking to the control server
    TS_NEEDS_LOGIN, // open the login URL (tsnet_login_url) to add the badge
    TS_CONNECTED,
    TS_ERROR,       // see tsnet_state_text()
} ts_state_t;

void        tsnet_start(void);  // if enabled in the settings (background)
void        tsnet_stop(void);
void        tsnet_logout(void);  // stop and forget this node's keys (it must log in again)
ts_state_t  tsnet_state(void);
const char* tsnet_state_text(void);
bool        tsnet_login_url(char* buf, size_t len);
uint32_t    tsnet_my_ip(void);  // host byte order, 0 if none

// Tailnet address for a host name or 100.x address; 0 if it is not on the tailnet.
uint32_t tsnet_lookup(const char* host);
// Connected TCP socket over the tailnet, or -1 (err gets a reason).
int      tsnet_connect(uint32_t ip, int port, int timeout_ms, char* err, size_t err_len);

int  tsnet_peer_count(void);
bool tsnet_peer(int index, char* name, size_t name_len, uint32_t* ip, bool* online, bool* direct);

void tsnet_ip_str(uint32_t ip, char* buf);  // buf >= 16
