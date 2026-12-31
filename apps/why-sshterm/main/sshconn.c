// SSH connections with libssh: host key check, authentication, terminal session, key management.
#include "sshconn.h"
#include <arpa/inet.h>
#include <libssh/libssh.h>
#include <libssh/server.h>  // ssh_send_keepalive (works for clients too: keepalive@openssh.com)
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "esp_log.h"
static const char* TAG __attribute__((unused)) = "ssh";
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gfx.h"
#include "screens.h"
#include "net.h"
#include "term.h"
#include "tsnet.h"
#include "wgnet.h"
#include "session.h"
#include "wol.h"
#include "ui.h"

void ssh_global_init(void) { ssh_init(); }

static void wipe(void* p, size_t n) {
    volatile uint8_t* v = p;
    while (n--) *v++ = 0;
}

// What was asked when connecting (per hop: 0 = the host, 1 = its jump host...), kept for reconnects of a session.
#define MAX_JUMPS 3
typedef struct {
    ssh_key key[MAX_JUMPS + 1];
    char    pass[MAX_JUMPS + 1][128];
    char    user[MAX_JUMPS + 1][NAME_LEN];
} creds_t;

static void creds_wipe(creds_t* c) {
    for (int i = 0; i <= MAX_JUMPS; i++) {
        if (c->key[i]) ssh_key_free(c->key[i]);
        c->key[i] = NULL;
    }
    wipe(c->pass, sizeof(c->pass));
}

static char route_text[48];  // how the last connection went: "Tailscale", "WireGuard", "via <jump host>", ""

static void host_label(const host_t* h, char* out, size_t len) {
    if (h->port != 22) snprintf(out, len, "%s@%s:%d", h->user, h->host, h->port);
    else snprintf(out, len, "%s@%s", h->user, h->host);
}

// Check the server's host key against known_hosts, asking the user about new keys.
static bool verify_host(ssh_session s, const host_t* h) {
    ssh_key key = NULL;
    if (ssh_get_server_publickey(s, &key) != SSH_OK) {
        ui_message("Connection failed", "Could not read the server's host key.");
        return false;
    }
    unsigned char* hash = NULL;
    size_t         hlen = 0;
    char*          fp   = NULL;
    if (ssh_get_publickey_hash(key, SSH_PUBLICKEY_HASH_SHA256, &hash, &hlen) == SSH_OK)
        fp = ssh_get_fingerprint_hash(SSH_PUBLICKEY_HASH_SHA256, hash, hlen);
    const char* type = ssh_key_type_to_char(ssh_key_type(key));
    ssh_clean_pubkey_hash(&hash);
    ssh_key_free(key);

    bool                  ok    = false;
    char                  text[512];
    enum ssh_known_hosts_e state = ssh_session_is_known_server(s);
    switch (state) {
        case SSH_KNOWN_HOSTS_OK: ok = true; break;
        case SSH_KNOWN_HOSTS_CHANGED:
        case SSH_KNOWN_HOSTS_OTHER:
            snprintf(text, sizeof(text),
                     "WARNING: the host key of %s has CHANGED!\n\nSomeone could be intercepting the connection, or the "
                     "server was reinstalled.\n\nNew %s key:\n%s\n\nNot connecting. If you trust the new key, use "
                     "'Forget host key' in the host menu.",
                     h->host, type ? type : "?", fp ? fp : "?");
            ui_message("Host key mismatch", text);
            break;
        case SSH_KNOWN_HOSTS_NOT_FOUND:
        case SSH_KNOWN_HOSTS_UNKNOWN:
            snprintf(text, sizeof(text),
                     "First connection to %s.\n\n%s key fingerprint:\n%s\n\nTrust this host and remember its key?",
                     h->host, type ? type : "?", fp ? fp : "?");
            if (ui_confirm("New host", text)) {
                if (ssh_session_update_known_hosts(s) != SSH_OK)
                    ui_message("Warning", "Could not save the host key; you will be asked again next time.");
                ok = true;
            }
            break;
        default:
            snprintf(text, sizeof(text), "Host key check failed: %s", ssh_get_error(s));
            ui_message("Error", text);
            break;
    }
    ssh_string_free_char(fp);
    return ok;
}

static bool auth_with_named_key(ssh_session s, const char* name, bool* tried, creds_t* c, int depth);

static bool auth_with_key(ssh_session s, const host_t* h, bool* tried, creds_t* c, int depth) {
    if (c && c->key[depth]) {
        *tried = true;
        ui_busy("Connecting", "Authenticating with key...");
        if (ssh_userauth_publickey(s, NULL, c->key[depth]) == SSH_AUTH_SUCCESS) return true;
    }
    if (h->key[0]) return key_exists(h->key) && auth_with_named_key(s, h->key, tried, c, depth);
    // No key chosen for this host (e.g. quick connect): try every key, like ssh with its default identities
    static char names[16][NAME_LEN];
    int         n = keys_list(names, 16);
    for (int pass = 0; pass < 2; pass++) {  // keys without a passphrase first
        for (int i = 0; i < n; i++) {
            if (key_is_encrypted(names[i]) == (pass == 1) && auth_with_named_key(s, names[i], tried, c, depth)) return true;
        }
    }
    return false;
}

