// Screens: address book, host editor, key manager (with QR code), settings.
#include "screens.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "bsp/device.h"
#include "gfx.h"
#include "qrcodegen.h"
#include "sshconn.h"
#include "store.h"
#include "tsnet.h"
#include "ui.h"

// ---------- helpers ----------

static bool pick_key(const char* title, char* out, bool allow_none) {
    static char names[MAX_KEYS][NAME_LEN];
    int         n = keys_list(names, MAX_KEYS);
    ui_item_t   items[MAX_KEYS + 1];
    int         c = 0, sel = 0;
    if (allow_none) items[c++] = (ui_item_t){"(none: password login)", NULL};
    for (int i = 0; i < n; i++) {
        if (!strcmp(names[i], out)) sel = c;
        items[c++] = (ui_item_t){names[i], key_is_encrypted(names[i]) ? "passphrase" : NULL};
    }
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list(title, items, c, &sel, hints, "Choose", "No keys yet. Create one in Keys (circle on the host list).") !=
        'E')
        return false;
    if (allow_none && sel == 0) out[0] = 0;
    else strlcpy(out, names[sel - (allow_none ? 1 : 0)], NAME_LEN);
    return true;
}

static int pick_host(const char* title) {
    ui_item_t items[MAX_HOSTS];
    char      details[MAX_HOSTS][96];
    for (int i = 0; i < hosts_count; i++) {
        snprintf(details[i], sizeof(details[i]), "%s@%s", hosts[i].user, hosts[i].host);
        items[i] = (ui_item_t){hosts[i].name, details[i]};
    }
    int         sel      = 0;
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list(title, items, hosts_count, &sel, hints, "Choose", "No hosts yet.") != 'E') return -1;
    return sel;
}

static bool sd_export(const char* name, bool private_key) {
    if (!sd_mount()) {
        ui_message("SD card", "No SD card found (it is never formatted by this app).");
        return false;
    }
    struct stat st;
    if (stat(SD_EXPORT_DIR, &st) != 0 && mkdir(SD_EXPORT_DIR, 0700) != 0) {
        ui_message("SD card", "Could not create " SD_EXPORT_DIR);
        return false;
    }
    char src[128], dst[128];
    key_path(name, src, sizeof(src), !private_key);
    snprintf(dst, sizeof(dst), SD_EXPORT_DIR "/%s%s", name, private_key ? "" : ".pub");
    FILE* in  = fopen(src, "r");
    FILE* out = in ? fopen(dst, "w") : NULL;
    bool  ok  = in && out;
    if (ok) {
        char   buf[256];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), in)) > 0) ok &= fwrite(buf, 1, n, out) == n;
    }
    if (in) fclose(in);
    if (out) fclose(out);
    char text[192];
    snprintf(text, sizeof(text), ok ? "Saved to %s" : "Writing %s failed", dst);
    ui_message("SD card", text);
    return ok;
}

// ---------- public key view with QR code ----------

static void show_pubkey(const char* name) {
    char pub[256], fp[96] = "";
    if (!key_read_pub(name, pub, sizeof(pub))) {
        ui_message("Error", "Could not read the public key.");
        return;
    }
    ssh_key_fingerprint(name, fp, sizeof(fp));
    static uint8_t qr[qrcodegen_BUFFER_LEN_MAX], tmp[qrcodegen_BUFFER_LEN_MAX];
    bool           have_qr = qrcodegen_encodeText(pub, tmp, qr, qrcodegen_Ecc_MEDIUM, qrcodegen_VERSION_MIN,
                                                  qrcodegen_VERSION_MAX, qrcodegen_Mask_AUTO, true);
    bool           big     = false;
    const char*    hints[6] = {"Back", NULL, "Install", NULL, "To SD", NULL};
    for (;;) {
        char title[64];
        snprintf(title, sizeof(title), "Public key: %s", name);
        ui_frame(title, hints, big ? "Small QR" : "Big QR");
        const theme_t* t   = ui_theme();
        int            top = UI_HEADER_H + 12;
        if (have_qr) {
            int size  = qrcodegen_getSize(qr);
            int area  = big ? GFX_H - UI_HEADER_H - UI_FOOTER_H - 24 : (GFX_H >= 600 ? 400 : 200);
            int scale = area / (size + 8);
            int px    = (size + 8) * scale;
            int qx = (GFX_W - px) / 2, qy = top;
            gfx_fill(qx, qy, px, px, 0xFFFF);
            for (int y = 0; y < size; y++)
                for (int x = 0; x < size; x++)
                    if (qrcodegen_getModule(qr, x, y))
                        gfx_fill(qx + (x + 4) * scale, qy + (y + 4) * scale, scale, scale, 0x0000);
            top += px + 10;
        }
        if (!big) {
            int y = ui_wrap_text(16, top, GFX_W - 32, ui_small(), pub, RGB(t->fg)) + 6;
            gfx_text(16, y, ui_small(), fp, RGB(t->dim), -1, GFX_W - 32);
        }
        gfx_present();
        ukey_t k;
        if (!ui_get_key(&k, 60000)) continue;
        if (ui_is_back(&k)) return;
        if (ui_is_enter(&k)) big = !big;
        int si = ui_symbol_index(&k);
        if (si == 2) {
            int h = pick_host("Install key on host");
            if (h >= 0) ssh_install_key(&hosts[h], name);
        }
        if (si == 4) sd_export(name, false);
    }
}

