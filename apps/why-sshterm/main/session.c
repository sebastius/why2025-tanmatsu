// Terminal sessions (see session.h): the terminal screen, its keys and menus, background reading, the bell,
// automatic reconnects and logging to the SD card. The connections themselves are in sshconn.c and serial.c.
#include "esp_attr.h"
#include "session.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "bell.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gfx.h"
#include "net.h"
#include "screens.h"
#include "sftp.h"
#include "ui.h"

static const char* TAG = "session";

static session_t* sessions[MAX_SESSIONS];
static session_t* active;   // on screen (read by session_run, not by sessions_poll)
static bool       polling;

#define STATUS_H 18

void session_geometry(int* cols, int* rows, int* x0, int* y0) {
    const font_t* f = fonts[settings.font];
    int           h = GFX_H - (settings.status_bar ? STATUS_H : 0);
    *cols           = GFX_W / f->w;
    *rows           = h / f->h;
    *x0             = (GFX_W - *cols * f->w) / 2;
    *y0             = (h - *rows * f->h) / 2;
}

// ---------- output: keyboard -> connection ----------

static void flush(session_t* s) {
    if (s->out_len && !s->ended) s->ops->write(s, s->out, s->out_len);
    s->out_len = 0;
}

static void term_out(const char* d, size_t n, void* u) {
    session_t* s = u;
    if (s->echo && s->typing) {  // fed to the terminal after the key (not from inside libvterm)
        size_t room = sizeof(s->echo_buf) - s->echo_len;
        size_t c    = n < room ? n : room;
        memcpy(s->echo_buf + s->echo_len, d, c);
        s->echo_len += c;
    }
    while (n) {
        size_t c = sizeof(s->out) - s->out_len;
        if (c > n) c = n;
        memcpy(s->out + s->out_len, d, c);
        s->out_len += c;
        d += c;
        n -= c;
        if (s->out_len == (int)sizeof(s->out)) flush(s);
    }
}

static void echo_flush(session_t* s) {
    if (!s->echo_len) return;
    // what Enter sends (CR) shows as a new line
    for (int i = 0; i < s->echo_len; i++) {
        char c = s->echo_buf[i];
        if (c == '\r') term_feed(s->t, "\r\n", 2);
        else if (c == 0x7f || c == 0x08) term_feed(s->t, "\b \b", 3);
        else term_feed(s->t, &c, 1);
    }
    s->echo_len = 0;
}

void session_send(session_t* s, const char* data, int len) {
    s->typing = true;
    term_out(data, len, s);
    s->typing = false;
    flush(s);
    echo_flush(s);
}

void session_print(session_t* s, const char* text) {
    char buf[256];
    int  n = snprintf(buf, sizeof(buf), "\r\n\x1b[0;2m%s\x1b[0m\r\n", text);
    term_feed(s->t, buf, n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1);
}

// ---------- input: connection -> terminal ----------

static void on_bell(void* u) {
    session_t* s = u;
    s->bell      = true;
}

static void mark_ended(session_t* s) {
    s->ended = true;
    char text[200];
    snprintf(text, sizeof(text), "[%s]", s->reason[0] ? s->reason : "Connection closed");
    session_print(s, text);
    ESP_LOGI(TAG, "%s: %s", s->h.name, s->reason);
    if (s->log) fflush(s->log);
    // an automatic reconnect only after a dropped connection (not after "exit")
    s->retries    = 0;
    s->next_retry = s->lost && settings.auto_reconnect && s->ops->reconnect ? esp_timer_get_time() + 2000000 : 0;
}

// Read what is there (at most budget bytes); returns the number of bytes.
static int read_some(session_t* s, char* buf, int len, int budget) {
    int got = 0;
    while (!s->ended && got < budget) {
        int n = s->ops->read(s, buf, len);
        if (n < 0) {
            mark_ended(s);
            break;
        }
        if (n == 0) break;
        term_feed(s->t, buf, n);
        if (s->log) fwrite(buf, 1, n, s->log);
        got += n;
    }
    flush(s);  // the terminal's answers (cursor position etc.)
    return got;
}

