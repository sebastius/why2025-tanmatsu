// Wake-on-LAN (see wol.h).
#include "wol.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include "esp_timer.h"
#include "ui.h"

bool wol_parse_mac(const char* text, unsigned char mac[6]) {
    int n = 0;
    for (const char* p = text; *p && n < 12; p++) {
        int v = (*p >= '0' && *p <= '9') ? *p - '0' : ((*p | 0x20) >= 'a' && (*p | 0x20) <= 'f') ? (*p | 0x20) - 'a' + 10 : -1;
        if (v < 0) {
            if (strchr(":-. ", *p)) continue;
            return false;
        }
        if (n % 2 == 0) mac[n / 2] = v << 4;
        else mac[n / 2] |= v;
        n++;
    }
    return n == 12;
}

bool wol_send(const char* text, const char* broadcast) {
    unsigned char mac[6], pkt[102];
    if (!wol_parse_mac(text, mac)) return false;
    memset(pkt, 0xFF, 6);
    for (int i = 0; i < 16; i++) memcpy(pkt + 6 + i * 6, mac, 6);
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return false;
    int on = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(9)};
    if (!broadcast || !broadcast[0] || !inet_aton(broadcast, &a.sin_addr)) a.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    bool ok = true;
    for (int i = 0; i < 3; i++) ok &= sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr*)&a, sizeof(a)) == sizeof(pkt);
    a.sin_port = htons(7);  // some devices listen there
    sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr*)&a, sizeof(a));
    close(s);
    return ok;
}

// Does host:port take a TCP connection within timeout_ms?
static bool answers(const char* host, int port, int timeout_ms) {
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *res = NULL;
    char            ps[8];
    snprintf(ps, sizeof(ps), "%d", port);
    if (getaddrinfo(host, ps, &hints, &res) != 0 || !res) return false;
    int  s  = socket(AF_INET, SOCK_STREAM, 0);
    bool ok = false;
    if (s >= 0) {
        fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
        int rc = connect(s, res->ai_addr, res->ai_addrlen);
        if (rc == 0) ok = true;
        else if (errno == EINPROGRESS) {
            fd_set w;
            FD_ZERO(&w);
            FD_SET(s, &w);
            struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
            int            err = 0;
            socklen_t      len = sizeof(err);
            ok = select(s + 1, NULL, &w, NULL, &tv) == 1 && getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && !err;
        }
        close(s);
    }
    freeaddrinfo(res);
    return ok;
}

void wol_wake(const host_t* h) {
    char text[160];
    snprintf(text, sizeof(text), "Is %s awake?", h->name);
    ui_busy("Wake-on-LAN", text);
    if (answers(h->host, h->port, 1500)) return;
    if (!wol_send(h->mac, h->wol_bcast)) {
        ui_message("Wake-on-LAN", "Could not send the magic packet (check the MAC address).");
        return;
    }
    int64_t end = esp_timer_get_time() + (int64_t)h->wol_wait * 1000000;
    for (int64_t now = esp_timer_get_time(); now < end; now = esp_timer_get_time()) {
        snprintf(text, sizeof(text), "Waking %s... waiting at most %d s more for it to answer.\n\nEsc: connect now",
                 h->name, (int)((end - now) / 1000000));
        ui_busy("Wake-on-LAN", text);
        ukey_t k;
        if (ui_get_key(&k, 10) && ui_is_back(&k)) return;
        if (answers(h->host, h->port, 2000)) return;
        if (ui_get_key(&k, 1000) && ui_is_back(&k)) return;
    }
}