// ---------- keys ----------

static void new_key(void) {
    char name[NAME_LEN] = "why2025";
    for (int i = 2; key_exists(name) && i < 100; i++) snprintf(name, sizeof(name), "why2025-%d", i);
    for (;;) {
        if (!ui_input("New key", "Key name (letters, digits, - _ .):", name, sizeof(name), false)) return;
        if (!name_valid(name)) {
            ui_message("New key", "Use only letters, digits, '-', '_' and '.'.");
            continue;
        }
        if (key_exists(name)) {
            ui_message("New key", "A key with this name already exists.");
            continue;
        }
        break;
    }
    char comment[64];
    snprintf(comment, sizeof(comment), "%s@why2025-badge", name);
    if (!ui_input("New key", "Comment (shown in authorized_keys):", comment, sizeof(comment), false)) return;
    for (char* p = comment; *p; p++)
        if (*p == '\'' || *p == '\n') *p = '_';
    char pass[128] = "", pass2[128] = "";
    for (;;) {
        if (!ui_input("New key", "Passphrase (leave empty for none):", pass, sizeof(pass), true)) return;
        if (!pass[0]) break;
        pass2[0] = 0;
        if (!ui_input("New key", "Repeat the passphrase:", pass2, sizeof(pass2), true)) return;
        if (!strcmp(pass, pass2)) break;
        ui_message("New key", "The passphrases differ. Try again.");
        pass[0] = 0;
    }
    ui_busy("New key", "Generating an Ed25519 key...");
    char err[96];
    bool ok = ssh_generate_key(name, comment, pass, err, sizeof(err));
    memset(pass, 0, sizeof(pass));
    memset(pass2, 0, sizeof(pass2));
    if (!ok) {
        ui_message("New key", err);
        return;
    }
    show_pubkey(name);
}

void screen_keys(void) {
    static int  sel = 0;
    static char names[MAX_KEYS][NAME_LEN];
    for (;;) {
        int       n = keys_list(names, MAX_KEYS);
        ui_item_t items[MAX_KEYS];
        for (int i = 0; i < n; i++) items[i] = (ui_item_t){names[i], key_is_encrypted(names[i]) ? "ed25519, passphrase" : "ed25519"};
        const char* hints[6] = {"Back", "New", "Install", "Delete", "Backup", NULL};
        int r = ui_list("SSH keys", items, n, &sel, hints, "Show", "No keys yet.\n\nPress the triangle to generate an Ed25519 key.");
        if (r == -1 || r == 0) return;
        if (r == 1) {
            if (n >= MAX_KEYS) ui_message("Keys", "Too many keys.");
            else new_key();
            continue;
        }
        if (n == 0) continue;
        const char* name = names[sel];
        if (r == 'E') show_pubkey(name);
        if (r == 2) {
            int h = pick_host("Install key on host");
            if (h >= 0) ssh_install_key(&hosts[h], name);
        }
        if (r == 3) {
            char text[160];
            snprintf(text, sizeof(text), "Delete key '%s'? Servers that only accept this key will refuse you.", name);
            if (ui_confirm("Delete key", text)) {
                key_delete(name);
                for (int i = 0; i < hosts_count; i++)
                    if (!strcmp(hosts[i].key, name)) hosts[i].key[0] = 0;
                hosts_save();
            }
        }
        if (r == 4) {
            static int  esel     = 0;
            ui_item_t   e[]      = {{"Public key to SD card", NULL}, {"Private key to SD card (backup)", NULL}};
            const char* eh[6]    = {"Back", NULL, NULL, NULL, NULL, NULL};
            if (ui_list("Backup / export", e, 2, &esel, eh, "Save", NULL) != 'E') continue;
            if (esel == 1) {
                char text[256];
                snprintf(text, sizeof(text),
                         "Copy the PRIVATE key '%s' to " SD_EXPORT_DIR " on the SD card?%s", name,
                         key_is_encrypted(name) ? "\nIt is protected by its passphrase."
                                                : "\nWARNING: this key has no passphrase; anyone with the card can use it.");
                if (!ui_confirm("Backup private key", text)) continue;
            }
            sd_export(name, esel == 1);
        }
    }
}