void sessions_poll(void) {
    if (polling) return;
    polling = true;
    static char* buf;
    if (!buf) buf = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM);
    for (int i = 0; buf && i < MAX_SESSIONS; i++) {
        session_t* s = sessions[i];
        if (!s || s == active || s->busy || s->ended) continue;
        if (read_some(s, buf, 2048, 8192) > 0) s->unseen = true;
        if (s->ops->tick && !s->ended) s->ops->tick(s);
    }
    polling = false;
}

// ---------- open / close ----------

int        sessions_count(void) {
    int n = 0;
    for (int i = 0; i < MAX_SESSIONS; i++) n += sessions[i] != NULL;
    return n;
}
session_t* sessions_get(int i) {
    for (int k = 0; k < MAX_SESSIONS; k++)
        if (sessions[k] && i-- == 0) return sessions[k];
    return NULL;
}

bool session_log(session_t* s, bool on) {
    if (!on) {
        if (s->log) fclose(s->log);
        s->log = NULL;
        return true;
    }
    if (s->log) return true;
    if (!sd_mount()) return false;
    mkdir(SD_EXPORT_DIR, 0700);
    mkdir(SD_EXPORT_DIR "/logs", 0700);
    char       path[128];
    time_t     now = time(NULL);
    struct tm  tm;
    localtime_r(&now, &tm);
    if (tm.tm_year > 120)  // the clock is set (SNTP)
        snprintf(path, sizeof(path), SD_EXPORT_DIR "/logs/%s-%04d%02d%02d-%02d%02d%02d.log", s->h.name,
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    else
        for (int i = 1; i < 10000; i++) {
            struct stat st;
            snprintf(path, sizeof(path), SD_EXPORT_DIR "/logs/%s-%d.log", s->h.name, i);
            if (stat(path, &st) != 0) break;
        }
    for (char* p = path + strlen(SD_EXPORT_DIR "/logs/"); *p; p++)
        if (*p == '/' || *p == ' ' || *p == ':') *p = '_';
    s->log = fopen(path, "a");
    return s->log != NULL;
}

session_t* session_open(const host_t* h) {
    int slot = -1;
    for (int i = 0; i < MAX_SESSIONS && slot < 0; i++)
        if (!sessions[i]) slot = i;
    if (slot < 0) {
        ui_message("Sessions", "There are already 4 sessions open. Close one first (Sessions key "
                               "in a session).");
        return NULL;
    }
    session_t* s = heap_caps_calloc(1, sizeof(session_t), MALLOC_CAP_SPIRAM);
    if (!s) {
        ui_message("Sessions", "Out of memory.");
        return NULL;
    }
    s->h = *h;
    session_geometry(&s->cols, &s->rows, &s->x0, &s->y0);
    s->t = term_create(s->cols, s->rows, settings.scrollback, term_out, s);
    if (!s->t) {
        free(s);
        ui_message("Sessions", "Out of memory for the terminal.");
        return NULL;
    }
    term_set_bell(s->t, on_bell, s);
    s->busy = true;
    bool ok = h->type == HOST_SERIAL ? serial_conn_open(s) : ssh_conn_open(s);
    s->busy = false;
    if (!ok) {
        term_destroy(s->t);
        free(s);
        return NULL;
    }
    if (h->log && !session_log(s, true)) ui_message("Log", "Could not open a log file on the SD card.");
    sessions[slot] = s;
    return s;
}

void session_close(session_t* s) {
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i] == s) sessions[i] = NULL;
    if (active == s) active = NULL;
    flush(s);
    s->ops->close(s);
    session_log(s, false);
    term_destroy(s->t);
    free(s);
}

void sessions_close_all(void) {
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i]) session_close(sessions[i]);
}

// ---------- menus ----------

static const char* session_state(session_t* s) {
    if (s->ended) return s->lost ? "dropped" : "ended";
    if (s->bell) return "bell";
    if (s->unseen) return "new output";
    return "open";
}