static bool auth_with_named_key(ssh_session s, const char* name, bool* tried, creds_t* c, int depth) {
    char path[128];
    key_path(name, path, sizeof(path), false);
    ssh_key priv = NULL;
    if (key_is_encrypted(name)) {
        for (int attempt = 0; attempt < 3 && !priv; attempt++) {
            char pass[128] = "";
            char prompt[96];
            snprintf(prompt, sizeof(prompt), "Passphrase for key '%s'%s", name, attempt ? " (wrong, try again)" : "");
            if (!ui_input("Key passphrase", prompt, pass, sizeof(pass), true)) return false;
            ui_busy("Connecting", "Unlocking key...");
            if (ssh_pki_import_privkey_file(path, pass, NULL, NULL, &priv) != SSH_OK) priv = NULL;
            wipe(pass, sizeof(pass));
        }
    } else if (ssh_pki_import_privkey_file(path, NULL, NULL, NULL, &priv) != SSH_OK) {
        priv = NULL;
    }
    if (!priv) {
        ui_message("Key error", "Could not load the private key.");
        return false;
    }
    *tried = true;
    ui_busy("Connecting", "Authenticating with key...");
    int rc = ssh_userauth_publickey(s, NULL, priv);
    if (rc == SSH_AUTH_SUCCESS && c && !c->key[depth]) c->key[depth] = priv;  // for reconnects
    else ssh_key_free(priv);
    return rc == SSH_AUTH_SUCCESS;
}

static bool auth_with_password(ssh_session s, const host_t* h, int methods, creds_t* c, int depth) {
    char label[128];
    host_label(h, label, sizeof(label));
    if ((methods & SSH_AUTH_METHOD_PASSWORD) && c && c->pass[depth][0]) {
        ui_busy("Connecting", "Authenticating...");
        if (ssh_userauth_password(s, NULL, c->pass[depth]) == SSH_AUTH_SUCCESS) return true;
        wipe(c->pass[depth], sizeof(c->pass[depth]));
    }
    if (methods & SSH_AUTH_METHOD_PASSWORD) {
        for (int attempt = 0; attempt < 3; attempt++) {
            char pass[128] = "";
            char prompt[192];
            snprintf(prompt, sizeof(prompt), "Password for %s%s", label, attempt ? " (wrong, try again)" : "");
            if (!ui_input("Password", prompt, pass, sizeof(pass), true)) return false;
            ui_busy("Connecting", "Authenticating...");
            int rc = ssh_userauth_password(s, NULL, pass);
            if (rc == SSH_AUTH_SUCCESS && c) strlcpy(c->pass[depth], pass, sizeof(c->pass[depth]));
            wipe(pass, sizeof(pass));
            if (rc == SSH_AUTH_SUCCESS) return true;
            if (rc == SSH_AUTH_ERROR) return false;
        }
        return false;
    }
    if (methods & SSH_AUTH_METHOD_INTERACTIVE) {
        int rc = ssh_userauth_kbdint(s, NULL, NULL);
        while (rc == SSH_AUTH_INFO) {
            const char* name  = ssh_userauth_kbdint_getname(s);
            const char* instr = ssh_userauth_kbdint_getinstruction(s);
            int         n     = ssh_userauth_kbdint_getnprompts(s);
            for (int i = 0; i < n; i++) {
                char        echo   = 0;
                const char* prompt = ssh_userauth_kbdint_getprompt(s, i, &echo);
                char        text[384];
                snprintf(text, sizeof(text), "%s%s%s%s", instr && instr[0] ? instr : "", instr && instr[0] ? "\n" : "",
                         label, prompt ? "\n" : "");
                snprintf(text + strlen(text), sizeof(text) - strlen(text), "%s", prompt ? prompt : "");
                char answer[128] = "";
                if (!ui_input(name && name[0] ? name : "Login", text, answer, sizeof(answer), !echo)) return false;
                ssh_userauth_kbdint_setanswer(s, i, answer);
                wipe(answer, sizeof(answer));
            }
            ui_busy("Connecting", "Authenticating...");
            rc = ssh_userauth_kbdint(s, NULL, NULL);
        }
        return rc == SSH_AUTH_SUCCESS;
    }
    return false;
}

// Connect, check the host key and log in. NULL (after telling the user) on failure.
static int jump_connect(const host_t* h, const char* label, int depth, char* err, size_t err_len, creds_t* c);

static ssh_session open_session_at(const host_t* hin, bool prefer_password, int depth, creds_t* c);
static ssh_session open_session(const host_t* hin, bool prefer_password) {
    return open_session_at(hin, prefer_password, 0, NULL);
}