// ---------- host editor ----------

static const char* const via_names[3] = {"auto", "direct", "Tailscale"};

static void edit_host(int index, bool is_new, const host_t* preset) {
    host_t h = is_new ? (preset ? *preset : (host_t){.port = 22}) : hosts[index];
    static int sel;
    sel = 0;
    for (;;) {
        char port[8];
        snprintf(port, sizeof(port), "%d", h.port);
        ui_item_t items[] = {
            {"Name", h.name[0] ? h.name : "-"},
            {"User", h.user[0] ? h.user : "(ask)"},
            {"Host", h.host[0] ? h.host : "-"},
            {"Port", port},
            {"Key", h.key[0] ? h.key : "(password)"},
            {"Route", via_names[h.via]},
            {"Install key on this host", NULL},
            {"Forget host key", NULL},
            {"Delete host", NULL},
        };
        int         count    = is_new ? 6 : 9;
        const char* hints[6] = {"Save", NULL, NULL, NULL, NULL, "Cancel"};
        int r = ui_list(is_new ? "New host" : "Edit host", items, count, &sel, hints, "Change", NULL);
        if (r == 5) return;
        if (r == 0 || r == -1) {
            if (!h.host[0]) {
                if (r == -1 || ui_confirm("Host", "No host address: discard?")) return;
                continue;
            }
            if (!h.name[0]) strlcpy(h.name, h.host, sizeof(h.name));
            if (is_new) {
                if (hosts_count >= MAX_HOSTS) {
                    ui_message("Hosts", "The address book is full.");
                    return;
                }
                hosts[hosts_count++] = h;
            } else {
                hosts[index] = h;
            }
            hosts_save();
            return;
        }
        if (r != 'E') continue;
        switch (sel) {
            case 0: ui_input("Name", "Name in the list:", h.name, sizeof(h.name), false); break;
            case 1: ui_input("User", "User name (empty: ask when connecting):", h.user, sizeof(h.user), false); break;
            case 2: ui_input("Host", "Host name or IP address:", h.host, sizeof(h.host), false); break;
            case 3:
                if (ui_input("Port", "SSH port:", port, sizeof(port), false) && atoi(port) > 0 && atoi(port) < 65536)
                    h.port = atoi(port);
                break;
            case 4: pick_key("Key for this host", h.key, true); break;
            case 5:
                h.via = (h.via + 1) % 3;
                if (h.via != HOST_VIA_DIRECT && !settings.tailscale)
                    ui_message("Route", "Tailscale is off: switch it on under Settings > Tailscale. 'auto' goes over "
                                        "Tailscale when the host is a device on your tailnet, else directly.");
                break;
            case 6: {
                char key[NAME_LEN];
                strlcpy(key, h.key, sizeof(key));
                if (!key[0] && !pick_key("Which key?", key, false)) break;
                if (!key[0]) break;
                strlcpy(h.key, key, sizeof(h.key));
                hosts[index] = h;
                hosts_save();
                ssh_install_key(&h, key);
                break;
            }
            case 7:
                if (ui_confirm("Forget host key", "Remove the saved host key? You will be asked to check the "
                                                  "fingerprint again on the next connection."))
                    ui_message("Forget host key", ssh_forget_host(&h) ? "Removed." : "No saved key for this host.");
                break;
            case 8: {
                char text[128];
                snprintf(text, sizeof(text), "Delete '%s' from the address book?", h.name);
                if (ui_confirm("Delete host", text)) {
                    memmove(&hosts[index], &hosts[index + 1], (hosts_count - index - 1) * sizeof(host_t));
                    hosts_count--;
                    hosts_save();
                    return;
                }
                break;
            }
        }
    }
}