// The other sessions, the host list, closing this one. Returns what session_run should return, or s to stay.
static session_t* pick_session(session_t* s, bool* closed) {
    ui_item_t   items[MAX_SESSIONS + 2];
    session_t*  which[MAX_SESSIONS];
    EXT_RAM_BSS_ATTR static char details[MAX_SESSIONS][48];
    int         n = 0, sel = 0;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        session_t* o = sessions[i];
        if (!o) continue;
        if (o == s) sel = n;
        snprintf(details[n], sizeof(details[n]), "%s%s", o == s ? "this one, " : "", session_state(o));
        items[n]   = (ui_item_t){o->h.name, details[n]};
        which[n++] = o;
    }
    items[n]             = (ui_item_t){"Host list (sessions stay open)", NULL};
    items[n + 1]         = (ui_item_t){"Close this session", NULL};
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list("Sessions", items, n + 2, &sel, hints, "Go", NULL) != 'E') return s;
    if (sel < n) return which[sel];
    if (sel == n) return NULL;
    char text[96];
    snprintf(text, sizeof(text), "Close the session '%s'?", s->h.name);
    if (s->ended || ui_confirm("Close session", text)) {
        *closed = true;
        return NULL;
    }
    return s;
}

static void pick_snippet(session_t* s) {
    static int sel = 0;
    ui_item_t  items[MAX_SNIPPETS];
    for (int i = 0; i < snippets_count; i++) items[i] = (ui_item_t){snippets[i].name, snippets[i].text};
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list("Snippets", items, snippets_count, &sel, hints, "Send",
                "No snippets. Add them in Settings > Snippets.") != 'E' ||
        sel >= snippets_count)
        return;
    char buf[256];
    int  n = snippet_decode(snippets[sel].text, buf, sizeof(buf));
    session_send(s, buf, n);
}

// Keys the WHY2025 keyboard does not have.
static void special_keys_menu(session_t* s) {
    static const struct {
        const char* label;
        const char* seq;
    } keys[] = {
        {"Ctrl+C  (interrupt)", "\x03"}, {"Ctrl+D  (end of input)", "\x04"}, {"Ctrl+Z  (suspend)", "\x1a"},
        {"Ctrl+\\  (quit)", "\x1c"},     {"Ctrl+L  (redraw)", "\x0c"},       {"Ctrl+A  (tmux/screen)", "\x01"},
        {"Ctrl+B  (tmux)", "\x02"},      {"Ctrl+]  (telnet escape)", "\x1d"}, {"Esc", "\x1b"},
        {"Page Up", "\x1b[5~"},          {"Page Down", "\x1b[6~"},           {"Home", "\x1b[H"},
        {"End", "\x1b[F"},               {"Insert", "\x1b[2~"},              {"Delete", "\x1b[3~"},
        {"F1", "\x1bOP"},                {"F2", "\x1bOQ"},                   {"F3", "\x1bOR"},
        {"F4", "\x1bOS"},                {"F5", "\x1b[15~"},                 {"F6", "\x1b[17~"},
        {"F7", "\x1b[18~"},              {"F8", "\x1b[19~"},                 {"F9", "\x1b[20~"},
        {"F10", "\x1b[21~"},             {"F11", "\x1b[23~"},                {"F12", "\x1b[24~"},
    };
    const int  n = sizeof(keys) / sizeof(keys[0]);
    ui_item_t  items[sizeof(keys) / sizeof(keys[0])];
    static int sel = 0;
    for (int i = 0; i < n; i++) items[i] = (ui_item_t){keys[i].label, NULL};
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list("Send key", items, n, &sel, hints, "Send", NULL) == 'E') session_send(s, keys[sel].seq, strlen(keys[sel].seq));
}

static void apply_geometry(session_t* s) {
    session_geometry(&s->cols, &s->rows, &s->x0, &s->y0);
    term_resize(s->t, s->cols, s->rows);
    if (s->ops->resize && !s->ended) s->ops->resize(s, s->cols, s->rows);
}

static bool try_reconnect(session_t* s) {
    if (!s->ops->reconnect) return false;
    s->busy = true;
    bool ok = s->ops->reconnect(s);
    s->busy = false;
    if (ok) {
        s->ended      = false;
        s->lost       = false;
        s->reason[0]  = 0;
        s->retries    = 0;
        s->next_retry = 0;
        apply_geometry(s);
        session_print(s, "[Connected again]");
    }
    return ok;
}