// depth: how many jump hosts lie before this one (a chain of jump hosts is followed up to MAX_JUMPS).
static ssh_session open_session_at(const host_t* hin, bool prefer_password, int depth, creds_t* c) {
    host_t h = *hin;
    if (!h.user[0] && c && c->user[depth][0]) strlcpy(h.user, c->user[depth], sizeof(h.user));
    if (!h.user[0]) {
        if (!ui_input("User name", "Log in as:", h.user, sizeof(h.user), false) || !h.user[0]) return NULL;
        if (c) strlcpy(c->user[depth], h.user, sizeof(c->user[depth]));
    }
    if (depth == 0) route_text[0] = 0;
    char label[160];
    host_label(&h, label, sizeof(label));
    if (!net_is_connected()) {
        ui_busy("Connecting", "Waiting for WiFi...");
        if (!net_wait_connected(20000)) {
            ui_message("No network", "Not connected to WiFi. Configure WiFi in the launcher settings.");
            return NULL;
        }
    }
    char text[256] = "";
    int fd = -1;
    if (h.jump[0]) {
        // Through the jump host: it opens the TCP connection to the host (and resolves its name).
        fd = jump_connect(&h, label, depth, text, sizeof(text), c);
        if (fd >= 0 && depth == 0) snprintf(route_text, sizeof(route_text), "via %s", h.jump);
        if (fd < 0) {
            if (text[0]) ui_message("Jump host", text);
            return NULL;
        }
    } else {
        // Route: over the tailnet when the host is on it (or the host says so), else directly.
        uint32_t ts_ip = 0;
        if ((h.via == HOST_VIA_AUTO || h.via == HOST_VIA_TAILSCALE) && settings.tailscale) {
            if (tsnet_state() != TS_CONNECTED) {
                ui_busy("Connecting", "Waiting for Tailscale...");
                for (int i = 0; i < 300 && tsnet_state() != TS_CONNECTED; i++) {
                    if (tsnet_state() == TS_NEEDS_LOGIN || tsnet_state() == TS_ERROR) break;
                    if (h.via == HOST_VIA_AUTO && i >= 100) break;  // 10 s, then try directly
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
            }
            ts_ip = tsnet_lookup(h.host);
            // Peers arrive a moment after connecting: give a host that must go over the tailnet a few seconds.
            for (int i = 0; !ts_ip && h.via == HOST_VIA_TAILSCALE && tsnet_state() == TS_CONNECTED && i < 50; i++) {
                vTaskDelay(pdMS_TO_TICKS(100));
                ts_ip = tsnet_lookup(h.host);
            }
        }
        if (h.via == HOST_VIA_TAILSCALE && !ts_ip) {
            if (!settings.tailscale)
                snprintf(text, sizeof(text), "%s is set to go over Tailscale, but Tailscale is off (Settings).", label);
            else if (tsnet_state() != TS_CONNECTED)
                snprintf(text, sizeof(text), "Tailscale is not connected: %s.", tsnet_state_text());
            else
                snprintf(text, sizeof(text), "'%s' is not a device on your tailnet.", h.host);
            ui_message("Tailscale", text);
            return NULL;
        }
        // WireGuard: when the host's address lies in the tunnel's AllowedIPs (auto: not counting 0.0.0.0/0), or always.
        uint32_t wg_ip = 0;
        if (!ts_ip && (h.via == HOST_VIA_AUTO || h.via == HOST_VIA_WIREGUARD) && settings.wireguard) {
            uint32_t       ip = 0;
            struct in_addr a;
            if (inet_aton(h.host, &a)) {
                ip = ntohl(a.s_addr);
            } else {
                struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *res = NULL;
                if (getaddrinfo(h.host, NULL, &hints, &res) == 0 && res) {
                    ip = ntohl(((struct sockaddr_in*)res->ai_addr)->sin_addr.s_addr);
                    freeaddrinfo(res);
                }
            }
            if (ip && wgnet_routes(ip, h.via == HOST_VIA_WIREGUARD)) wg_ip = ip;
            if (h.via == HOST_VIA_WIREGUARD && !wg_ip) {
                snprintf(text, sizeof(text),
                         ip ? "%s is set to go over WireGuard, but its address is not in the tunnel's AllowedIPs."
                            : "%s is set to go over WireGuard, but its address was not found.",
                         label);
                ui_message("WireGuard", text);
                return NULL;
            }
            if (wg_ip && wgnet_state() != WG_CONNECTED) {
                ui_busy("Connecting", "Waiting for the WireGuard handshake...");
                for (int i = 0; i < 100 && wgnet_state() != WG_CONNECTED; i++) {
                    if (wgnet_state() == WG_ERROR || wgnet_state() == WG_UNSET || wgnet_state() == WG_OFF) break;
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
            }
        }
        if (h.via == HOST_VIA_WIREGUARD && !settings.wireguard) {
            snprintf(text, sizeof(text), "%s is set to go over WireGuard, but WireGuard is off (Settings).", label);
            ui_message("WireGuard", text);
            return NULL;
        }
        if (wg_ip) {
            struct in_addr a = {.s_addr = htonl(wg_ip)};
            char           ip[16];
            inet_ntoa_r(a, ip, sizeof(ip));
            snprintf(text, sizeof(text), "Connecting to %s over WireGuard (%s)...", label, ip);
            ui_busy("Connecting", text);
            if (depth == 0) strlcpy(route_text, "WireGuard", sizeof(route_text));
            fd = wgnet_connect(wg_ip, h.port, 15000, text, sizeof(text));
            if (fd < 0) {
                ui_message("Connection failed", text);
                return NULL;
            }
        } else if (ts_ip) {
            char ip[16];
            tsnet_ip_str(ts_ip, ip);
            snprintf(text, sizeof(text), "Connecting to %s over Tailscale (%s)...", label, ip);
            ui_busy("Connecting", text);
            if (depth == 0) strlcpy(route_text, "Tailscale", sizeof(route_text));
            fd = tsnet_connect(ts_ip, h.port, 15000, text, sizeof(text));
            if (fd < 0) {
                ui_message("Connection failed", text);
                return NULL;
            }
        } else {
            if (h.mac[0] && h.wol_wait > 0) wol_wake(&h);  // asleep? wake it and wait until it answers
            snprintf(text, sizeof(text), "Connecting to %s...", label);
            ui_busy("Connecting", text);
        }

    }

    ssh_session s = ssh_new();
    if (!s) {
        if (fd >= 0) close(fd);
        return NULL;
    }
    if (fd >= 0) ssh_options_set(s, SSH_OPTIONS_FD, &fd);  // libssh closes it
    long timeout  = 15;
    bool no       = false;
    int  port     = h.port;
    ssh_options_set(s, SSH_OPTIONS_HOST, h.host);
    ssh_options_set(s, SSH_OPTIONS_PORT, &port);
    ssh_options_set(s, SSH_OPTIONS_USER, h.user);
    ssh_options_set(s, SSH_OPTIONS_PROCESS_CONFIG, &no);
    ssh_options_set(s, SSH_OPTIONS_SSH_DIR, STORE_DIR);
    ssh_options_set(s, SSH_OPTIONS_KNOWNHOSTS, STORE_KNOWNHOSTS);
    ssh_options_set(s, SSH_OPTIONS_GLOBAL_KNOWNHOSTS, STORE_KNOWNHOSTS);
    ssh_options_set(s, SSH_OPTIONS_TIMEOUT, &timeout);

    if (ssh_connect(s) != SSH_OK) {
        snprintf(text, sizeof(text), "Could not connect to %s:\n%s", label, ssh_get_error(s));
        ssh_free(s);
        ui_message("Connection failed", text);
        return NULL;
    }
    // TCP keepalives notice a connection that died silently (the SSH keepalives keep NAT mappings open).
    int sfd = ssh_get_fd(s);
    if (sfd >= 0 && settings.keepalive > 0) {
        int on = 1, idle = settings.keepalive * 2, intvl = 10, cnt = 3;
        setsockopt(sfd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
        setsockopt(sfd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        setsockopt(sfd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
        setsockopt(sfd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
    }
    if (!verify_host(s, &h)) {
        ssh_disconnect(s);
        ssh_free(s);
        return NULL;
    }
    ui_busy("Connecting", "Logging in...");
    int rc = ssh_userauth_none(s, NULL);
    if (rc == SSH_AUTH_SUCCESS) return s;
    int  methods = ssh_userauth_list(s, NULL);
    bool tried   = false;
    bool ok      = false;
    if (!prefer_password && (methods & SSH_AUTH_METHOD_PUBLICKEY)) ok = auth_with_key(s, &h, &tried, c, depth);
    if (!ok && (methods & (SSH_AUTH_METHOD_PASSWORD | SSH_AUTH_METHOD_INTERACTIVE))) {
        if (tried) ui_message("Key not accepted", "The server did not accept the key. Trying password login.");
        ok = auth_with_password(s, &h, methods, c, depth);
    }
    if (!ok && prefer_password && (methods & SSH_AUTH_METHOD_PUBLICKEY)) ok = auth_with_key(s, &h, &tried, c, depth);
    if (!ok) {
        snprintf(text, sizeof(text), "Login to %s failed.%s", label,
                 !(methods & (SSH_AUTH_METHOD_PASSWORD | SSH_AUTH_METHOD_INTERACTIVE | SSH_AUTH_METHOD_PUBLICKEY))
                     ? "\nThe server offers no supported login method."
                     : "");
        ui_message("Login failed", text);
        ssh_disconnect(s);
        ssh_free(s);
        return NULL;
    }
    return s;
}

// ---- Jump host ----

typedef struct {
    ssh_session s;   // the jump host
    ssh_channel ch;  // direct-tcpip channel to the target
    int         fd;  // our end of the local socket pair; the target's session has the other end
} jump_t;

// Two connected TCP sockets over the loopback interface (there is no socketpair() here).
static bool loop_pair(int sv[2]) {
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0) return false;
    struct sockaddr_in a   = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t          len = sizeof(a);
    sv[0] = sv[1] = -1;
    if (bind(l, (struct sockaddr*)&a, sizeof(a)) == 0 && listen(l, 1) == 0 &&
        getsockname(l, (struct sockaddr*)&a, &len) == 0) {
        sv[0] = socket(AF_INET, SOCK_STREAM, 0);
        if (sv[0] >= 0 && connect(sv[0], (struct sockaddr*)&a, sizeof(a)) == 0) sv[1] = accept(l, NULL, NULL);
    }
    close(l);
    if (sv[1] < 0) {
        if (sv[0] >= 0) close(sv[0]);
        return false;
    }
    int one = 1;
    setsockopt(sv[0], IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(sv[1], IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return true;
}

// Copies between the local socket and the channel until either side closes, then closes the jump session.
static void jump_task(void* arg) {
    jump_t* j    = arg;
    int     sfd  = ssh_get_fd(j->s);
    char*   buf  = malloc(4096);
    bool    done = !buf;
    while (!done) {
        fd_set r;
        FD_ZERO(&r);
        FD_SET(j->fd, &r);
        FD_SET(sfd, &r);
        struct timeval tv = {1, 0};
        select((j->fd > sfd ? j->fd : sfd) + 1, &r, NULL, NULL, &tv);
        // From the jump host (also data libssh has buffered already): to the target's session.
        for (;;) {
            int n = ssh_channel_read_nonblocking(j->ch, buf, 4096, 0);
            if (n < 0) {
                done = true;
                break;
            }
            if (n == 0) break;
            for (int off = 0; off < n;) {
                int w = send(j->fd, buf + off, n - off, 0);
                if (w <= 0) {
                    done = true;
                    break;
                }
                off += w;
            }
        }
        if (ssh_channel_is_eof(j->ch) || ssh_channel_is_closed(j->ch)) done = true;
        // From the target's session: to the jump host.
        if (!done && FD_ISSET(j->fd, &r)) {
            int n = recv(j->fd, buf, 4096, 0);
            if (n <= 0 || ssh_channel_write(j->ch, buf, n) != n) done = true;
        }
    }
    free(buf);
    close(j->fd);  // the target's session sees the end of its connection
    if (!ssh_channel_is_closed(j->ch)) {
        ssh_channel_send_eof(j->ch);
        ssh_channel_close(j->ch);
    }
    ssh_channel_free(j->ch);
    ssh_disconnect(j->s);
    ssh_free(j->s);
    free(j);
    vTaskDelete(NULL);
}

// Log in to h's jump host and open a TCP connection from there to h; returns our end of it, or -1 (err set,
// or "" when the user was already told).
static int jump_connect(const host_t* h, const char* label, int depth, char* err, size_t err_len, creds_t* c) {
    err[0]           = 0;
    const host_t* jh = host_find(h->jump);
    if (!jh) {
        snprintf(err, err_len, "The jump host '%s' of %s is not in the address book.", h->jump, label);
        return -1;
    }
    if (depth >= MAX_JUMPS || !strcmp(jh->name, h->name)) {
        snprintf(err, err_len, "Too many jump hosts in a row (or a loop) before %s.", label);
        return -1;
    }
    ssh_session js = open_session_at(jh, false, depth + 1, c);
    if (!js) return -1;
    char text[256];
    snprintf(text, sizeof(text), "Connecting to %s via %s...", label, jh->name);
    ui_busy("Connecting", text);
    ssh_channel ch = ssh_channel_new(js);
    if (!ch || ssh_channel_open_forward(ch, h->host, h->port, "127.0.0.1", 22) != SSH_OK) {
        snprintf(err, err_len, "%s could not connect to %s:%d:\n%s", jh->name, h->host, h->port, ssh_get_error(js));
        if (ch) ssh_channel_free(ch);
        ssh_disconnect(js);
        ssh_free(js);
        return -1;
    }
    int     sv[2];
    jump_t* j = malloc(sizeof(jump_t));
    if (!j || !loop_pair(sv)) {
        snprintf(err, err_len, "No local connection for the jump host (out of sockets or memory).");
        free(j);
        ssh_channel_free(ch);
        ssh_disconnect(js);
        ssh_free(js);
        return -1;
    }
    *j = (jump_t){js, ch, sv[1]};
    if (xTaskCreatePinnedToCore(jump_task, "sshjump", 16384, j, 5, NULL, tskNO_AFFINITY) != pdPASS) {
        snprintf(err, err_len, "Out of memory for the jump host connection.");
        close(sv[0]);
        close(sv[1]);
        ssh_channel_free(ch);
        ssh_disconnect(js);
        ssh_free(js);
        free(j);
        return -1;
    }
    return sv[0];
}

// ---- SSH sessions (session.h) ----

typedef struct {
    ssh_session s;
    ssh_channel ch;
    creds_t     creds;
    int64_t     last_keepalive;
    char        route[48];
} sshc_t;

// Sane terminal modes for the remote pty. Without these libssh copies the
// badge's own (UART console) termios, which has ECHO, ICANON, OPOST etc. off:
// the shell then never echoes what you type.
static size_t pty_modes(unsigned char* b) {
    static const struct {
        uint8_t  op;
        uint32_t val;
    } m[] = {
        {1, 3},    {2, 28},   {3, 127},  {4, 21},   {5, 4},    {8, 17},   {9, 19},   {10, 26},  {12, 18},
        {13, 23},  {14, 22},  {36, 1},   {38, 1},   {41, 1},   {42, 1},   {50, 1},   {51, 1},   {53, 1},
        {54, 1},   {55, 1},   {59, 1},   {60, 1},   {61, 1},   {70, 1},   {72, 1},   {91, 1},
        {128, 38400}, {129, 38400},
    };
    size_t n = 0;
    for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
        b[n++] = m[i].op;
        b[n++] = m[i].val >> 24;
        b[n++] = m[i].val >> 16;
        b[n++] = m[i].val >> 8;
        b[n++] = m[i].val;
    }
    b[n++] = 0;  // TTY_OP_END
    return n;
}

static void sshc_drop(sshc_t* c) {
    if (c->ch) {
        ssh_channel_close(c->ch);
        ssh_channel_free(c->ch);
    }
    if (c->s) {
        ssh_disconnect(c->s);
        ssh_free(c->s);
    }
    c->ch = NULL;
    c->s  = NULL;
}

// Log in and start the shell (or the startup command) in a pty of the session's size.
static bool sshc_connect(session_t* se, sshc_t* c) {
    c->s = open_session_at(&se->h, false, 0, &c->creds);
    if (!c->s) return false;
    strlcpy(c->route, route_text, sizeof(c->route));
    c->ch = ssh_channel_new(c->s);
    unsigned char modes[160];
    size_t        modes_len = pty_modes(modes);
    const host_t* h         = &se->h;
    bool          exec      = h->command[0] && h->command_exec;
    if (!c->ch || ssh_channel_open_session(c->ch) != SSH_OK ||
        ssh_channel_request_pty_size_modes(c->ch, "xterm-256color", se->cols, se->rows, modes, modes_len) != SSH_OK ||
        // the terminal speaks UTF-8; like ssh's SendEnv LANG (the server may refuse it, that is fine)
        (ssh_channel_request_env(c->ch, "LANG", "C.UTF-8"), false) ||
        (exec ? ssh_channel_request_exec(c->ch, h->command) : ssh_channel_request_shell(c->ch)) != SSH_OK) {
        char text[256];
        snprintf(text, sizeof(text), "Could not open a %s:\n%s", exec ? "session for the command" : "shell",
                 ssh_get_error(c->s));
        ui_message("Session failed", text);
        sshc_drop(c);
        return false;
    }
    if (h->command[0] && !exec) {  // typed into the shell, as if by hand
        char   buf[192];
        int    n = snippet_decode(h->command, buf, sizeof(buf) - 1);
        if (n && buf[n - 1] != '\r') buf[n++] = '\r';
        ssh_channel_write(c->ch, buf, n);
    }
    c->last_keepalive = esp_timer_get_time();
    return true;
}

static int sshc_read(session_t* se, char* buf, int len) {
    sshc_t* c = se->conn;
    int     n = ssh_channel_read_nonblocking(c->ch, buf, len, 0);
    if (n == 0) n = ssh_channel_read_nonblocking(c->ch, buf, len, 1);  // stderr
    if (n > 0) return n;
    if (n == SSH_ERROR || !ssh_is_connected(c->s)) {
        snprintf(se->reason, sizeof(se->reason), "Connection lost: %s", ssh_get_error(c->s));
        se->lost = true;
        return -1;
    }
    if (ssh_channel_is_eof(c->ch) || ssh_channel_is_closed(c->ch)) {
        // the exit status is (nearly) there when the server ended the session
        long     short_wait = 2;
        uint32_t code       = 0;
        ssh_options_set(c->s, SSH_OPTIONS_TIMEOUT, &short_wait);
        if (ssh_channel_get_exit_state(c->ch, &code, NULL, NULL) == SSH_OK)
            snprintf(se->reason, sizeof(se->reason), "Session ended, exit status %u", (unsigned)code);
        else snprintf(se->reason, sizeof(se->reason), "Session ended");
        se->lost = false;
        return -1;
    }
    return 0;
}

static bool sshc_write(session_t* se, const char* d, int n) {
    sshc_t* c = se->conn;
    return ssh_channel_write(c->ch, d, n) == n;
}

static void sshc_resize(session_t* se, int cols, int rows) {
    sshc_t* c = se->conn;
    ssh_channel_change_pty_size(c->ch, cols, rows);
}

static void sshc_tick(session_t* se) {
    sshc_t* c   = se->conn;
    int64_t now = esp_timer_get_time();
    if (settings.keepalive > 0 && now - c->last_keepalive > settings.keepalive * 1000000LL) {
        c->last_keepalive = now;
        ssh_send_keepalive(c->s);
    }
}

static bool sshc_reconnect(session_t* se) {
    sshc_t* c = se->conn;
    sshc_drop(c);
    return sshc_connect(se, c);
}

static void sshc_close(session_t* se) {
    sshc_t* c = se->conn;
    sshc_drop(c);
    creds_wipe(&c->creds);
    wipe(c, sizeof(*c));
    free(c);
}

static const char* sshc_status(session_t* se) {
    sshc_t* c = se->conn;
    return c->route[0] ? c->route : NULL;
}

static const conn_ops_t ssh_ops = {
    .read      = sshc_read,
    .write     = sshc_write,
    .resize    = sshc_resize,
    .tick      = sshc_tick,
    .reconnect = sshc_reconnect,
    .close     = sshc_close,
    .status    = sshc_status,
};

bool ssh_conn_open(session_t* se) {
    sshc_t* c = calloc(1, sizeof(sshc_t));
    if (!c) return false;
    if (!sshc_connect(se, c)) {
        creds_wipe(&c->creds);
        free(c);
        return false;
    }
    se->conn = c;
    se->ops  = &ssh_ops;
    return true;
}

void* ssh_conn_handle(session_t* se) { return se->h.type == HOST_SSH && se->conn ? ((sshc_t*)se->conn)->s : NULL; }

// A logged-in SSH session for other uses (SFTP), or NULL after telling the user.
void* ssh_open_plain(const host_t* h) { return open_session(h, false); }

// ---- Keys ----

bool ssh_generate_key(const char* name, const char* comment, const char* passphrase, char* err, int err_len) {
    ssh_key key = NULL;
    if (ssh_pki_generate_key(SSH_KEYTYPE_ED25519, NULL, &key) != SSH_OK) {
        snprintf(err, err_len, "Key generation failed.");
        return false;
    }
    char path[128];
    key_path(name, path, sizeof(path), false);
    if (ssh_pki_export_privkey_file_format(key, passphrase && passphrase[0] ? passphrase : NULL, NULL, NULL, path,
                                           SSH_FILE_FORMAT_OPENSSH) != SSH_OK) {
        snprintf(err, err_len, "Could not save the private key.");
        ssh_key_free(key);
        return false;
    }
    char* b64 = NULL;
    if (ssh_pki_export_pubkey_base64(key, &b64) != SSH_OK) {
        snprintf(err, err_len, "Could not export the public key.");
        ssh_key_free(key);
        unlink(path);
        return false;
    }
    key_path(name, path, sizeof(path), true);
    FILE* f = fopen(path, "w");
    if (f) {
        fprintf(f, "%s %s %s\n", ssh_key_type_to_char(ssh_key_type(key)), b64, comment);
        fclose(f);
    }
    ssh_string_free_char(b64);
    ssh_key_free(key);
    if (!f) {
        snprintf(err, err_len, "Could not save the public key.");
        return false;
    }
    return true;
}

bool ssh_import_key(const char* path, const char* name, char* err, int err_len) {
    ssh_key key = NULL;
    char    pass[128] = "";
    bool    asked     = false;
    if (ssh_pki_import_privkey_file(path, NULL, NULL, NULL, &key) != SSH_OK) {
        // encrypted (or not a key): ask for the passphrase
        for (int attempt = 0; attempt < 3 && !key; attempt++) {
            char prompt[160];
            snprintf(prompt, sizeof(prompt), "Passphrase of the key file%s", attempt ? " (wrong, try again)" : "");
            if (!ui_input("Import key", prompt, pass, sizeof(pass), true)) {
                snprintf(err, err_len, "Not imported.");
                return false;
            }
            asked = true;
            ui_busy("Import key", "Reading the key...");
            if (ssh_pki_import_privkey_file(path, pass, NULL, NULL, &key) != SSH_OK) key = NULL;
        }
        if (!key) {
            wipe(pass, sizeof(pass));
            snprintf(err, err_len, "Not a private key that can be read (OpenSSH or PEM; Ed25519, ECDSA or RSA), or "
                                   "the passphrase is wrong.");
            return false;
        }
    }
    (void)asked;
    // Stored in OpenSSH format, with the same passphrase as the file (none stays none).
    char dst[128];
    key_path(name, dst, sizeof(dst), false);
    bool ok = ssh_pki_export_privkey_file_format(key, pass[0] ? pass : NULL, NULL, NULL, dst, SSH_FILE_FORMAT_OPENSSH) ==
              SSH_OK;
    wipe(pass, sizeof(pass));
    char* b64 = NULL;
    if (ok && ssh_pki_export_pubkey_base64(key, &b64) == SSH_OK) {
        key_path(name, dst, sizeof(dst), true);
        FILE* f = fopen(dst, "w");
        if (f) {
            fprintf(f, "%s %s %s@why2025-badge\n", ssh_key_type_to_char(ssh_key_type(key)), b64, name);
            ok = fclose(f) == 0;
        } else {
            ok = false;
        }
        ssh_string_free_char(b64);
    } else {
        ok = false;
    }
    ssh_key_free(key);
    if (!ok) {
        key_delete(name);
        snprintf(err, err_len, "Could not save the key in the internal storage.");
    }
    return ok;
}

bool ssh_key_fingerprint(const char* name, char* out, int len) {
    char path[128];
    key_path(name, path, sizeof(path), true);
    ssh_key key = NULL;
    if (ssh_pki_import_pubkey_file(path, &key) != SSH_OK) return false;
    unsigned char* hash = NULL;
    size_t         hlen = 0;
    bool           ok   = false;
    if (ssh_get_publickey_hash(key, SSH_PUBLICKEY_HASH_SHA256, &hash, &hlen) == SSH_OK) {
        char* fp = ssh_get_fingerprint_hash(SSH_PUBLICKEY_HASH_SHA256, hash, hlen);
        if (fp) {
            strlcpy(out, fp, len);
            ssh_string_free_char(fp);
            ok = true;
        }
        ssh_clean_pubkey_hash(&hash);
    }
    ssh_key_free(key);
    return ok;
}

void ssh_install_key(const host_t* h, const char* key_name) {
    char pub[256];
    if (!key_read_pub(key_name, pub, sizeof(pub)) || strchr(pub, '\'')) {
        ui_message("Error", "Could not read the public key.");
        return;
    }
    ssh_session s = open_session(h, true);
    if (!s) return;
    ui_busy("Install key", "Adding the key to ~/.ssh/authorized_keys...");
    char* cmd = malloc(1024);
    snprintf(cmd, 1024,
             "umask 077; mkdir -p ~/.ssh && touch ~/.ssh/authorized_keys && "
             "(grep -qxF '%s' ~/.ssh/authorized_keys && echo SSHTERM_ALREADY || "
             "(echo '%s' >> ~/.ssh/authorized_keys && echo SSHTERM_ADDED))",
             pub, pub);
    ssh_channel ch     = ssh_channel_new(s);
    char        result[256] = "";
    int         rlen   = 0;
    bool        ok     = ch && ssh_channel_open_session(ch) == SSH_OK && ssh_channel_request_exec(ch, cmd) == SSH_OK;
    if (ok) {
        int n;
        while ((n = ssh_channel_read_timeout(ch, result + rlen, sizeof(result) - 1 - rlen, 0, 15000)) > 0) {
            rlen += n;
            if (rlen >= (int)sizeof(result) - 1) break;
        }
        result[rlen] = 0;
    }
    free(cmd);
    if (ch) {
        ssh_channel_send_eof(ch);
        ssh_channel_close(ch);
        ssh_channel_free(ch);
    }
    ssh_disconnect(s);
    ssh_free(s);
    char text[256];
    if (strstr(result, "SSHTERM_ADDED"))
        snprintf(text, sizeof(text), "Key '%s' was added to %s@%s.\nFrom now on you log in with this key.", key_name,
                 h->user, h->host);
    else if (strstr(result, "SSHTERM_ALREADY"))
        snprintf(text, sizeof(text), "Key '%s' was already authorised on %s.", key_name, h->host);
    else snprintf(text, sizeof(text), "Installing the key failed.\n%.200s", result);
    ui_message("Install key", text);
}

bool ssh_forget_host(const host_t* h) {
    // Rewrite known_hosts without lines for this host ("host" or "[host]:port").
    FILE* in = fopen(STORE_KNOWNHOSTS, "r");
    if (!in) return false;
    FILE* out = fopen(STORE_KNOWNHOSTS ".tmp", "w");
    if (!out) {
        fclose(in);
        return false;
    }
    char pat[96];
    if (h->port != 22) snprintf(pat, sizeof(pat), "[%s]:%d", h->host, h->port);
    else snprintf(pat, sizeof(pat), "%s", h->host);
    char* line    = malloc(2048);
    bool  removed = false;
    while (fgets(line, 2048, in)) {
        size_t pl = strlen(pat);
        // first field is a comma separated list of host patterns
        bool match = false;
        for (char* p = line; *p && *p != ' ';) {
            char* e = p;
            while (*e && *e != ',' && *e != ' ') e++;
            if ((size_t)(e - p) == pl && strncmp(p, pat, pl) == 0) match = true;
            p = *e == ',' ? e + 1 : e;
        }
        if (match) removed = true;
        else fputs(line, out);
    }
    free(line);
    fclose(in);
    fclose(out);
    unlink(STORE_KNOWNHOSTS);
    rename(STORE_KNOWNHOSTS ".tmp", STORE_KNOWNHOSTS);
    return removed;
}