// ---------- Tailscale ----------

// QR code of text, centred at the top y, at most area pixels wide; returns the bottom y (or y if it failed).
static int draw_qr(const char* text, int y, int area) {
    static uint8_t qr[qrcodegen_BUFFER_LEN_MAX], tmp[qrcodegen_BUFFER_LEN_MAX];
    if (!qrcodegen_encodeText(text, tmp, qr, qrcodegen_Ecc_LOW, qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                              qrcodegen_Mask_AUTO, true))
        return y;
    int size  = qrcodegen_getSize(qr);
    int scale = area / (size + 8);
    int px    = (size + 8) * scale;
    int qx    = (GFX_W - px) / 2;
    gfx_fill(qx, y, px, px, 0xFFFF);
    for (int j = 0; j < size; j++)
        for (int i = 0; i < size; i++)
            if (qrcodegen_getModule(qr, i, j)) gfx_fill(qx + (i + 4) * scale, y + (j + 4) * scale, scale, scale, 0x0000);
    return y + px;
}

// Wait for Tailscale to come up; show the login QR code when it asks for one.
static void tailscale_login(void) {
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    char        url[256] = "";
    for (;;) {
        ts_state_t st = tsnet_state();
        if (st == TS_CONNECTED) {
            char text[96];
            snprintf(text, sizeof(text), "This badge is on your tailnet: %s", tsnet_state_text());
            ui_message("Tailscale", text);
            return;
        }
        if (st == TS_OFF) return;
        if (st == TS_NEEDS_LOGIN && !url[0]) tsnet_login_url(url, sizeof(url));
        ui_frame("Tailscale login", hints, NULL);
        const theme_t* t = ui_theme();
        int            y = UI_HEADER_H + 12;
        if (st == TS_NEEDS_LOGIN && url[0]) {
            y = ui_wrap_text(16, y, GFX_W - 32, ui_small(),
                             "Scan the code with your phone (or open the link) and log in to add this badge to your "
                             "tailnet. This screen continues by itself.",
                             RGB(t->fg)) + 8;
            int area = GFX_H - UI_FOOTER_H - y - 60;  // room for the link below it
            y        = draw_qr(url, y, area < 440 ? area : 440) + 8;
            ui_wrap_text(16, y, GFX_W - 32, ui_small(), url, RGB(t->dim));
        } else {
            char text[96];
            snprintf(text, sizeof(text), "Tailscale: %s...", tsnet_state_text());
            ui_wrap_text(16, y, GFX_W - 32, ui_font(), text, RGB(t->fg));
        }
        gfx_present();
        ukey_t k;
        if (ui_get_key(&k, 500) && ui_is_back(&k)) return;
    }
}

static void tailscale_peers(void) {
    static int sel = 0;
    for (;;) {
        int       n = tsnet_peer_count();
        static char names[64][64], details[64][40];
        static uint32_t ips[64];
        ui_item_t items[64];
        int       count = 0;
        for (int i = 0; i < n && count < 64; i++) {
            bool online, direct;
            if (!tsnet_peer(i, names[count], sizeof(names[count]), &ips[count], &online, &direct)) continue;
            char ip[16];
            tsnet_ip_str(ips[count], ip);
            char* dot = strchr(names[count], '.');  // short name
            if (dot) *dot = 0;
            snprintf(details[count], sizeof(details[count]), "%s %s", ip, !online ? "offline" : direct ? "direct" : "relay");
            items[count] = (ui_item_t){names[count], details[count]};
            count++;
        }
        const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
        int r = ui_list("Tailnet devices", items, count, &sel, hints, "Add host", "No devices (yet).");
        if (r != 'E') return;
        if (sel < 0 || sel >= count) continue;
        host_t h = {.port = 22, .via = HOST_VIA_TAILSCALE};
        strlcpy(h.name, names[sel], sizeof(h.name));
        strlcpy(h.host, names[sel], sizeof(h.host));
        edit_host(hosts_count, true, &h);
    }
}

