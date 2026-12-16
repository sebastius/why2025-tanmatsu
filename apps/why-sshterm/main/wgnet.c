// Plain WireGuard for the SSH terminal, on the WireGuard implementation that MicroLink brings along
// (components/microlink/components/wireguard_lwip). It is an lwIP netif of its own with its own UDP socket; it is
// never the default route: SSH sockets are bound to it (SO_BINDTODEVICE) when the host lies in AllowedIPs.
#include "wgnet.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netif.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"
#include "mbedtls/base64.h"
#include "net.h"
#include "wireguardif.h"
#include "x25519.h"

static const char* TAG = "wgnet";

wg_conf_t wg_conf;

static SemaphoreHandle_t lock;
static struct netif*     wg_if;  // our tunnel, NULL when down
static u8_t              peer_index = WIREGUARDIF_INVALID_INDEX;
static volatile bool     task_running, stop_requested;
static volatile int      state = WG_OFF;
static char              err_text[96];
static char              text[96];

static void ensure_lock(void) {
    if (!lock) lock = xSemaphoreCreateMutex();
}

// ---------- config ----------

static void trim(char* s) {
    char* p = s;
    while (isspace((unsigned char)*p)) p++;
    memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

bool wgnet_parse(const char* path, wg_conf_t* out, char* err, size_t err_len) {
    FILE* f = fopen(path, "r");
    if (!f) {
        snprintf(err, err_len, "Cannot open %s.", path);
        return false;
    }
    wg_conf_t c       = {.keepalive = 25};
    char      section = 0;  // 'I'nterface, 'P'eer
    int       peers = 0;
    char      line[256];
    while (fgets(line, sizeof(line), f)) {
        char* hash = strchr(line, '#');
        if (hash) *hash = 0;
        trim(line);
        if (!line[0]) continue;
        if (line[0] == '[') {
            section = !strncasecmp(line, "[interface]", 11) ? 'I' : !strncasecmp(line, "[peer]", 6) ? 'P' : '?';
            if (section == 'P') peers++;
            continue;
        }
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq       = 0;
        char* key = line;
        char* val = eq + 1;
        trim(key);
        trim(val);
        if (section == 'I') {
            if (!strcasecmp(key, "PrivateKey")) strlcpy(c.private_key, val, sizeof(c.private_key));
            else if (!strcasecmp(key, "Address") && !c.address[0]) strlcpy(c.address, val, sizeof(c.address));
            else if (!strcasecmp(key, "ListenPort")) c.listen_port = atoi(val);
        } else if (section == 'P' && peers == 1) {  // one peer: the first
            if (!strcasecmp(key, "PublicKey")) strlcpy(c.peer_public_key, val, sizeof(c.peer_public_key));
            else if (!strcasecmp(key, "PresharedKey")) strlcpy(c.preshared_key, val, sizeof(c.preshared_key));
            else if (!strcasecmp(key, "Endpoint")) strlcpy(c.endpoint, val, sizeof(c.endpoint));
            else if (!strcasecmp(key, "AllowedIPs")) {
                if (c.allowed_ips[0]) strlcat(c.allowed_ips, ", ", sizeof(c.allowed_ips));
                strlcat(c.allowed_ips, val, sizeof(c.allowed_ips));
            } else if (!strcasecmp(key, "PersistentKeepalive")) {
                c.keepalive = !strcasecmp(val, "off") ? 0 : atoi(val);
            }
        }
    }
    fclose(f);
    if (!c.private_key[0] && !c.peer_public_key[0]) {
        snprintf(err, err_len, "%s is not a WireGuard config (no [Interface] PrivateKey, no [Peer]).", path);
        return false;
    }
    *out = c;
    return true;
}

void wgnet_load(void) {
    char err[96];
    wg_conf_t c;
    if (wgnet_parse(WG_CONF_FILE, &c, err, sizeof(err))) wg_conf = c;
    else wg_conf = (wg_conf_t){.keepalive = 25};
}

bool wgnet_save(void) {
    FILE* f = fopen(STORE_DIR "/wireguard.tmp", "w");
    if (!f) return false;
    fprintf(f, "# WireGuard for the SSH terminal (wg-quick format; only these keys are used)\n[Interface]\n");
    if (wg_conf.private_key[0]) fprintf(f, "PrivateKey = %s\n", wg_conf.private_key);
    if (wg_conf.address[0]) fprintf(f, "Address = %s\n", wg_conf.address);
    if (wg_conf.listen_port) fprintf(f, "ListenPort = %d\n", wg_conf.listen_port);
    fprintf(f, "\n[Peer]\n");
    if (wg_conf.peer_public_key[0]) fprintf(f, "PublicKey = %s\n", wg_conf.peer_public_key);
    if (wg_conf.preshared_key[0]) fprintf(f, "PresharedKey = %s\n", wg_conf.preshared_key);
    if (wg_conf.endpoint[0]) fprintf(f, "Endpoint = %s\n", wg_conf.endpoint);
    if (wg_conf.allowed_ips[0]) fprintf(f, "AllowedIPs = %s\n", wg_conf.allowed_ips);
    fprintf(f, "PersistentKeepalive = %d\n", wg_conf.keepalive);
    bool ok = fclose(f) == 0;
    if (ok) {
        remove(WG_CONF_FILE);
        ok = rename(STORE_DIR "/wireguard.tmp", WG_CONF_FILE) == 0;
    }
    return ok;
}

static bool key_valid(const char* b64) {
    unsigned char raw[40];
    size_t        n = 0;
    return b64[0] && mbedtls_base64_decode(raw, sizeof(raw), &n, (const unsigned char*)b64, strlen(b64)) == 0 && n == 32;
}

// "a.b.c.d/n" (n optional: 32) into network and mask, host byte order.
static bool parse_prefix(const char* s, uint32_t* net, uint32_t* mask) {
    char buf[48];
    strlcpy(buf, s, sizeof(buf));
    trim(buf);
    int   bits  = 32;
    char* slash = strchr(buf, '/');
    if (slash) {
        *slash = 0;
        bits   = atoi(slash + 1);
        if (bits < 0 || bits > 32) return false;
    }
    struct in_addr a;
    if (strchr(buf, ':') || !inet_aton(buf, &a)) return false;  // IPv6 is not used
    *mask = bits ? 0xFFFFFFFFu << (32 - bits) : 0;
    *net  = ntohl(a.s_addr) & *mask;
    return true;
}

// The first IPv4 address of Address (with its prefix).
static bool own_address(const wg_conf_t* c, uint32_t* ip, uint32_t* mask) {
    char buf[48];
    strlcpy(buf, c->address, sizeof(buf));
    for (char* tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        char t[48];
        strlcpy(t, tok, sizeof(t));
        trim(t);
        char* slash = strchr(t, '/');
        int   bits  = slash ? atoi(slash + 1) : 32;
        if (slash) *slash = 0;
        struct in_addr a;
        if (strchr(t, ':') || !inet_aton(t, &a) || bits < 0 || bits > 32) continue;
        *ip   = ntohl(a.s_addr);
        *mask = bits ? 0xFFFFFFFFu << (32 - bits) : 0;
        return true;
    }
    return false;
}

#define MAX_ALLOWED 8
static int allowed_list(const wg_conf_t* c, uint32_t net[MAX_ALLOWED], uint32_t mask[MAX_ALLOWED]) {
    char buf[sizeof(c->allowed_ips)];
    strlcpy(buf, c->allowed_ips, sizeof(buf));
    int n = 0;
    for (char* tok = strtok(buf, ","); tok && n < MAX_ALLOWED; tok = strtok(NULL, ","))
        if (parse_prefix(tok, &net[n], &mask[n])) n++;
    return n;
}

const char* wgnet_incomplete(const wg_conf_t* c) {
    uint32_t ip, mask;
    if (!key_valid(c->private_key)) return "no private key";
    if (!key_valid(c->peer_public_key)) return "no peer public key";
    if (c->preshared_key[0] && !key_valid(c->preshared_key)) return "the preshared key is not valid";
    if (!c->endpoint[0] || !strrchr(c->endpoint, ':')) return "no endpoint (host:port)";
    uint32_t n[MAX_ALLOWED], m[MAX_ALLOWED];
    if (!own_address(c, &ip, &mask)) return "no IPv4 address for the badge";
    if (!allowed_list(c, n, m)) return "no IPv4 AllowedIPs";
    return NULL;
}

void wgnet_generate_key(void) {
    uint8_t key[32];
    esp_fill_random(key, sizeof(key));
    key[0] &= 248;
    key[31] = (key[31] & 127) | 64;
    size_t n = 0;
    mbedtls_base64_encode((unsigned char*)wg_conf.private_key, sizeof(wg_conf.private_key), &n, key, sizeof(key));
    wg_conf.private_key[n] = 0;
    memset(key, 0, sizeof(key));
}

bool wgnet_public_key(const char* private_b64, char* out) {
    uint8_t priv[40], pub[32];
    static const uint8_t basepoint[32] = {9};
    size_t  n = 0;
    out[0]    = 0;
    if (mbedtls_base64_decode(priv, sizeof(priv), &n, (const unsigned char*)private_b64, strlen(private_b64)) || n != 32)
        return false;
    bool ok = x25519(pub, priv, basepoint, 1) == 0;
    memset(priv, 0, sizeof(priv));
    if (!ok) return false;
    mbedtls_base64_encode((unsigned char*)out, WG_KEY_LEN, &n, pub, sizeof(pub));
    out[n] = 0;
    return true;
}

// ---------- the tunnel ----------

typedef struct {
    void (*fn)(void*);
    void*             arg;
    SemaphoreHandle_t done;
} tcpip_call_t;

static void tcpip_call_cb(void* p) {
    tcpip_call_t* c = p;
    c->fn(c->arg);
    xSemaphoreGive(c->done);
}

// lwIP's raw API (netif, UDP PCB, the WireGuard handshake that sends on it) belongs to the tcpip thread.
static bool in_tcpip(void (*fn)(void*), void* arg) {
    tcpip_call_t c = {fn, arg, xSemaphoreCreateBinary()};
    if (!c.done) return false;
    bool ok = tcpip_callback(tcpip_call_cb, &c) == ERR_OK;
    if (ok) xSemaphoreTake(c.done, portMAX_DELAY);
    vSemaphoreDelete(c.done);
    return ok;
}

typedef struct {
    struct netif*                netif;
    ip4_addr_t                   ip, mask, gw;
    struct wireguardif_init_data init;
    struct wireguardif_peer      peer;
    ip_addr_t                    second_ip, second_mask;
    bool                         has_second;
    u8_t                         index;
    const char*                  error;
} up_t;

static void up_cb(void* p) {
    up_t* u = p;
    if (!netif_add(u->netif, &u->ip, &u->mask, &u->gw, &u->init, wireguardif_init, tcpip_input)) {
        u->error = "could not create the tunnel interface";
        return;
    }
    u->netif->name[0] = 'w';  // "wvN": not "wg", which MicroLink's interface (outside netif_add) also uses
    u->netif->name[1] = 'v';
    netif_set_up(u->netif);
    if (wireguardif_add_peer(u->netif, &u->peer, &u->index) != ERR_OK) {
        u->error = "could not add the peer";
    } else {
        if (u->has_second) wireguardif_add_allowed_ip(u->netif, u->index, &u->second_ip, &u->second_mask);
        if (wireguardif_connect(u->netif, u->index) != ERR_OK) u->error = "could not start the handshake";
    }
    if (u->error) {
        netif_set_down(u->netif);
        netif_remove(u->netif);
        wireguardif_free(u->netif);
    }
}

static void down_cb(void* p) {
    struct netif* n = p;
    wireguardif_shutdown(n);
    netif_set_down(n);
    netif_remove(n);
    wireguardif_free(n);
}

typedef struct {
    ip_addr_t ip;
    u16_t     port;
} endpoint_t;

static void endpoint_cb(void* p) {
    endpoint_t* e = p;
    if (wg_if && peer_index != WIREGUARDIF_INVALID_INDEX) {
        wireguardif_update_endpoint(wg_if, peer_index, &e->ip, e->port);
        wireguardif_connect(wg_if, peer_index);
    }
}

static bool resolve_endpoint(ip_addr_t* ip, u16_t* port) {
    char host[80];
    strlcpy(host, wg_conf.endpoint, sizeof(host));
    char* colon = strrchr(host, ':');
    if (!colon) return false;
    *colon = 0;
    *port  = (u16_t)atoi(colon + 1);
    char* h = host;
    if (h[0] == '[') return false;  // IPv6 endpoint: not supported
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *res = NULL;
    if (getaddrinfo(h, NULL, &hints, &res) != 0 || !res) return false;
    struct sockaddr_in* sa = (struct sockaddr_in*)res->ai_addr;
    ip_addr_set_ip4_u32(ip, sa->sin_addr.s_addr);
    freeaddrinfo(res);
    return *port != 0;
}

static void set_error(const char* fmt, const char* arg) {
    snprintf(err_text, sizeof(err_text), fmt, arg);
    ESP_LOGW(TAG, "%s", err_text);
    state = WG_ERROR;
}

static void wait_or_stop(int ms) {
    for (int t = 0; t < ms && !stop_requested; t += 100) vTaskDelay(pdMS_TO_TICKS(100));
}

static void wg_task(void* arg) {
    for (;;) {
        state = WG_WAITING;
        while (!stop_requested && !net_is_connected()) vTaskDelay(pdMS_TO_TICKS(500));
        if (stop_requested) break;
        state = WG_STARTING;
        up_t       u = {0};
        endpoint_t e;
        if (!resolve_endpoint(&e.ip, &e.port)) {
            set_error("endpoint %s not found", wg_conf.endpoint);
            wait_or_stop(30000);  // DNS may come later (WiFi just up, captive portal...)
            if (stop_requested) break;
            continue;
        }
        uint32_t ip, mask, an[MAX_ALLOWED], am[MAX_ALLOWED];
        own_address(&wg_conf, &ip, &mask);
        int na = allowed_list(&wg_conf, an, am);
        ip4_addr_set_u32(&u.ip, htonl(ip));
        ip4_addr_set_u32(&u.mask, htonl(mask));
        ip4_addr_set_zero(&u.gw);
        u.init = (struct wireguardif_init_data){
            .private_key = wg_conf.private_key, .listen_port = (u16_t)wg_conf.listen_port, .own_socket = true};
        wireguardif_peer_init(&u.peer);
        u.peer.endpoint_ip  = e.ip;
        u.peer.endport_port = e.port;
        u.peer.public_key = wg_conf.peer_public_key;
        uint8_t psk[40];
        size_t  psk_len = 0;
        if (wg_conf.preshared_key[0] &&
            !mbedtls_base64_decode(psk, sizeof(psk), &psk_len, (const unsigned char*)wg_conf.preshared_key,
                                   strlen(wg_conf.preshared_key)) &&
            psk_len == 32)
            u.peer.preshared_key = psk;
        u.peer.keep_alive = (u16_t)wg_conf.keepalive;
        // The peer's allowed IPs filter what it may send us (at most 2 ranges here); more ranges: accept all,
        // routing on our side still follows the full list (wgnet_routes).
        if (na <= 2) {
            ip_addr_set_ip4_u32(&u.peer.allowed_ip, htonl(an[0]));
            ip_addr_set_ip4_u32(&u.peer.allowed_mask, htonl(am[0]));
            if (na == 2) {
                u.has_second = true;
                ip_addr_set_ip4_u32(&u.second_ip, htonl(an[1]));
                ip_addr_set_ip4_u32(&u.second_mask, htonl(am[1]));
            }
        } else {
            ip_addr_set_ip4_u32(&u.peer.allowed_ip, 0);
            ip_addr_set_ip4_u32(&u.peer.allowed_mask, 0);
        }
        u.netif = calloc(1, sizeof(struct netif));
        if (!u.netif || !in_tcpip(up_cb, &u) || u.error) {
            set_error("%s", u.error ? u.error : "out of memory");
            free(u.netif);
            memset(psk, 0, sizeof(psk));
            break;
        }
        memset(psk, 0, sizeof(psk));
        xSemaphoreTake(lock, portMAX_DELAY);
        wg_if      = u.netif;
        peer_index = u.index;
        xSemaphoreGive(lock);
        ESP_LOGI(TAG, "tunnel up as %s, handshake with %s", wg_conf.address, wg_conf.endpoint);
        // Watch the handshake; look the endpoint up again now and then while there is none (dynamic DNS).
        int down_s = 0;
        while (!stop_requested) {
            bool up = wireguardif_peer_is_up(wg_if, peer_index, NULL, NULL) == ERR_OK;
            state   = up ? WG_CONNECTED : WG_STARTING;
            down_s  = up ? 0 : down_s + 1;
            if (down_s && down_s % 120 == 0 && net_is_connected()) {
                if (resolve_endpoint(&e.ip, &e.port)) in_tcpip(endpoint_cb, &e);
            }
            wait_or_stop(1000);
        }
        break;
    }
    task_running = false;
    vTaskDelete(NULL);
}

void wgnet_start(void) {
    ensure_lock();
    if (!settings.wireguard || wg_if || task_running) return;
    if (wgnet_incomplete(&wg_conf)) {
        state = WG_UNSET;
        return;
    }
    stop_requested = false;
    task_running   = true;
    err_text[0]    = 0;
    xTaskCreatePinnedToCore(wg_task, "wgnet", 6144, NULL, 5, NULL, 1);
}

void wgnet_stop(void) {
    ensure_lock();
    stop_requested = true;
    while (task_running) vTaskDelay(pdMS_TO_TICKS(50));
    xSemaphoreTake(lock, portMAX_DELAY);
    if (wg_if) {
        in_tcpip(down_cb, wg_if);
        free(wg_if);
        wg_if      = NULL;
        peer_index = WIREGUARDIF_INVALID_INDEX;
    }
    state = WG_OFF;
    xSemaphoreGive(lock);
}

wg_state_t wgnet_state(void) {
    if (!settings.wireguard) return WG_OFF;
    if (state == WG_OFF || state == WG_UNSET) return wgnet_incomplete(&wg_conf) ? WG_UNSET : WG_OFF;
    return (wg_state_t)state;
}

const char* wgnet_state_text(void) {
    switch (wgnet_state()) {
        case WG_OFF: return settings.wireguard ? "stopped" : "off";
        case WG_UNSET: snprintf(text, sizeof(text), "not set up: %s", wgnet_incomplete(&wg_conf)); return text;
        case WG_WAITING: return "waiting for WiFi";
        case WG_STARTING: return "handshake...";
        case WG_CONNECTED: {
            uint32_t ip, mask;
            char     a[16] = "";
            if (own_address(&wg_conf, &ip, &mask)) {
                struct in_addr in = {.s_addr = htonl(ip)};
                inet_ntoa_r(in, a, sizeof(a));
            }
            snprintf(text, sizeof(text), "connected, %s", a);
            return text;
        }
        default: return err_text[0] ? err_text : "error";
    }
}

bool wgnet_routes(uint32_t ip, bool include_default) {
    if (!settings.wireguard) return false;
    uint32_t own, mask, an[MAX_ALLOWED], am[MAX_ALLOWED];
    if (own_address(&wg_conf, &own, &mask) && mask && (ip & mask) == (own & mask)) return true;
    int n = allowed_list(&wg_conf, an, am);
    for (int i = 0; i < n; i++) {
        if (!am[i] && !include_default) continue;
        if ((ip & am[i]) == an[i]) return true;
    }
    return false;
}

int wgnet_connect(uint32_t ip, int port, int timeout_ms, char* err, size_t err_len) {
    char a[16];
    struct in_addr in = {.s_addr = htonl(ip)};
    inet_ntoa_r(in, a, sizeof(a));
    if (wgnet_state() != WG_CONNECTED && wgnet_state() != WG_STARTING) {
        snprintf(err, err_len, "WireGuard is not running (%s).", wgnet_state_text());
        return -1;
    }
    struct ifreq ifr = {0};
    xSemaphoreTake(lock, portMAX_DELAY);
    if (wg_if) snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%c%c%u", wg_if->name[0], wg_if->name[1], wg_if->num);
    xSemaphoreGive(lock);
    if (!ifr.ifr_name[0]) {
        snprintf(err, err_len, "WireGuard is not running (%s).", wgnet_state_text());
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(err, err_len, "No socket (%d).", errno);
        return -1;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, &ifr, sizeof(ifr)) != 0) {
        snprintf(err, err_len, "Cannot use the WireGuard interface (%d).", errno);
        close(fd);
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr = in};
    int                rc = connect(fd, (struct sockaddr*)&sa, sizeof(sa));
    if (rc != 0 && errno == EINPROGRESS) {
        fd_set w;
        FD_ZERO(&w);
        FD_SET(fd, &w);
        struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        rc                = select(fd + 1, NULL, &w, NULL, &tv) == 1 ? 0 : -1;
        int       soerr   = 0;
        socklen_t len     = sizeof(soerr);
        if (rc == 0 && (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len) != 0 || soerr)) rc = -1;
    }
    if (rc != 0) {
        snprintf(err, err_len, "No TCP connection to %s:%d through WireGuard (%s).", a, port,
                 wgnet_state() == WG_CONNECTED ? "tunnel is up; is the host reachable from the peer?"
                                               : "no handshake with the peer yet");
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, flags);
    return fd;
}
