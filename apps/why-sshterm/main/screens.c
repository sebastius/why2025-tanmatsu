// Screens: address book, host editor, key manager (with QR code), settings.
#include "device.h"
#include "screens.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bsp/device.h"
#include "esp_attr.h"
#include "sdkconfig.h"
#include "gfx.h"
#include "qrcodegen.h"
#include "sshconn.h"
#include "store.h"
#include "tsnet.h"
#include "ui.h"
#include "wgnet.h"
#include "serial.h"
#include "session.h"
#include "sftp.h"
#include "sshimport.h"
#include "wol.h"
#include "bell.h"

// ---------- helpers ----------

static bool pick_key(const char* title, char* out, bool allow_none) {
    EXT_RAM_BSS_ATTR static char names[MAX_KEYS][NAME_LEN];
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
    EXT_RAM_BSS_ATTR static uint8_t qr[qrcodegen_BUFFER_LEN_MAX], tmp[qrcodegen_BUFFER_LEN_MAX];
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
    snprintf(comment, sizeof(comment), "%s@" DEV_HOST, name);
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

// A private key file from SD_EXPORT_DIR (not .pub, .conf, config): stored on the badge under a name.
static void import_key(void) {
    if (!sd_mount()) {
        ui_message("Import key", "No SD card found.");
        return;
    }
    EXT_RAM_BSS_ATTR static char names[24][64];
    ui_item_t   items[24];
    int         n = 0;
    DIR*        d = opendir(SD_EXPORT_DIR);
    struct dirent* e;
    while (d && (e = readdir(d)) && n < 24) {
        size_t len = strlen(e->d_name);
        if (e->d_type == DT_DIR || len >= sizeof(names[0]) || e->d_name[0] == '.') continue;
        if ((len > 4 && (!strcasecmp(e->d_name + len - 4, ".pub") || !strcasecmp(e->d_name + len - 4, ".log"))) ||
            (len > 5 && !strcasecmp(e->d_name + len - 5, ".conf")) || !strcasecmp(e->d_name, "config") ||
            (len > 7 && !strcasecmp(e->d_name + len - 7, ".config")) || !strcasecmp(e->d_name, "known_hosts"))
            continue;
        strlcpy(names[n], e->d_name, sizeof(names[n]));
        items[n] = (ui_item_t){names[n], NULL};
        n++;
    }
    if (d) closedir(d);
    if (!n) {
        ui_message("Import key", "Copy the private key file (e.g. id_ed25519) to the folder " SD_EXPORT_DIR
                                 " on the SD card, then try again.");
        return;
    }
    int         sel      = 0;
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list("Import key from SD card", items, n, &sel, hints, "Import", NULL) != 'E') return;
    char name[NAME_LEN];
    strlcpy(name, names[sel], sizeof(name));
    for (char* p = name; *p; p++)
        if (!strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.", *p)) *p = '_';
    for (;;) {
        if (!ui_input("Import key", "Name for the key on the " DEV_NAME ":", name, sizeof(name), false)) return;
        if (!name_valid(name)) ui_message("Import key", "Use only letters, digits, '-', '_' and '.'.");
        else if (key_exists(name)) ui_message("Import key", "A key with this name already exists.");
        else break;
    }
    char path[128], err[160];
    snprintf(path, sizeof(path), SD_EXPORT_DIR "/%s", names[sel]);
    ui_busy("Import key", "Reading the key...");
    if (!ssh_import_key(path, name, err, sizeof(err))) {
        ui_message("Import key", err);
        return;
    }
    if (ui_confirm("Import key", "Imported. Delete the private key file from the SD card now that the " DEV_NAME " has it?"))
        unlink(path);
}

void screen_keys(void) {
    static int  sel = 0;
    EXT_RAM_BSS_ATTR static char names[MAX_KEYS][NAME_LEN];
    EXT_RAM_BSS_ATTR static char types[MAX_KEYS][40];
    for (;;) {
        int       n = keys_list(names, MAX_KEYS);
        ui_item_t items[MAX_KEYS];
        for (int i = 0; i < n; i++) {
            char pub[256] = "";
            key_read_pub(names[i], pub, sizeof(pub));
            pub[strcspn(pub, " ")] = 0;
            const char* t = !strncmp(pub, "ssh-", 4) ? pub + 4 : !strncmp(pub, "ecdsa-sha2-", 11) ? pub + 11 : pub;
            snprintf(types[i], sizeof(types[i]), "%.24s%s", t, key_is_encrypted(names[i]) ? ", passphrase" : "");
            items[i] = (ui_item_t){names[i], types[i]};
        }
        const char* hints[6] = {"Back", "New", "Install", "Delete", "Backup", "Import"};
        int r = ui_list("SSH keys", items, n, &sel, hints, "Show", "No keys yet.\n\nPress the triangle to generate an Ed25519 key.");
        if (r == -1 || r == 0) return;
        if (r == 1 || r == 5) {
            if (n >= MAX_KEYS) ui_message("Keys", "Too many keys.");
            else if (r == 1) new_key();
            else import_key();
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

// ---- small editors ----

static bool pick_option(const char* title, const char* const* opts, int n, int* val) {
    ui_item_t items[24];
    for (int i = 0; i < n && i < 24; i++) items[i] = (ui_item_t){opts[i], i == *val ? "current" : NULL};
    int         sel      = *val >= 0 && *val < n ? *val : 0;
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list(title, items, n, &sel, hints, "Choose", NULL) != 'E') return false;
    *val = sel;
    return true;
}

static void edit_int(const char* title, const char* prompt, int* v, int min, int max) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", *v);
    if (!ui_input(title, prompt, buf, sizeof(buf), false)) return;
    char* end;
    long  n = strtol(buf, &end, 10);
    if (end == buf || *end || n < min || n > max) {
        char text[96];
        snprintf(text, sizeof(text), "Enter a number from %d to %d.", min, max);
        ui_message(title, text);
        return;
    }
    *v = (int)n;
}

// A GPIO for the top UART: one of the addon connector's pins, none, or any number.
static void pick_pin(const char* title, int* pin, bool allow_none) {
    ui_item_t items[SERIAL_TOP_PINS + 2];
    int       n = 0, cur = 0;
    if (allow_none) items[n++] = (ui_item_t){"(not used)", *pin < 0 ? "current" : NULL};
    for (int i = 0; i < SERIAL_TOP_PINS; i++) {
        if (serial_top_pins[i].gpio == *pin) cur = n;
        items[n++] = (ui_item_t){serial_top_pins[i].label, serial_top_pins[i].gpio == *pin ? "current" : NULL};
    }
    char other[32];
    snprintf(other, sizeof(other), "Other GPIO number...");
    items[n++] = (ui_item_t){other, NULL};
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list(title, items, n, &cur, hints, "Choose", NULL) != 'E') return;
    if (allow_none && cur == 0) *pin = -1;
    else if (cur == n - 1) {
        int v = *pin >= 0 ? *pin : 0;
        edit_int(title, "ESP32-P4 GPIO number (careful: pins of the badge itself must not be used):", &v, 0, 54);
        *pin = v;
    } else *pin = serial_top_pins[cur - (allow_none ? 1 : 0)].gpio;
}

static const char* const via_names[HOST_VIA_COUNT] = {"auto", "direct", "Tailscale", "WireGuard"};

// Jump host: another SSH host in the address book (not this one), or none.
static void pick_jump(host_t* h, int self) {
    static int  idx[MAX_HOSTS + 1];
    ui_item_t   items[MAX_HOSTS + 1];
    int         n = 0, cur = 0;
    items[n]      = (ui_item_t){"(none)", h->jump[0] ? NULL : "current"};
    idx[n++]      = -1;
    for (int i = 0; i < hosts_count; i++) {
        if (i == self || hosts[i].type != HOST_SSH) continue;
        bool is_cur = !strcmp(hosts[i].name, h->jump);
        if (is_cur) cur = n;
        items[n]   = (ui_item_t){hosts[i].name, is_cur ? "current" : hosts[i].host};
        idx[n++]   = i;
    }
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list("Jump host", items, n, &cur, hints, "Choose", NULL) != 'E') return;
    if (idx[cur] < 0) h->jump[0] = 0;
    else strlcpy(h->jump, hosts[idx[cur]].name, sizeof(h->jump));
    if (h->jump[0])
        ui_message("Jump host", "The connection goes through this host (like ssh -J): log in there first, and "
                                "it connects on to the host name and port of this entry, as the jump host sees it.");
}