static void screen_tailscale(void) {
    static int sel = 0;
    for (;;) {
        char      peers[16];
        snprintf(peers, sizeof(peers), "%d", tsnet_peer_count());
        ui_item_t items[] = {
            {"Tailscale", settings.tailscale ? "on" : "off"},
            {"Status", tsnet_state_text()},
            {"Device name", settings.ts_name},
            {"Devices on the tailnet", peers},
            {"Log out (forget this badge)", NULL},
        };
        const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
        int r = ui_list("Tailscale", items, settings.tailscale ? 5 : 1, &sel, hints, "Change", NULL);
        if (r != 'E') return;
        switch (sel) {
            case 0:
                settings.tailscale = !settings.tailscale;
                settings_save();
                if (settings.tailscale) {
                    tsnet_start();
                    tailscale_login();
                } else {
                    ui_busy("Tailscale", "Stopping...");
                    tsnet_stop();
                }
                break;
            case 1: tailscale_login(); break;
            case 2: {
                char name[NAME_LEN];
                strlcpy(name, settings.ts_name, sizeof(name));
                if (ui_input("Device name", "Name of this badge on the tailnet:", name, sizeof(name), false) &&
                    name_valid(name) && strcmp(name, settings.ts_name)) {
                    strlcpy(settings.ts_name, name, sizeof(settings.ts_name));
                    settings_save();
                    ui_busy("Tailscale", "Restarting...");
                    tsnet_stop();
                    tsnet_start();
                }
                break;
            }
            case 3: tailscale_peers(); break;
            case 4:
                if (ui_confirm("Log out", "Forget this badge's Tailscale keys? You will have to log in again "
                                          "(and can remove the old entry in the Tailscale admin console).")) {
                    ui_busy("Tailscale", "Logging out...");
                    tsnet_logout();
                    tsnet_start();
                    tailscale_login();
                }
                break;
        }
    }
}

// ---------- settings ----------

// Theme list, drawn in the highlighted theme while you move through it (live preview).
static void theme_preview(int i) { settings.theme = i; }