// The ✕ menu inside a session. Returns true to leave the terminal (*next says where to).
static bool session_menu(session_t* s, session_t** next) {
    static int sel = 0;
    for (;;) {
        char theme_l[64], font_l[64], bar_l[16], log_l[16];
        snprintf(theme_l, sizeof(theme_l), "%s", themes[settings.theme].name);
        snprintf(font_l, sizeof(font_l), "%s", fonts[settings.font]->name);
        snprintf(bar_l, sizeof(bar_l), "%s", settings.status_bar ? "on" : "off");
        snprintf(log_l, sizeof(log_l), "%s", s->log ? "on" : "off");
        enum { M_BACK, M_SESSIONS, M_SNIPPETS, M_KEYS, M_BREAK, M_PUBKEY, M_FILES, M_RECONNECT, M_LOG, M_THEME, M_FONT,
               M_BAR, M_CLOSE };
        ui_item_t items[16];
        int       ids[16], n = 0;
#define ADD(id, text, detail) (items[n] = (ui_item_t){text, detail}, ids[n++] = id)
        ADD(M_BACK, "Back to terminal", NULL);
        ADD(M_SESSIONS, "Sessions...", NULL);
        ADD(M_SNIPPETS, "Snippets...", NULL);
        ADD(M_KEYS, "Send special key...", NULL);
        if (s->ops->send_break && !s->ended) ADD(M_BREAK, "Send break", NULL);
        if (s->h.type == HOST_SSH && s->h.key[0] && !s->ended) ADD(M_PUBKEY, "Type public key", s->h.key);
        if (s->h.type == HOST_SSH && !s->ended) ADD(M_FILES, "Files (SFTP)...", NULL);
        if (s->ended && s->ops->reconnect) ADD(M_RECONNECT, "Reconnect", NULL);
        ADD(M_LOG, "Log to SD card", log_l);
        ADD(M_THEME, "Theme", theme_l);
        ADD(M_FONT, "Terminal font", font_l);
        ADD(M_BAR, "Status bar", bar_l);
        ADD(M_CLOSE, s->ended ? "Close session" : "Disconnect and close", NULL);
#undef ADD
        const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
        if (sel >= n) sel = 0;
        int r = ui_list("Session", items, n, &sel, hints, "Select", NULL);
        if (r != 'E') return false;
        switch (ids[sel]) {
            case M_BACK: return false;
            case M_SESSIONS: {
                bool       closed = false;
                session_t* o      = pick_session(s, &closed);
                if (closed) {
                    session_close(s);
                    *next = NULL;
                    return true;
                }
                if (o == s) break;
                *next = o;
                return true;
            }
            case M_SNIPPETS: pick_snippet(s); return false;
            case M_KEYS: special_keys_menu(s); return false;
            case M_BREAK: s->ops->send_break(s); return false;
            case M_PUBKEY: {
                char pub[256];
                if (key_read_pub(s->h.key, pub, sizeof(pub))) {
                    s->typing = true;
                    term_paste(s->t, pub);
                    s->typing = false;
                    flush(s);
                    echo_flush(s);
                }
                return false;
            }
            case M_FILES: sftp_browse_session(s); break;
            case M_RECONNECT: try_reconnect(s); return false;
            case M_LOG:
                if (!session_log(s, !s->log)) ui_message("Log", "Could not open a log file on the SD card.");
                else if (s->log) ui_message("Log", "Writing this session to " SD_EXPORT_DIR "/logs on the SD card.");
                break;
            case M_THEME: pick_theme(); break;
            case M_FONT: {
                int before = settings.font;
                pick_font();
                if (settings.font != before) apply_geometry(s);
                break;
            }
            case M_BAR:
                settings.status_bar = !settings.status_bar;
                apply_geometry(s);
                break;
            case M_CLOSE: {
                char text[96];
                snprintf(text, sizeof(text), "Close the session '%s'?", s->h.name);
                if (s->ended || ui_confirm("Close session", text)) {
                    session_close(s);
                    *next = NULL;
                    return true;
                }
                break;
            }
        }
        settings_save();
    }
}