static const char* const parity_names[] = {"none", "odd", "even", "mark", "space"};
static const char* const stop_names[]   = {"1", "1.5", "2"};
static const char* const flow_names[]   = {"none", "RTS/CTS (hardware)", "XON/XOFF (software)"};
static const char* const enter_names[]  = {"CR", "LF", "CR LF"};
static const char* const rxnl_names[]   = {"as they come", "LF -> CR LF", "CR -> CR LF"};
static const char* const bs_names[]     = {"DEL (0x7F)", "BS (0x08, Ctrl+H)"};
static const char* const port_names[]   = {"UART on the addon connector (top)", "Built-in CH340 (USB-C side port)",
                                           "USB serial adapter (bottom USB-C)"};

static void pick_baud(int* baud) {
    static const int   rates[] = {300,    1200,   2400,   4800,   9600,    19200,   38400,   57600,  74880,  115200,
                                  230400, 250000, 460800, 500000, 921600, 1000000, 1500000, 2000000, 3000000};
    const int          n       = sizeof(rates) / sizeof(rates[0]);
    EXT_RAM_BSS_ATTR static char        labels[sizeof(rates) / sizeof(rates[0]) + 1][16];
    const char*        opts[sizeof(rates) / sizeof(rates[0]) + 1];
    int                cur = n;
    for (int i = 0; i < n; i++) {
        snprintf(labels[i], sizeof(labels[i]), "%d", rates[i]);
        opts[i] = labels[i];
        if (rates[i] == *baud) cur = i;
    }
    opts[n] = "Other...";
    int sel = cur;
    if (!pick_option("Baud rate", opts, n + 1, &sel)) return;
    if (sel < n) *baud = rates[sel];
    else edit_int("Baud rate", "Bits per second:", baud, 50, 12000000);
}

static bool save_host(host_t* h, int index, bool is_new) {
    if (!h->name[0]) strlcpy(h->name, h->type == HOST_SERIAL ? "Serial" : h->host, sizeof(h->name));
    if (!is_new && strcmp(hosts[index].name, h->name))  // renamed: hosts that jump through it follow
        for (int i = 0; i < hosts_count; i++)
            if (!strcmp(hosts[i].jump, hosts[index].name)) strlcpy(hosts[i].jump, h->name, sizeof(hosts[i].jump));
    if (is_new) {
        if (hosts_count >= MAX_HOSTS) {
            ui_message("Hosts", "The address book is full.");
            return false;
        }
        hosts[hosts_count++] = *h;
    } else {
        hosts[index] = *h;
    }
    hosts_save();
    return true;
}

static bool delete_host(int index) {
    char text[128];
    snprintf(text, sizeof(text), "Delete '%s' from the address book?", hosts[index].name);
    if (!ui_confirm("Delete", text)) return false;
    memmove(&hosts[index], &hosts[index + 1], (hosts_count - index - 1) * sizeof(host_t));
    hosts_count--;
    hosts_save();
    return true;
}