void pick_theme(void) {
    int       orig = settings.theme, cur = settings.theme;
    ui_item_t items[32];
    int       n = themes_count < 32 ? themes_count : 32;
    for (int i = 0; i < n; i++) items[i] = (ui_item_t){themes[i].name, i == orig ? "current" : NULL};
    const char* h[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    ui_list_on_move  = theme_preview;
    settings.theme   = ui_list("Theme", items, n, &cur, h, "Choose", NULL) == 'E' ? cur : orig;
}

void pick_font(void) {
    static char details[16][24];
    ui_item_t   items[16];
    int         n   = fonts_count < 16 ? fonts_count : 16;
    int         cur = settings.font;
    for (int i = 0; i < n; i++) {
        int cols = GFX_W / fonts[i]->w, rows = (GFX_H - 18) / fonts[i]->h;
        snprintf(details[i], sizeof(details[i]), "%s%dx%d chars", i == settings.font ? "current, " : "", cols, rows);
        items[i] = (ui_item_t){fonts[i]->name, details[i]};
    }
    const char* h[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list("Terminal font", items, n, &cur, h, "Choose", NULL) == 'E') settings.font = cur;
}

void screen_settings(void) {
    static int sel = 0;
    static const int sb_opts[] = {0, 500, 1000, 2000, 5000};
    for (;;) {
        char      theme_l[48], font_l[48], bar_l[16], sb_l[16];
        snprintf(theme_l, sizeof(theme_l), "%s", themes[settings.theme].name);
        snprintf(font_l, sizeof(font_l), "%s", fonts[settings.font]->name);
        snprintf(bar_l, sizeof(bar_l), "%s", settings.status_bar ? "on" : "off");
        snprintf(sb_l, sizeof(sb_l), "%d lines", settings.scrollback);
        ui_item_t   items[] = {{"Theme", theme_l},   {"Terminal font", font_l}, {"Status bar", bar_l},
                               {"Scrollback", sb_l}, {"Tailscale", tsnet_state_text()},
                               {"Rotate with the badge", gfx_autorotate() ? "on" : "off"}};
        const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};

        int r = -2;
        r = ui_list("Settings", items, 6, &sel, hints, "Change", NULL);
        if (r != 'E') {
            settings_save();
            return;
        }
        if (sel == 0) pick_theme();
        if (sel == 1) pick_font();
        if (sel == 2) settings.status_bar = !settings.status_bar;
        if (sel == 3) {
            static char labels[5][16];
            ui_item_t   opts[5];
            int         cur = 0;
            for (int i = 0; i < 5; i++) {
                snprintf(labels[i], sizeof(labels[i]), "%d lines", sb_opts[i]);
                opts[i] = (ui_item_t){labels[i], sb_opts[i] == settings.scrollback ? "current" : NULL};
                if (sb_opts[i] == settings.scrollback) cur = i;
            }
            const char* h[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
            if (ui_list("Scrollback", opts, 5, &cur, h, "Choose", NULL) == 'E') settings.scrollback = sb_opts[cur];
        }
        if (sel == 4) screen_tailscale();
        if (sel == 5) gfx_set_autorotate(!gfx_autorotate());
        settings_save();
    }
}

// ---------- quick connect ----------

static void quick_connect(void) {
    static char target[96] = "";
    if (!ui_input("Quick connect", "user@host[:port]", target, sizeof(target), false) || !target[0]) return;
    host_t h   = {.port = 22};
    char   tmp[96];
    strlcpy(tmp, target, sizeof(tmp));
    char* at   = strchr(tmp, '@');
    char* host = tmp;
    if (at) {
        *at = 0;
        strlcpy(h.user, tmp, sizeof(h.user));
        host = at + 1;
    }
    char* colon = strrchr(host, ':');
    if (colon && !strchr(colon + 1, ']')) {
        *colon = 0;
        if (atoi(colon + 1) > 0) h.port = atoi(colon + 1);
    }
    strlcpy(h.host, host, sizeof(h.host));
    strlcpy(h.name, host, sizeof(h.name));
    ssh_run_session(&h);
    if (hosts_count < MAX_HOSTS) {
        bool known = false;
        for (int i = 0; i < hosts_count; i++)
            if (!strcmp(hosts[i].host, h.host) && !strcmp(hosts[i].user, h.user) && hosts[i].port == h.port) known = true;
        if (!known && ui_confirm("Quick connect", "Add this host to the address book?")) {
            hosts[hosts_count++] = h;
            hosts_save();
        }
    }
}

// ---------- host list (main screen) ----------

void screen_hosts(void) {
    static int sel = 0;
    for (;;) {
        ui_item_t items[MAX_HOSTS];
        char      details[MAX_HOSTS][112];
        for (int i = 0; i < hosts_count; i++) {
            const host_t* h = &hosts[i];
            if (h->port != 22) snprintf(details[i], sizeof(details[i]), "%s@%s:%d", h->user, h->host, h->port);
            else snprintf(details[i], sizeof(details[i]), "%s@%s", h->user, h->host);
            items[i] = (ui_item_t){h->name, details[i]};
        }
        const char* hints[6] = {"Quit", "New", "Edit", "Keys", "Settings", "Quick"};
        int r = ui_list("SSH Terminal", items, hosts_count, &sel, hints, "Connect",
                        "No hosts yet.\n\nTriangle: add a host\nDiamond: quick connect\nCircle: manage SSH keys\n"
                        "Cloud: themes and fonts");
        switch (r) {
            case 'E': ssh_run_session(&hosts[sel]); break;
            case 0:
            case -1:
                if (ui_confirm("Quit", "Back to the launcher?")) bsp_device_restart_to_launcher();
                break;
            case 1: edit_host(hosts_count, true, NULL); break;
            case 2:
                if (hosts_count) edit_host(sel, false, NULL);
                break;
            case 3: screen_keys(); break;
            case 4: screen_settings(); break;
            case 5: quick_connect(); break;
        }
    }
}