// ---------- the terminal screen ----------

static const char* const session_hints[6] = {"Menu", "Snip", "Font", "Scroll", "Keys", "Sessions"};

static void draw_status(session_t* s) {
    const theme_t* th = ui_theme();
    const font_t*  f  = ui_small();
    int            y  = GFX_H - STATUS_H;
    gfx_fill(0, y, GFX_W, STATUS_H, RGB(th->bar_bg));
    char     left[160];
    uint16_t color = RGB(th->dim);
    if (s->scroll > 0) {
        snprintf(left, sizeof(left), "SCROLLBACK -%d  (arrows, Esc)", s->scroll);
        color = RGB(th->accent);
    } else if (s->ended) {
        int64_t wait = s->next_retry ? (s->next_retry - esp_timer_get_time()) / 1000000 : -1;
        if (wait >= 0)
            snprintf(left, sizeof(left), "Reconnecting in %d s (try %d)... Esc: stop", (int)wait + 1, s->retries + 1);
        else if (s->ops->reconnect)
            snprintf(left, sizeof(left), "%s. Enter: reconnect", s->lost ? "Connection lost" : "Ended");
        else snprintf(left, sizeof(left), "Ended. Sessions key: close");
        color = RGB(th->accent);
    } else {
        const char* st    = s->ops->status ? s->ops->status(s) : NULL;
        const char* title = term_title(s->t);
        int         others = sessions_count() - 1;
        char        more[24] = "";
        if (others > 0) snprintf(more, sizeof(more), " [+%d]", others);
        if (title[0]) snprintf(left, sizeof(left), "%s%s", title, more);
        else snprintf(left, sizeof(left), "%s%s%s%s", s->h.name, st ? "  " : "", st ? st : "", more);
        if (s->log) strlcat(left, "  REC", sizeof(left));
    }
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
    gfx_text(6, y + 1, f, left, color, -1, x - 12);
}

static void ring(session_t* s) {
    s->bell = false;
    static int64_t last;
    int64_t        now = esp_timer_get_time();
    if (now - last < 300000) return;
    last = now;
    if (settings.bell & BELL_FLASH) s->flash_until = now + 150000;
    bell_ring(settings.bell);
}