enum {
    E_NAME, E_USER, E_HOST, E_PORT, E_KEY, E_ROUTE, E_JUMP, E_CMD, E_CMD_MODE, E_MAC, E_WOL_BCAST, E_WOL_WAIT, E_LOG,
    E_FILES, E_WAKE, E_INSTALL, E_FORGET, E_DELETE,
    // serial
    E_SPORT, E_USBDEV, E_DTR, E_RTS, E_TX, E_RX, E_RTSPIN, E_CTSPIN, E_INVTX, E_INVRX, E_BAUD, E_DATA, E_PARITY,
    E_STOP, E_FLOW, E_ENTER, E_RXNL, E_BS, E_ECHO, E_HEX, E_DELAY,
};

static void edit_host(int index, bool is_new, const host_t* preset) {
    host_t h;
    if (is_new) {
        if (preset) h = *preset;
        else host_defaults(&h, HOST_SSH);
    } else {
        h = hosts[index];
    }
    static int sel;
    sel = 0;
    for (;;) {
        ui_item_t items[40];
        int       ids[40], n = 0;
        char      port[8], wol_wait[24], baud[12], data[4], delay[16], tx[12], rx[12], rtsp[12], ctsp[12], usbdev[16];
#define ADD(id, text, detail) (items[n] = (ui_item_t){text, detail}, ids[n++] = id)
        ADD(E_NAME, "Name", h.name[0] ? h.name : "-");
        if (h.type == HOST_SSH) {
            snprintf(port, sizeof(port), "%d", h.port);
            ADD(E_USER, "User", h.user[0] ? h.user : "(ask)");
            ADD(E_HOST, "Host", h.host[0] ? h.host : "-");
            ADD(E_PORT, "Port", port);
            ADD(E_KEY, "Key", h.key[0] ? h.key : "(password)");
            ADD(E_ROUTE, "Route", h.jump[0] ? "via jump host" : via_names[h.via]);
            ADD(E_JUMP, "Jump host", h.jump[0] ? h.jump : "(none)");
            ADD(E_CMD, "Startup command", h.command[0] ? h.command : "(none)");
            if (h.command[0]) ADD(E_CMD_MODE, "Startup command is", h.command_exec ? "run instead of the shell" : "typed into the shell");
            ADD(E_MAC, "Wake-on-LAN MAC", h.mac[0] ? h.mac : "(none)");
            if (h.mac[0]) {
                snprintf(wol_wait, sizeof(wol_wait), h.wol_wait ? "%d s" : "off", h.wol_wait);
                ADD(E_WOL_WAIT, "Wake before connecting, wait max", wol_wait);
                ADD(E_WOL_BCAST, "Wake-on-LAN broadcast", h.wol_bcast[0] ? h.wol_bcast : "255.255.255.255");
            }
            ADD(E_LOG, "Log sessions to SD card", h.log ? "on" : "off");
            if (!is_new) {
                ADD(E_FILES, "Files (SFTP)...", NULL);
                if (h.mac[0]) ADD(E_WAKE, "Wake now (send magic packet)", NULL);
                ADD(E_INSTALL, "Install key on this host", NULL);
                ADD(E_FORGET, "Forget host key", NULL);
            }
        } else {
            serial_cfg_t* c = &h.ser;
            ADD(E_SPORT, "Port", port_names[c->port]);
            if (c->port == SER_USB) {
                snprintf(usbdev, sizeof(usbdev), c->usb_device ? "adapter %d" : "the first found", c->usb_device + 1);
                ADD(E_USBDEV, "USB adapter", usbdev);
                ADD(E_DTR, "DTR when opening", c->dtr ? "on" : "off");
                ADD(E_RTS, "RTS when opening", c->rts ? "on" : "off");
            }
            if (c->port == SER_UART_TOP) {
                snprintf(tx, sizeof(tx), "GPIO%d", c->tx_pin);
                snprintf(rx, sizeof(rx), "GPIO%d", c->rx_pin);
                snprintf(rtsp, sizeof(rtsp), c->rts_pin >= 0 ? "GPIO%d" : "not used", c->rts_pin);
                snprintf(ctsp, sizeof(ctsp), c->cts_pin >= 0 ? "GPIO%d" : "not used", c->cts_pin);
                ADD(E_TX, "TX pin (badge sends)", tx);
                ADD(E_RX, "RX pin (badge receives)", rx);
                ADD(E_RTSPIN, "RTS pin", rtsp);
                ADD(E_CTSPIN, "CTS pin", ctsp);
                ADD(E_INVTX, "Invert TX", c->invert_tx ? "yes" : "no");
                ADD(E_INVRX, "Invert RX", c->invert_rx ? "yes" : "no");
                if (c->rts_pin >= 0 && c->flow != FLOW_RTSCTS) ADD(E_RTS, "RTS when opening", c->rts ? "on" : "off");
            }
            snprintf(baud, sizeof(baud), "%d", c->baud);
            snprintf(data, sizeof(data), "%d", c->data_bits);
            snprintf(delay, sizeof(delay), c->char_delay ? "%d ms" : "none", c->char_delay);
            ADD(E_BAUD, "Baud rate", baud);
            ADD(E_DATA, "Data bits", data);
            ADD(E_PARITY, "Parity", parity_names[c->parity]);
            ADD(E_STOP, "Stop bits", stop_names[c->stop_bits]);
            ADD(E_FLOW, "Flow control", flow_names[c->flow]);
            ADD(E_ENTER, "Enter sends", enter_names[c->enter]);
            ADD(E_RXNL, "Incoming line ends", rxnl_names[c->rx_newline]);
            ADD(E_BS, "Backspace sends", bs_names[c->backspace]);
            ADD(E_ECHO, "Local echo", c->local_echo ? "on" : "off");
            ADD(E_HEX, "Show as hex", c->hex ? "on" : "off");
            ADD(E_DELAY, "Delay between characters", delay);
            ADD(E_LOG, "Log sessions to SD card", h.log ? "on" : "off");
        }
        if (!is_new) ADD(E_DELETE, "Delete", NULL);
#undef ADD
        const char* hints[6] = {"Save", NULL, NULL, NULL, NULL, "Cancel"};
        if (sel >= n) sel = 0;
        const char* title = is_new ? (h.type == HOST_SERIAL ? "New serial port" : "New host")
                                   : (h.type == HOST_SERIAL ? "Edit serial port" : "Edit host");
        int r = ui_list(title, items, n, &sel, hints, "Change", NULL);
        if (r == 5) return;
        if (r == 0 || r == -1) {
            if (h.type == HOST_SSH && !h.host[0]) {
                if (r == -1 || ui_confirm("Host", "No host address: discard?")) return;
                continue;
            }
            save_host(&h, index, is_new);
            return;
        }
        if (r != 'E') continue;
        serial_cfg_t* c = &h.ser;
        int           v;
        switch (ids[sel]) {
            case E_NAME: ui_input("Name", "Name in the list:", h.name, sizeof(h.name), false); break;
            case E_USER: ui_input("User", "User name (empty: ask when connecting):", h.user, sizeof(h.user), false); break;
            case E_HOST: ui_input("Host", "Host name or IP address:", h.host, sizeof(h.host), false); break;
            case E_PORT: edit_int("Port", "SSH port:", &h.port, 1, 65535); break;
            case E_KEY: pick_key("Key for this host", h.key, true); break;
            case E_ROUTE:
                h.via = (h.via + 1) % HOST_VIA_COUNT;
                if (h.via == HOST_VIA_TAILSCALE && !settings.tailscale)
                    ui_message("Route", "Tailscale is off: switch it on under Settings > Tailscale.");
                if (h.via == HOST_VIA_WIREGUARD && !settings.wireguard)
                    ui_message("Route", "WireGuard is off: switch it on under Settings > WireGuard.");
                if (h.via == HOST_VIA_AUTO && (settings.tailscale || settings.wireguard))
                    ui_message("Route", "'auto' goes over Tailscale when the host is a device on your tailnet, over "
                                        "WireGuard when its address is in the tunnel's AllowedIPs, else directly.");
                break;
            case E_JUMP: pick_jump(&h, is_new ? -1 : index); break;
            case E_CMD:
                ui_input("Startup command", "Command after logging in (e.g. tmux new -A -s main), empty: none:",
                         h.command, sizeof(h.command), false);
                break;
            case E_CMD_MODE: h.command_exec = !h.command_exec; break;
            case E_MAC: {
                char mac[24];
                strlcpy(mac, h.mac, sizeof(mac));
                if (!ui_input("Wake-on-LAN", "MAC address of the host (aa:bb:cc:dd:ee:ff), empty: none:", mac,
                              sizeof(mac), false))
                    break;
                unsigned char raw[6];
                if (mac[0] && !wol_parse_mac(mac, raw)) {
                    ui_message("Wake-on-LAN", "That is not a MAC address.");
                    break;
                }
                if (mac[0])
                    snprintf(h.mac, sizeof(h.mac), "%02x:%02x:%02x:%02x:%02x:%02x", raw[0], raw[1], raw[2], raw[3],
                             raw[4], raw[5]);
                else h.mac[0] = 0;
                if (h.mac[0] && !h.wol_wait) h.wol_wait = 60;
                break;
            }
            case E_WOL_WAIT:
                edit_int("Wake-on-LAN", "When the host does not answer: wake it and wait at most this many seconds "
                                        "(0: do not wake when connecting):",
                         &h.wol_wait, 0, 600);
                break;
            case E_WOL_BCAST:
                ui_input("Wake-on-LAN", "Broadcast address (e.g. 192.168.1.255), empty: 255.255.255.255:", h.wol_bcast,
                         sizeof(h.wol_bcast), false);
                break;
            case E_LOG: h.log = !h.log; break;
            case E_FILES: sftp_browse_host(&h); break;
            case E_WAKE:
                ui_message("Wake-on-LAN", wol_send(h.mac, h.wol_bcast) ? "Magic packet sent." : "Sending failed.");
                break;
            case E_INSTALL: {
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
            case E_FORGET:
                if (ui_confirm("Forget host key", "Remove the saved host key? You will be asked to check the "
                                                  "fingerprint again on the next connection."))
                    ui_message("Forget host key", ssh_forget_host(&h) ? "Removed." : "No saved key for this host.");
                break;
            case E_DELETE:
                if (delete_host(index)) return;
                break;
            // serial
            case E_SPORT:
                v = c->port;
                if (pick_option("Port", port_names, SER_PORT_COUNT, &v)) {
                    c->port = v;
                    if (v == SER_UART_CH340)
                        ui_message("Built-in CH340",
                                   "The badge becomes a terminal for the computer on its USB-C side port (the badge's "
                                   "log output is off during the session). On the computer, open the port with DTR "
                                   "and RTS off: they are wired to the badge's reset and boot pins.");
                    if (v == SER_UART_TOP)
                        ui_message("Addon connector", "3.3 V logic only: never connect RS-232 (+/-12 V) or 5 V "
                                                      "signals directly. Connect GND, and cross TX and RX.");
                }
                break;
            case E_USBDEV: {
                EXT_RAM_BSS_ATTR static char lines[8][64];
                int         found = serial_usb_list(lines, 8);
                const char* opts[8];
                for (int i = 0; i < 8; i++) {
                    if (i >= found) snprintf(lines[i], sizeof(lines[i]), "%d: (not connected now)", i + 1);
                    opts[i] = lines[i];
                }
                v = c->usb_device;
                if (pick_option("USB serial adapter", opts, found > c->usb_device ? (found > 0 ? found : 1) : c->usb_device + 1, &v))
                    c->usb_device = v;
                break;
            }
            case E_DTR: c->dtr = !c->dtr; break;
            case E_RTS: c->rts = !c->rts; break;
            case E_TX: pick_pin("TX pin", &c->tx_pin, false); break;
            case E_RX: pick_pin("RX pin", &c->rx_pin, false); break;
            case E_RTSPIN: pick_pin("RTS pin", &c->rts_pin, true); break;
            case E_CTSPIN: pick_pin("CTS pin", &c->cts_pin, true); break;
            case E_INVTX: c->invert_tx = !c->invert_tx; break;
            case E_INVRX: c->invert_rx = !c->invert_rx; break;
            case E_BAUD: pick_baud(&c->baud); break;
            case E_DATA: {
                static const char* const opts[] = {"5", "6", "7", "8"};
                v = c->data_bits - 5;
                if (pick_option("Data bits", opts, 4, &v)) c->data_bits = v + 5;
                break;
            }
            case E_PARITY: pick_option("Parity", parity_names, 5, &c->parity); break;
            case E_STOP: pick_option("Stop bits", stop_names, 3, &c->stop_bits); break;
            case E_FLOW: pick_option("Flow control", flow_names, 3, &c->flow); break;
            case E_ENTER: pick_option("Enter sends", enter_names, 3, &c->enter); break;
            case E_RXNL: pick_option("Incoming line ends", rxnl_names, 3, &c->rx_newline); break;
            case E_BS: pick_option("Backspace sends", bs_names, 2, &c->backspace); break;
            case E_ECHO: c->local_echo = !c->local_echo; break;
            case E_HEX: c->hex = !c->hex; break;
            case E_DELAY: edit_int("Delay", "Milliseconds between characters sent (0: none):", &c->char_delay, 0, 1000); break;
        }
    }
}

// ---------- Tailscale ----------

// QR code of text, centred at the top y, at most area pixels wide; returns the bottom y (or y if it failed).
static int draw_qr(const char* text, int y, int area) {
    EXT_RAM_BSS_ATTR static uint8_t qr[qrcodegen_BUFFER_LEN_MAX], tmp[qrcodegen_BUFFER_LEN_MAX];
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
            snprintf(text, sizeof(text), "This " DEV_NAME " is on your tailnet: %s", tsnet_state_text());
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
                             "Scan the code with your phone (or open the link) and log in to add this " DEV_NAME " to your "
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
        EXT_RAM_BSS_ATTR static char names[64][64], details[64][40];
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
        host_t h;
        host_defaults(&h, HOST_SSH);
        h.via = HOST_VIA_TAILSCALE;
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
            {"Log out (forget this " DEV_NAME ")", NULL},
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
                if (ui_input("Device name", "Name of this " DEV_NAME " on the tailnet:", name, sizeof(name), false) &&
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
                if (ui_confirm("Log out", "Forget this " DEV_NAME "'s Tailscale keys? You will have to log in again "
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

// ---------- WireGuard ----------

static void wireguard_restart(void) {
    wgnet_save();
    if (!settings.wireguard) return;
    ui_busy("WireGuard", "Restarting...");
    wgnet_stop();
    wgnet_start();
}

// The badge's public key, with the [Peer] section for the server as text and QR code.
static void wireguard_show_key(void) {
    char pub[WG_KEY_LEN];
    if (!wgnet_public_key(wg_conf.private_key, pub)) {
        ui_message("WireGuard", "There is no private key yet: make a new key pair first.");
        return;
    }
    char addr[48];
    strlcpy(addr, wg_conf.address, sizeof(addr));
    addr[strcspn(addr, ",/ ")] = 0;
    char peer[160];
    snprintf(peer, sizeof(peer), "[Peer]\nPublicKey = %s\nAllowedIPs = %s/32\n", pub, addr[0] ? addr : "<" DEV_NAME " address>");
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    for (;;) {
        ui_frame("Badge public key", hints, NULL);
        const theme_t* t = ui_theme();
        int            y = UI_HEADER_H + 12;
        y = ui_wrap_text(16, y, GFX_W - 32, ui_small(),
                         "Add this peer to the WireGuard server (e.g. /etc/wireguard/wg0.conf), then reload it:",
                         RGB(t->fg)) + 8;
        y = ui_wrap_text(16, y, GFX_W - 32, ui_small(), peer, RGB(t->fg)) + 8;
        int area = GFX_H - UI_FOOTER_H - y - 8;
        draw_qr(peer, y, area < 400 ? area : 400);
        gfx_present();
        ukey_t k;
        if (ui_get_key(&k, 1000) && (ui_is_back(&k) || ui_is_enter(&k))) return;
    }
}

// A wg-quick .conf from SD_EXPORT_DIR on the SD card.
static void wireguard_import(void) {
    if (!sd_mount()) {
        ui_message("SD card", "No SD card found.");
        return;
    }
    EXT_RAM_BSS_ATTR static char names[16][64];
    ui_item_t   items[16];
    int         n = 0;
    DIR*        d = opendir(SD_EXPORT_DIR);
    if (d) {
        struct dirent* e;
        while ((e = readdir(d)) && n < 16) {
            size_t len = strlen(e->d_name);
            if (len > 5 && len < sizeof(names[0]) && !strcasecmp(e->d_name + len - 5, ".conf")) {
                strlcpy(names[n], e->d_name, sizeof(names[n]));
                items[n] = (ui_item_t){names[n], NULL};
                n++;
            }
        }
        closedir(d);
    }
    if (!n) {
        ui_message("Import", "No WireGuard config found. Put a client config (wg-quick format, a .conf file as your "
                             "router or VPN server exports it) in the folder " SD_EXPORT_DIR " on the SD card.");
        return;
    }
    int         sel      = 0;
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list("Import WireGuard config", items, n, &sel, hints, "Import", NULL) != 'E') return;
    char path[128], err[160];
    snprintf(path, sizeof(path), SD_EXPORT_DIR "/%s", names[sel]);
    wg_conf_t c;
    if (!wgnet_parse(path, &c, err, sizeof(err))) {
        ui_message("Import", err);
        return;
    }
    if (wg_conf.private_key[0] && !ui_confirm("Import", "Replace the current WireGuard settings?")) return;
    wg_conf = c;
    const char* missing = wgnet_incomplete(&wg_conf);
    if (missing) {
        snprintf(err, sizeof(err), "Imported, but incomplete: %s.", missing);
        ui_message("Import", err);
    }
    if (ui_confirm("Import", "The file holds the private key. Delete it from the SD card now that the " DEV_NAME " has it "
                             "(in its internal storage)?"))
        unlink(path);
    if (!settings.wireguard && !missing && ui_confirm("WireGuard", "Switch WireGuard on?")) {
        settings.wireguard = true;
        settings_save();
    }
    wireguard_restart();
}

// Text field of the config: edit, then save and restart the tunnel.
static void wireguard_edit(const char* title, const char* prompt, char* field, int len) {
    char buf[160];
    strlcpy(buf, field, sizeof(buf));
    if (!ui_input(title, prompt, buf, len < (int)sizeof(buf) ? len : (int)sizeof(buf), false) || !strcmp(buf, field)) return;
    strlcpy(field, buf, len);
    wireguard_restart();
}

static void screen_wireguard(void) {
    static int sel = 0;
    for (;;) {
        char pub[WG_KEY_LEN] = "", keep[16];
        if (!wgnet_public_key(wg_conf.private_key, pub)) strlcpy(pub, "(none)", sizeof(pub));
        else strcpy(pub + 12, "...");
        snprintf(keep, sizeof(keep), wg_conf.keepalive ? "%d s" : "off", wg_conf.keepalive);
        char peer[20];
        snprintf(peer, sizeof(peer), "%.12s%s", wg_conf.peer_public_key[0] ? wg_conf.peer_public_key : "(none)",
                 wg_conf.peer_public_key[0] ? "..." : "");
        ui_item_t items[] = {
            {"WireGuard", settings.wireguard ? "on" : "off"},
            {"Status", wgnet_state_text()},
            {"Import config from SD card", NULL},
            {"Badge public key", pub},
            {"New key pair for the " DEV_NAME, NULL},
            {"Badge address", wg_conf.address[0] ? wg_conf.address : "-"},
            {"Peer public key", peer},
            {"Endpoint", wg_conf.endpoint[0] ? wg_conf.endpoint : "-"},
            {"Allowed IPs", wg_conf.allowed_ips[0] ? wg_conf.allowed_ips : "-"},
            {"Preshared key", wg_conf.preshared_key[0] ? "set" : "none"},
            {"Keepalive", keep},
        };
        const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
        int r = ui_list("WireGuard", items, 11, &sel, hints, "Change", NULL);
        if (r != 'E') return;
        switch (sel) {
            case 0:
                if (!settings.wireguard && wgnet_incomplete(&wg_conf)) {
                    char text[128];
                    snprintf(text, sizeof(text), "Set WireGuard up first (%s): import a config from the SD card, or "
                                                 "fill in the fields below.", wgnet_incomplete(&wg_conf));
                    ui_message("WireGuard", text);
                    break;
                }
                settings.wireguard = !settings.wireguard;
                settings_save();
                if (settings.wireguard) {
                    wgnet_start();
                } else {
                    ui_busy("WireGuard", "Stopping...");
                    wgnet_stop();
                }
                break;
            case 1: break;
            case 2: wireguard_import(); break;
            case 3: wireguard_show_key(); break;
            case 4:
                if (wg_conf.private_key[0] &&
                    !ui_confirm("New key pair", "Replace the " DEV_NAME "'s WireGuard key? The server must then get the new "
                                                "public key."))
                    break;
                wgnet_generate_key();
                wireguard_restart();
                wireguard_show_key();
                break;
            case 5:
                wireguard_edit("Address", "This " DEV_NAME "'s address in the tunnel (e.g. 10.0.0.2/24):",
                               wg_conf.address, sizeof(wg_conf.address));
                break;
            case 6:
                wireguard_edit("Peer public key", "The server's public key (base64):", wg_conf.peer_public_key,
                               sizeof(wg_conf.peer_public_key));
                break;
            case 7:
                wireguard_edit("Endpoint", "Server address and port (e.g. vpn.example.org:51820):", wg_conf.endpoint,
                               sizeof(wg_conf.endpoint));
                break;
            case 8:
                wireguard_edit("Allowed IPs", "Ranges reached through the tunnel (e.g. 10.0.0.0/24, 192.168.1.0/24):",
                               wg_conf.allowed_ips, sizeof(wg_conf.allowed_ips));
                break;
            case 9:
                wireguard_edit("Preshared key", "Preshared key (base64, empty: none):", wg_conf.preshared_key,
                               sizeof(wg_conf.preshared_key));
                break;
            case 10: {
                char buf[8];
                snprintf(buf, sizeof(buf), "%d", wg_conf.keepalive);
                if (ui_input("Keepalive", "Seconds between keepalives (0: off):", buf, sizeof(buf), false) &&
                    atoi(buf) >= 0 && atoi(buf) <= 3600 && atoi(buf) != wg_conf.keepalive) {
                    wg_conf.keepalive = atoi(buf);
                    wireguard_restart();
                }
                break;
            }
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
    EXT_RAM_BSS_ATTR static char details[16][24];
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

static void pick_bell(void) {
    static int sel = 0;
    for (;;) {
        ui_item_t items[] = {{"Flash the screen", settings.bell & BELL_FLASH ? "on" : "off"},
                             {"Beep on the speaker", settings.bell & BELL_BEEP ? "on" : "off"},
                             {"Blink the keyboard light", settings.bell & BELL_KBD ? "on" : "off"},
                             {"Try it", NULL}};
        const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
        if (ui_list("Bell", items, 4, &sel, hints, "Change", NULL) != 'E') return;
        if (sel < 3) settings.bell ^= (1 << sel);
        else bell_ring(settings.bell);
    }
}

static void edit_snippet(int i, bool is_new) {
    snippet_t sn = is_new ? (snippet_t){"", ""} : snippets[i];
    if (!ui_input("Snippet", "Name:", sn.name, sizeof(sn.name), false) || !sn.name[0]) return;
    if (!ui_input("Snippet", "Text to send. \\n = Enter, \\t = Tab, \\e = Esc, \\xNN = a byte, \\\\ = \\:", sn.text,
                  sizeof(sn.text), false))
        return;
    if (is_new) {
        if (snippets_count >= MAX_SNIPPETS) return;
        snippets[snippets_count++] = sn;
    } else {
        snippets[i] = sn;
    }
    snippets_save();
}

void screen_snippets(void) {
    static int sel = 0;
    for (;;) {
        ui_item_t items[MAX_SNIPPETS];
        for (int i = 0; i < snippets_count; i++) items[i] = (ui_item_t){snippets[i].name, snippets[i].text};
        const char* hints[6] = {"Back", "New", "Up", "Delete", "Down", NULL};
        int r = ui_list("Snippets", items, snippets_count, &sel, hints, "Edit",
                        "No snippets.\n\nTriangle: add one. In a session, the triangle key sends one.");
        if (r == -1 || r == 0) return;
        if (r == 1) {
            if (snippets_count >= MAX_SNIPPETS) ui_message("Snippets", "The list is full.");
            else edit_snippet(snippets_count, true);
            continue;
        }
        if (!snippets_count) continue;
        if (r == 'E') edit_snippet(sel, false);
        if ((r == 2 && sel > 0) || (r == 4 && sel < snippets_count - 1)) {
            int       o = r == 2 ? sel - 1 : sel + 1;
            snippet_t t = snippets[o];
            snippets[o] = snippets[sel];
            snippets[sel] = t;
            sel           = o;
            snippets_save();
        }
        if (r == 3) {
            char text[96];
            snprintf(text, sizeof(text), "Delete the snippet '%s'?", snippets[sel].name);
            if (ui_confirm("Snippets", text)) {
                memmove(&snippets[sel], &snippets[sel + 1], (snippets_count - sel - 1) * sizeof(snippet_t));
                snippets_count--;
                snippets_save();
            }
        }
    }
}

void screen_settings(void) {
    static int sel = 0;
    static const int sb_opts[] = {0, 500, 1000, 2000, 5000};
    for (;;) {
        char      theme_l[48], font_l[48], bar_l[16], sb_l[16], ka_l[16], bell_l[48], snip_l[16];
        snprintf(theme_l, sizeof(theme_l), "%s", themes[settings.theme].name);
        snprintf(font_l, sizeof(font_l), "%s", fonts[settings.font]->name);
        snprintf(bar_l, sizeof(bar_l), "%s", settings.status_bar ? "on" : "off");
        snprintf(sb_l, sizeof(sb_l), "%d lines", settings.scrollback);
        snprintf(ka_l, sizeof(ka_l), settings.keepalive ? "every %d s" : "off", settings.keepalive);
        snprintf(bell_l, sizeof(bell_l), "%s%s%s%s", settings.bell & BELL_FLASH ? "flash " : "",
                 settings.bell & BELL_BEEP ? "beep " : "", settings.bell & BELL_KBD ? "keyboard light" : "",
                 settings.bell ? "" : "off");
        snprintf(snip_l, sizeof(snip_l), "%d", snippets_count);
        ui_item_t   items[] = {{"Theme", theme_l},   {"Terminal font", font_l}, {"Status bar", bar_l},
                               {"Scrollback", sb_l}, {"Tailscale", tsnet_state_text()},
                               {"WireGuard", wgnet_state_text()},
                               {"Rotate automatically", gfx_autorotate() ? "on" : "off"},
                               {"SSH keepalive", ka_l},
                               {"Reconnect automatically", settings.auto_reconnect ? "on" : "off"},
                               {"Bell", bell_l},
                               {"Snippets", snip_l}};
        const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};

        int r = -2;
        // the Tanmatsu's picture does not turn with it: no rotation line there
        if (CC_TANMATSU) memmove(&items[6], &items[7], 4 * sizeof(items[0]));
        r = ui_list("Settings", items, CC_TANMATSU ? 10 : 11, &sel, hints, "Change", NULL);
        if (r != 'E') {
            settings_save();
            return;
        }
        int item = CC_TANMATSU && sel >= 6 ? sel + 1 : sel;
        if (item == 0) pick_theme();
        if (item == 1) pick_font();
        if (item == 2) settings.status_bar = !settings.status_bar;
        if (item == 3) {
            EXT_RAM_BSS_ATTR static char labels[5][16];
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
        if (item == 4) screen_tailscale();
        if (item == 5) screen_wireguard();
        if (item == 6) gfx_set_autorotate(!gfx_autorotate());
        if (item == 7)
            edit_int("SSH keepalive", "Seconds between keepalives (keeps NAT and firewalls open, notices dead "
                                      "connections; 0: off):",
                     &settings.keepalive, 0, 3600);
        if (item == 8) settings.auto_reconnect = !settings.auto_reconnect;
        if (item == 9) pick_bell();
        if (item == 10) screen_snippets();
        settings_save();
    }
}

// ---------- quick connect ----------

static void run_sessions(session_t* s) {
    while (s) s = session_run(s);
}

static void connect_host(const host_t* h) {
    session_t* s = session_open(h);
    if (s) run_sessions(s);
}

static void quick_connect(void) {
    static char target[96] = "";
    if (!ui_input("Quick connect", "user@host[:port]", target, sizeof(target), false) || !target[0]) return;
    host_t h;
    host_defaults(&h, HOST_SSH);
    char tmp[96];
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
    session_t* s = session_open(&h);
    if (!s) return;
    run_sessions(s);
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

// An OpenSSH config (a file called "config" or "*.config"/"ssh_config") from SD_EXPORT_DIR.
static void import_ssh_config(void) {
    if (!sd_mount()) {
        ui_message("Import", "No SD card found.");
        return;
    }
    EXT_RAM_BSS_ATTR static char names[16][64];
    ui_item_t   items[16];
    int         n = 0;
    DIR*        d = opendir(SD_EXPORT_DIR);
    struct dirent* e;
    while (d && (e = readdir(d)) && n < 16) {
        size_t len = strlen(e->d_name);
        if (!strcasecmp(e->d_name, "config") || !strcasecmp(e->d_name, "ssh_config") ||
            (len > 7 && !strcasecmp(e->d_name + len - 7, ".config"))) {
            strlcpy(names[n], e->d_name, sizeof(names[n]));
            items[n] = (ui_item_t){names[n], NULL};
            n++;
        }
    }
    if (d) closedir(d);
    if (!n) {
        ui_message("Import", "Copy your ~/.ssh/config to the folder " SD_EXPORT_DIR " on the SD card (named "
                             "'config'), then try again. Keys: copy them there too and import them in Keys.");
        return;
    }
    int         sel      = 0;
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
    if (ui_list("Import SSH config", items, n, &sel, hints, "Import", NULL) != 'E') return;
    char path[128], report[400];
    snprintf(path, sizeof(path), SD_EXPORT_DIR "/%s", names[sel]);
    ssh_config_import(path, report, sizeof(report));
    ui_message("Import", report);
}

static void new_entry(void) {
    static int  sel      = 0;
    ui_item_t   items[]  = {{"SSH host", NULL},
                            {"Serial port", "USB adapter, addon connector, built-in CH340"},
                            {"Import ~/.ssh/config from SD card", NULL}};
    const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
#if !CONFIG_BSP_TARGET_WHY2025
    items[1] = items[2];  // serial ports: WHY2025 badge only (serial.c)
    const int count = 2;
#else
    const int count = 3;
#endif
    if (ui_list("New", items, count, &sel, hints, "Choose", NULL) != 'E') return;
#if !CONFIG_BSP_TARGET_WHY2025
    if (sel == 1) sel = 2;
#endif
    if (sel == 0) edit_host(hosts_count, true, NULL);
    if (sel == 1) {
        host_t h;
        host_defaults(&h, HOST_SERIAL);
        strlcpy(h.name, "Serial", sizeof(h.name));
        edit_host(hosts_count, true, &h);
    }
    if (sel == 2) import_ssh_config();
}

// ---------- host list (main screen) ----------

static void quit(void) {
    int n = sessions_count();
    if (n) {
        char text[96];
        snprintf(text, sizeof(text), "Close the %d open session%s and go back to the launcher?", n, n == 1 ? "" : "s");
        if (!ui_confirm("Quit", text)) return;
        ui_busy("Quit", "Closing the sessions...");
        sessions_close_all();
    } else if (!ui_confirm("Quit", "Back to the launcher?")) {
        return;
    }
    bsp_device_restart_to_launcher();
}

void screen_hosts(void) {
    static int sel = 0;
    for (;;) {
        ui_item_t   items[MAX_HOSTS + MAX_SESSIONS];
        EXT_RAM_BSS_ATTR static char details[MAX_HOSTS + MAX_SESSIONS][112];
        EXT_RAM_BSS_ATTR static char snames[MAX_SESSIONS][NAME_LEN + 4];
        int         ns = sessions_count(), n = 0;
        for (int i = 0; i < ns; i++) {
            session_t* s = sessions_get(i);
            snprintf(snames[i], sizeof(snames[i]), "> %s", s->h.name);
            snprintf(details[n], sizeof(details[n]), "session: %s",
                     s->ended ? (s->lost ? "dropped" : "ended") : s->bell ? "bell" : s->unseen ? "new output" : "open");
            items[n] = (ui_item_t){snames[i], details[n]};
            n++;
        }
        for (int i = 0; i < hosts_count; i++) {
            const host_t* h = &hosts[i];
            if (h->type == HOST_SERIAL) {
                static const char* kind[] = {"UART top", "CH340", "USB serial"};
                snprintf(details[n], sizeof(details[n]), "%s %d", kind[h->ser.port], h->ser.baud);
            } else if (h->port != 22) {
                snprintf(details[n], sizeof(details[n]), "%s@%s:%d", h->user, h->host, h->port);
            } else {
                snprintf(details[n], sizeof(details[n]), "%s@%s", h->user, h->host);
            }
            items[n] = (ui_item_t){h->name, details[n]};
            n++;
        }
        const char* hints[6] = {"Quit", "New", "Edit", "Keys", "Settings", "Quick"};
        int r = ui_list("SSH Terminal", items, n, &sel, hints, "Connect",
                        "No hosts yet.\n\nTriangle: add a host or serial port\nDiamond: quick connect\nCircle: manage "
                        "SSH keys\nCloud: settings");
        bool on_session = sel < ns;
        int  hi         = sel - ns;
        switch (r) {
            case 'E':
                if (on_session) run_sessions(sessions_get(sel));
                else if (hi >= 0 && hi < hosts_count) connect_host(&hosts[hi]);
                break;
            case 0:
            case -1: quit(); break;
            case 1: new_entry(); break;
            case 2:
                if (!on_session && hi >= 0 && hi < hosts_count) edit_host(hi, false, NULL);
                break;
            case 3: screen_keys(); break;
            case 4: screen_settings(); break;
            case 5: quick_connect(); break;
        }
    }
}
