// SSH connections with libssh: host key check, authentication, terminal session, key management.
#include "sshconn.h"
#include <libssh/libssh.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "esp_log.h"
static const char* TAG = "ssh";
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gfx.h"
#include "screens.h"
#include "net.h"
#include "term.h"
#include "tsnet.h"
#include "ui.h"

void ssh_global_init(void) { ssh_init(); }

static void wipe(void* p, size_t n) {
    volatile uint8_t* v = p;
    while (n--) *v++ = 0;
}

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

static bool auth_with_key(ssh_session s, const host_t* h, bool* tried) {
    if (!h->key[0] || !key_exists(h->key)) return false;
    char path[128];
    key_path(h->key, path, sizeof(path), false);
    ssh_key priv = NULL;
    if (key_is_encrypted(h->key)) {
        for (int attempt = 0; attempt < 3 && !priv; attempt++) {
            char pass[128] = "";
            char prompt[96];
            snprintf(prompt, sizeof(prompt), "Passphrase for key '%s'%s", h->key, attempt ? " (wrong, try again)" : "");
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
    ssh_key_free(priv);
    return rc == SSH_AUTH_SUCCESS;
}

static bool auth_with_password(ssh_session s, const host_t* h, int methods) {
    char label[128];
    host_label(h, label, sizeof(label));
    if (methods & SSH_AUTH_METHOD_PASSWORD) {
        for (int attempt = 0; attempt < 3; attempt++) {
            char pass[128] = "";
            char prompt[192];
            snprintf(prompt, sizeof(prompt), "Password for %s%s", label, attempt ? " (wrong, try again)" : "");
            if (!ui_input("Password", prompt, pass, sizeof(pass), true)) return false;
            ui_busy("Connecting", "Authenticating...");
            int rc = ssh_userauth_password(s, NULL, pass);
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
static ssh_session open_session(const host_t* hin, bool prefer_password) {
    host_t h = *hin;
    if (!h.user[0]) {
        if (!ui_input("User name", "Log in as:", h.user, sizeof(h.user), false) || !h.user[0]) return NULL;
    }
    char label[160];
    host_label(&h, label, sizeof(label));
    if (!net_is_connected()) {
        ui_busy("Connecting", "Waiting for WiFi...");
        if (!net_wait_connected(20000)) {
            ui_message("No network", "Not connected to WiFi. Configure WiFi in the launcher settings.");
            return NULL;
        }
    }
    char text[256];
    // Route: over the tailnet when the host is on it (or the host says so), else directly.
    uint32_t ts_ip = 0;
    if (h.via != HOST_VIA_DIRECT && settings.tailscale) {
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
    int fd = -1;
    if (ts_ip) {
        char ip[16];
        tsnet_ip_str(ts_ip, ip);
        snprintf(text, sizeof(text), "Connecting to %s over Tailscale (%s)...", label, ip);
        ui_busy("Connecting", text);
        fd = tsnet_connect(ts_ip, h.port, 15000, text, sizeof(text));
        if (fd < 0) {
            ui_message("Connection failed", text);
            return NULL;
        }
    } else {
        snprintf(text, sizeof(text), "Connecting to %s...", label);
        ui_busy("Connecting", text);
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
    if (!prefer_password && (methods & SSH_AUTH_METHOD_PUBLICKEY)) ok = auth_with_key(s, &h, &tried);
    if (!ok && (methods & (SSH_AUTH_METHOD_PASSWORD | SSH_AUTH_METHOD_INTERACTIVE))) {
        if (tried) ui_message("Key not accepted", "The server did not accept the key. Trying password login.");
        ok = auth_with_password(s, &h, methods);
    }
    if (!ok && prefer_password && (methods & SSH_AUTH_METHOD_PUBLICKEY)) ok = auth_with_key(s, &h, &tried);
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

// ---- Terminal session ----

typedef struct {
    ssh_channel ch;
    char        buf[2048];
    size_t      len;
} out_ctx_t;

static void out_flush(out_ctx_t* o) {
    if (o->len && o->ch) {
        int w = ssh_channel_write(o->ch, o->buf, o->len);
        if (w < 0) ESP_LOGW(TAG, "write failed: %d", w);
    }
    o->len = 0;
}

static void term_out(const char* d, size_t n, void* u) {
    out_ctx_t* o = u;
    while (n) {
        size_t c = sizeof(o->buf) - o->len;
        if (c > n) c = n;
        memcpy(o->buf + o->len, d, c);
        o->len += c;
        d += c;
        n -= c;
        if (o->len == sizeof(o->buf)) out_flush(o);
    }
}

#define STATUS_H 18

static void geometry(const font_t* f, int* cols, int* rows, int* x0, int* y0) {
    int h = GFX_H - (settings.status_bar ? STATUS_H : 0);
    *cols = GFX_W / f->w;
    *rows = h / f->h;
    *x0   = (GFX_W - *cols * f->w) / 2;
    *y0   = (h - *rows * f->h) / 2;
}

static const char* const session_hints[6] = {"Menu", "Theme", "Font", "Scroll", "Keys", "Quit"};

static void draw_status(const host_t* h, term_t* t, int scroll) {
    const theme_t* th = ui_theme();
    const font_t*  f  = ui_small();
    int            y  = GFX_H - STATUS_H;
    gfx_fill(0, y, GFX_W, STATUS_H, RGB(th->bar_bg));
    char left[128];
    if (scroll > 0) snprintf(left, sizeof(left), "SCROLLBACK -%d  (arrows, Esc)", scroll);
    else if (term_title(t)[0]) snprintf(left, sizeof(left), "%s", term_title(t));
    else snprintf(left, sizeof(left), "%s@%s", h->user, h->host);
    // hints from the right
    int x = GFX_W - 4;
    for (int o = 5; o >= 0; o--) {
        int i = ui_symbol_order[o];
        int w = gfx_text_width(f, session_hints[i]);
        x -= w;
        gfx_text(x, y + 1, f, session_hints[i], RGB(th->bar_fg), -1, 0);
        x -= 15;
        gfx_symbol(i, x + 6, y + STATUS_H / 2, 12);
        x -= 8;
    }
    gfx_text(6, y + 1, f, left, RGB(scroll > 0 ? th->accent : th->dim), -1, x - 12);
}

static void send_text(out_ctx_t* o, const char* s) {
    term_out(s, strlen(s), o);
    out_flush(o);
}

// The ☁ menu: keys the WHY2025 keyboard does not have.
static void special_keys_menu(term_t* t, out_ctx_t* o) {
    static const struct {
        const char* label;
        const char* seq;
    } keys[] = {
        {"Ctrl+C  (interrupt)", "\x03"}, {"Ctrl+D  (end of input)", "\x04"}, {"Ctrl+Z  (suspend)", "\x1a"},
        {"Ctrl+\\  (quit)", "\x1c"},     {"Ctrl+L  (redraw)", "\x0c"},       {"Ctrl+A  (tmux/screen)", "\x01"},
        {"Ctrl+B  (tmux)", "\x02"},      {"Esc", "\x1b"},                    {"Page Up", "\x1b[5~"},
        {"Page Down", "\x1b[6~"},        {"Home", "\x1b[H"},                 {"End", "\x1b[F"},
        {"Insert", "\x1b[2~"},           {"Delete", "\x1b[3~"},              {"F1", "\x1bOP"},
        {"F2", "\x1bOQ"},                {"F3", "\x1bOR"},                   {"F4", "\x1bOS"},
        {"F5", "\x1b[15~"},              {"F6", "\x1b[17~"},                 {"F7", "\x1b[18~"},
        {"F8", "\x1b[19~"},              {"F9", "\x1b[20~"},                 {"F10", "\x1b[21~"},
        {"F11", "\x1b[23~"},             {"F12", "\x1b[24~"},
    };
    const int  n = sizeof(keys) / sizeof(keys[0]);
    ui_item_t  items[sizeof(keys) / sizeof(keys[0])];
    static int sel = 0;
    for (int i = 0; i < n; i++) items[i] = (ui_item_t){keys[i].label, NULL};
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list("Send key", items, n, &sel, hints, "Send", NULL) == 'E') send_text(o, keys[sel].seq);
    (void)t;
}

static void apply_font(term_t* t, ssh_channel ch, int* x0, int* y0) {
    int cols, rows;
    geometry(fonts[settings.font], &cols, &rows, x0, y0);
    term_resize(t, cols, rows);
    ssh_channel_change_pty_size(ch, cols, rows);
}

// ✕ menu inside a session. Returns true to disconnect.
static bool session_menu(const host_t* h, term_t* t, ssh_channel ch, out_ctx_t* o, int* x0, int* y0) {
    static int sel = 0;
    char       theme_l[64], font_l[64], bar_l[64];
    for (;;) {
        snprintf(theme_l, sizeof(theme_l), "%s", themes[settings.theme].name);
        snprintf(font_l, sizeof(font_l), "%s", fonts[settings.font]->name);
        snprintf(bar_l, sizeof(bar_l), "%s", settings.status_bar ? "on" : "off");
        ui_item_t items[] = {
            {"Back to terminal", NULL},    {"Theme", theme_l},
            {"Terminal font", font_l},     {"Status bar", bar_l},
            {"Type public key", h->key[0] ? h->key : "(no key)"},
            {"Send special key...", NULL}, {"Disconnect", NULL},
        };
        const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
        int         r        = ui_list("Session", items, 7, &sel, hints, "Select", NULL);
        if (r != 'E' || sel == 0) break;
        if (sel == 1) pick_theme();
        if (sel == 2) {
            int before = settings.font;
            pick_font();
            if (settings.font != before) apply_font(t, ch, x0, y0);
        }
        if (sel == 3) {
            settings.status_bar = !settings.status_bar;
            apply_font(t, ch, x0, y0);
        }
        if (sel == 4) {
            char pub[256];
            if (h->key[0] && key_read_pub(h->key, pub, sizeof(pub))) term_paste(t, pub), out_flush(o);
            break;
        }
        if (sel == 5) {
            special_keys_menu(t, o);
            break;
        }
        if (sel == 6) {
            settings_save();
            return true;
        }
        settings_save();
    }
    settings_save();
    return false;
}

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

void ssh_run_session(const host_t* h) {
    ssh_session s = open_session(h, false);
    if (!s) return;
    ssh_channel ch = ssh_channel_new(s);
    int         cols, rows, x0, y0;
    geometry(fonts[settings.font], &cols, &rows, &x0, &y0);
    unsigned char modes[160];
    size_t        modes_len = pty_modes(modes);
    if (!ch || ssh_channel_open_session(ch) != SSH_OK ||
        ssh_channel_request_pty_size_modes(ch, "xterm-256color", cols, rows, modes, modes_len) != SSH_OK ||
        ssh_channel_request_shell(ch) != SSH_OK) {
        char text[256];
        snprintf(text, sizeof(text), "Could not open a shell:\n%s", ssh_get_error(s));
        ui_message("Session failed", text);
        if (ch) ssh_channel_free(ch);
        ssh_disconnect(s);
        ssh_free(s);
        return;
    }
    out_ctx_t* o = calloc(1, sizeof(out_ctx_t));
    o->ch        = ch;
    term_t* t    = term_create(cols, rows, settings.scrollback, term_out, o);
    char*   buf  = malloc(4096);
    int     scroll     = 0;
    int64_t last_frame = 0;
    bool    force      = true;
    bool    quit       = false;
    const char* end_reason = "Connection closed.";

    while (!quit) {
        // network -> terminal
        int got = 0;
        for (int i = 0; i < 16; i++) {
            int n = ssh_channel_read_nonblocking(ch, buf, 4096, 0);
            if (n <= 0) n = ssh_channel_read_nonblocking(ch, buf, 4096, 1);  // stderr
            if (n == SSH_ERROR) {
                end_reason = ssh_get_error(s);
                quit       = true;
                break;
            }
            if (n <= 0) break;
            term_feed(t, buf, n);
            got += n;
            if (scroll) scroll = 0, force = true;  // jump back to live output
        }
        out_flush(o);  // terminal replies (cursor position etc.)
        if (quit) break;
        if (ssh_channel_is_eof(ch) || ssh_channel_is_closed(ch) || !ssh_is_connected(s)) break;

        // keyboard
        ukey_t k;
        int    wait = got ? 0 : 15;
        while (ui_get_key(&k, wait)) {
            wait   = 0;
            int si = (k.mods & BSP_INPUT_MODIFIER_FUNCTION) ? -1 : ui_symbol_index(&k);
            if (scroll > 0 && si < 0) {
                if (k.type == UK_NAV && (k.nav == BSP_INPUT_NAVIGATION_KEY_UP || k.nav == BSP_INPUT_NAVIGATION_KEY_DOWN ||
                                         k.nav == BSP_INPUT_NAVIGATION_KEY_LEFT || k.nav == BSP_INPUT_NAVIGATION_KEY_RIGHT)) {
                    int page = rows - 1;
                    if (k.nav == BSP_INPUT_NAVIGATION_KEY_UP) scroll++;
                    if (k.nav == BSP_INPUT_NAVIGATION_KEY_DOWN) scroll--;
                    if (k.nav == BSP_INPUT_NAVIGATION_KEY_LEFT) scroll += page;
                    if (k.nav == BSP_INPUT_NAVIGATION_KEY_RIGHT) scroll -= page;
                    int max = term_scrollback_lines(t);
                    if (scroll > max) scroll = max;
                    if (scroll < 0) scroll = 0;
                    force = true;
                    continue;
                }
                scroll = 0;
                force  = true;
                if (k.type == UK_NAV && k.nav == BSP_INPUT_NAVIGATION_KEY_ESC) continue;
            }
            switch (si) {
                case 0:
                    if (session_menu(h, t, ch, o, &x0, &y0)) {
                        quit       = true;
                        end_reason = NULL;
                    }
                    term_size(t, &cols, &rows);
                    force = true;
                    break;
                case 1:
                    settings.theme = (settings.theme + 1) % themes_count;
                    settings_save();
                    force = true;
                    break;
                case 2:
                    settings.font = (settings.font + 1) % fonts_count;
                    settings_save();
                    apply_font(t, ch, &x0, &y0);
                    term_size(t, &cols, &rows);
                    force = true;
                    break;
                case 3:
                    if (term_scrollback_lines(t) > 0) {
                        scroll = rows / 2 < term_scrollback_lines(t) ? rows / 2 : term_scrollback_lines(t);
                        force  = true;
                    }
                    break;
                case 4:
                    special_keys_menu(t, o);
                    force = true;
                    break;
                case 5:
                    if (ui_confirm("Disconnect", "Close this SSH session?")) {
                        quit       = true;
                        end_reason = NULL;
                    }
                    force = true;
                    break;
                default:
                    term_key(t, &k);
                    break;
            }
            if (quit) break;
        }
        out_flush(o);

        // screen, at most ~40 frames a second
        int64_t now = esp_timer_get_time();
        if (now - last_frame > 25000 && (term_take_dirty(t) || force)) {
            const theme_t* th = ui_theme();
            if (force) gfx_fill(0, 0, GFX_W, GFX_H, RGB(th->bg));
            term_render(t, x0, y0, fonts[settings.font], th, scroll);
            if (settings.status_bar) draw_status(h, t, scroll);
            gfx_present();
            last_frame = now;
            force      = false;
        }
    }
    uint32_t exit_code   = 0;
    int      exit_status = -1;
    // Only when the server ended the session: then the exit status is (nearly) there. When you quit
    // yourself it never comes, and libssh would wait the whole connection timeout for it.
    if (end_reason) {
        long short_wait = 2;
        ssh_options_set(s, SSH_OPTIONS_TIMEOUT, &short_wait);
        if (ssh_channel_get_exit_state(ch, &exit_code, NULL, NULL) == SSH_OK) exit_status = (int)exit_code;
    }
    ssh_channel_close(ch);
    ssh_channel_free(ch);
    ssh_disconnect(s);
    ssh_free(s);
    term_destroy(t);
    free(o);
    free(buf);
    if (end_reason) {
        char text[256];
        if (exit_status >= 0) snprintf(text, sizeof(text), "%s\nExit status: %d", end_reason, exit_status);
        else snprintf(text, sizeof(text), "%s", end_reason);
        ui_message("Session ended", text);
    }
}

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