session_t* session_run(session_t* s) {
    active    = s;
    s->unseen = false;
    if (s->bell) s->bell = false;  // rang in the background: shown in the list, not now
    // the font or status bar may have changed while it was in the background
    int cols, rows, x0, y0;
    session_geometry(&cols, &rows, &x0, &y0);
    if (cols != s->cols || rows != s->rows || x0 != s->x0 || y0 != s->y0) apply_geometry(s);
    char*      buf        = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    int64_t    last_frame = 0, last_tick = 0;
    bool       force      = true;
    session_t* next       = NULL;
    bool       leave      = !buf;

    while (!leave) {
        int64_t now = esp_timer_get_time();
        int     got = s->ended ? 0 : read_some(s, buf, 4096, 65536);
        if (got && s->scroll) s->scroll = 0, force = true;  // back to live output
        if (now - last_tick > 100000) {
            last_tick = now;
            if (s->ops->tick && !s->ended) s->ops->tick(s);
            sessions_poll();
        }
        if (s->bell) ring(s);
        // automatic reconnect after a dropped connection
        if (s->ended && s->next_retry && now >= s->next_retry) {
            if (!net_is_connected()) {
                s->next_retry = now + 2000000;
            } else if (try_reconnect(s)) {
                force = true;
            } else {
                s->retries++;
                static const int delay_s[] = {2, 5, 10, 20, 30, 60};
                int              i = s->retries < 6 ? s->retries : 5;
                s->next_retry      = s->retries < 10 ? esp_timer_get_time() + delay_s[i] * 1000000LL : 0;
                force              = true;
            }
        }

        // keyboard
        ukey_t k;
        int    wait = got ? 0 : 15;
        while (ui_get_key(&k, wait)) {
            wait   = 0;
            int si = (k.mods & BSP_INPUT_MODIFIER_FUNCTION) ? -1 : ui_symbol_index(&k);
            if (s->scroll > 0 && si < 0) {
                if (k.type == UK_NAV && (k.nav == BSP_INPUT_NAVIGATION_KEY_UP || k.nav == BSP_INPUT_NAVIGATION_KEY_DOWN ||
                                         k.nav == BSP_INPUT_NAVIGATION_KEY_LEFT || k.nav == BSP_INPUT_NAVIGATION_KEY_RIGHT)) {
                    int page = s->rows - 1;
                    if (k.nav == BSP_INPUT_NAVIGATION_KEY_UP) s->scroll++;
                    if (k.nav == BSP_INPUT_NAVIGATION_KEY_DOWN) s->scroll--;
                    if (k.nav == BSP_INPUT_NAVIGATION_KEY_LEFT) s->scroll += page;
                    if (k.nav == BSP_INPUT_NAVIGATION_KEY_RIGHT) s->scroll -= page;
                    int max = term_scrollback_lines(s->t);
                    if (s->scroll > max) s->scroll = max;
                    if (s->scroll < 0) s->scroll = 0;
                    force = true;
                    continue;
                }
                s->scroll = 0;
                force     = true;
                if (k.type == UK_NAV && k.nav == BSP_INPUT_NAVIGATION_KEY_ESC) continue;
            }
            switch (si) {
                case 0: leave = session_menu(s, &next); break;
                case 1: pick_snippet(s); break;
                case 2:
                    settings.font = (settings.font + 1) % fonts_count;
                    settings_save();
                    apply_geometry(s);
                    break;
                case 3:
                    if (term_scrollback_lines(s->t) > 0) {
                        int half  = s->rows / 2;
                        s->scroll = half < term_scrollback_lines(s->t) ? half : term_scrollback_lines(s->t);
                    }
                    break;
                case 4: special_keys_menu(s); break;
                case 5: {
                    bool       closed = false;
                    session_t* o      = pick_session(s, &closed);
                    if (closed) {
                        session_close(s);
                        next  = NULL;
                        leave = true;
                    } else if (o != s) {
                        next  = o;
                        leave = true;
                    }
                    break;
                }
                default:
                    if (s->ended) {
                        if (ui_is_enter(&k) && s->ops->reconnect) {
                            s->next_retry = 0;
                            try_reconnect(s);
                        } else if (k.type == UK_NAV && k.nav == BSP_INPUT_NAVIGATION_KEY_ESC) {
                            s->next_retry = 0;  // stop retrying
                        }
                        break;
                    }
                    s->typing = true;
                    term_key(s->t, &k);
                    s->typing = false;
                    break;
            }
            force = true;
            if (leave) break;
        }
        if (leave) break;
        flush(s);
        echo_flush(s);

        // screen, at most ~40 frames a second
        now = esp_timer_get_time();
        bool flashing = s->flash_until > now;
        if (now - last_frame > 25000 && (term_take_dirty(s->t) || force || flashing || s->flash_until)) {
            const theme_t* th = ui_theme();
            if (force || s->flash_until) gfx_fill(0, 0, GFX_W, GFX_H, RGB(th->bg));
            term_render(s->t, s->x0, s->y0, fonts[settings.font], th, s->scroll);
            if (settings.status_bar || s->ended) draw_status(s);
            if (flashing) {  // visual bell: a frame around the screen
                gfx_fill(0, 0, GFX_W, 6, RGB(th->accent));
                gfx_fill(0, GFX_H - 6, GFX_W, 6, RGB(th->accent));
                gfx_fill(0, 0, 6, GFX_H, RGB(th->accent));
                gfx_fill(GFX_W - 6, 0, 6, GFX_H, RGB(th->accent));
            } else if (s->flash_until) {
                s->flash_until = 0;  // one more frame without it
            }
            gfx_present();
            last_frame = now;
            force      = false;
        }
    }
    free(buf);
    if (active == s) active = NULL;
    return next;
}
