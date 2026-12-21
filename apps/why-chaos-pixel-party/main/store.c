// Settings (NVS) and artwork files (/int, the launcher's internal FAT partition "locfd").
// Files are written to <name>.tmp and then renamed, so a power cut never leaves half a canvas.
#include "store.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bsp/storage.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"

static const char* TAG = "cpc-store";
static bool        mounted;

void settings_defaults(settings_t* s) {
    memset(s, 0, sizeof(*s));
    strcpy(s->venue_id, "home");
    strcpy(s->passphrase, "cpc-home-test");
    strcpy(s->zone, "D2");
    s->select_mode = CPC_SELECT_AUTO;
}

void settings_load(settings_t* s) {
    settings_defaults(s);
    nvs_handle_t h;
    if (nvs_open("cpc", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(*s);
    settings_t t;
    // stored as one blob with a version byte in front
    uint8_t buf[1 + sizeof(settings_t)];
    len = sizeof(buf);
    if (nvs_get_blob(h, "settings", buf, &len) == ESP_OK && len == sizeof(buf) && buf[0] == 1) {
        memcpy(&t, buf + 1, sizeof(t));
        t.venue_id[sizeof(t.venue_id) - 1]     = 0;
        t.passphrase[sizeof(t.passphrase) - 1] = 0;
        t.zone[sizeof(t.zone) - 1]             = 0;
        t.nickname[sizeof(t.nickname) - 1]     = 0;
        if (t.recent_count > RECENT_CUSTOM) t.recent_count = RECENT_CUSTOM;
        if (t.select_mode > CPC_SELECT_PREFERRED) t.select_mode = CPC_SELECT_AUTO;
        *s = t;
    }
    nvs_close(h);
}

void settings_save(const settings_t* s) {
    nvs_handle_t h;
    if (nvs_open("cpc", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "NVS not available: settings not saved");
        return;
    }
    uint8_t buf[1 + sizeof(settings_t)];
    buf[0] = 1;
    memcpy(buf + 1, s, sizeof(*s));
    nvs_set_blob(h, "settings", buf, sizeof(buf));
    nvs_commit(h);
    nvs_close(h);
}

uint32_t store_device_id(void) {
    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    uint32_t id = ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) | ((uint32_t)mac[4] << 8) | mac[5];
    return id ? id : 1;
}

bool store_mount(void) {
    if (mounted) return true;
    esp_err_t res = bsp_storage_mount(BSP_STORAGE_TYPE_INTERNAL, "/int");
    struct stat st;
    mounted = (res == ESP_OK || stat("/int", &st) == 0);
    if (mounted) mkdir("/int/cpc", 0777);
    else ESP_LOGW(TAG, "internal storage not mounted (%s): artwork is kept in memory only", esp_err_to_name(res));
    return mounted;
}

static void path(char* out, size_t n, uint32_t venue, const char* zone, const char* ext) {
    char z[CPC_ZONE_LEN + 1] = {0};
    for (int i = 0; i < CPC_ZONE_LEN && zone[i]; i++) {
        char c = zone[i];
        z[i]   = ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) ? c : '_';
    }
    snprintf(out, n, "/int/cpc/%08lx_%s.%s", (unsigned long)venue, z, ext);
}

static bool write_atomic(const char* final, const void* data, size_t len) {
    char tmp[80];
    snprintf(tmp, sizeof(tmp), "%s.tmp", final);
    FILE* f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, len, f) == len;
    ok      = (fflush(f) == 0) && ok;
    fsync(fileno(f));
    fclose(f);
    if (!ok) {
        unlink(tmp);
        return false;
    }
    unlink(final);  // FAT: rename does not replace
    return rename(tmp, final) == 0;
}

static size_t read_all(const char* p, uint8_t* buf, size_t cap) {
    FILE* f = fopen(p, "rb");
    if (!f) return 0;
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    return n;
}

bool store_load_zone(uint32_t venue, const char* zone, cpc_authority_t* out) {
    if (!mounted) return false;
    static uint8_t buf[16 * 1024];
    char           p[64];
    path(p, sizeof(p), venue, zone, "bin");
    size_t n = read_all(p, buf, sizeof(buf));
    if (!n) {  // a .tmp left by a power cut during rename is complete: try it
        char t[80];
        snprintf(t, sizeof(t), "%s.tmp", p);
        n = read_all(t, buf, sizeof(buf));
    }
    bool ok = n && cpc_authority_load(out, buf, n);
    if (n && !ok) {
        // never silently drop artwork: keep the unreadable file aside
        char bad[80];
        snprintf(bad, sizeof(bad), "%s.bad", p);
        rename(p, bad);
        ESP_LOGW(TAG, "%s unreadable, kept as %s", p, bad);
    }
    return ok;
}

bool store_save_zone(uint32_t venue, const char* zone, const uint8_t* blob, size_t len) {
    if (!mounted) return false;
    char p[64];
    path(p, sizeof(p), venue, zone, "bin");
    bool ok = write_atomic(p, blob, len);
    if (!ok) ESP_LOGW(TAG, "saving %s failed (errno %d)", p, errno);
    return ok;
}

void store_append_log(uint32_t venue, const char* zone, const cpc_event_t* ev, int n) {
    if (!mounted) return;
    char p[64];
    path(p, sizeof(p), venue, zone, "log");
    FILE* f = fopen(p, "ab");
    if (!f) return;
    for (int i = 0; i < n; i++) {
        uint8_t w[CPC_EVENT_WIRE_SIZE];
        cpc_event_encode(&ev[i], w);  // with the beacon's sequence number
        fwrite(w, 1, sizeof(w), f);
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

int store_replay_log(uint32_t venue, const char* zone, cpc_authority_t* a) {
    if (!mounted) return 0;
    char p[64];
    path(p, sizeof(p), venue, zone, "log");
    FILE* f = fopen(p, "rb");
    if (!f) return 0;
    uint8_t     w[CPC_EVENT_WIRE_SIZE];
    cpc_event_t e;
    int         n = 0;
    while (fread(w, 1, sizeof(w), f) == sizeof(w))  // a torn last record is simply not read
        if (cpc_event_decode(w, sizeof(w), &e) && cpc_authority_replay(a, &e)) n++;
    fclose(f);
    return n;
}

void store_clear_log(uint32_t venue, const char* zone) {
    if (!mounted) return;
    char p[64];
    path(p, sizeof(p), venue, zone, "log");
    unlink(p);
}

bool store_load_view(uint32_t venue, const char* zone, cpc_canvas_t* out, uint32_t* last_seq) {
    if (!mounted) return false;
    char p[64];
    path(p, sizeof(p), venue, zone, "view");
    static uint8_t buf[8 + CPC_MAX_W * CPC_MAX_H * 3];
    size_t         n = read_all(p, buf, sizeof(buf));
    if (n < 8) return false;
    uint16_t w = cpc_get16(buf), h = cpc_get16(buf + 2);
    if (w != ZONE_W || h != ZONE_H || n != 8 + (size_t)w * h * 3) return false;
    out->w = w;
    out->h = h;
    memcpy(out->px, buf + 8, (size_t)w * h * 3);
    *last_seq = cpc_get32(buf + 4);
    return true;
}

void store_save_view(uint32_t venue, const char* zone, const cpc_canvas_t* c, uint32_t last_seq) {
    if (!mounted) return;
    char p[64];
    path(p, sizeof(p), venue, zone, "view");
    static uint8_t buf[8 + CPC_MAX_W * CPC_MAX_H * 3];
    cpc_put16(buf, c->w);
    cpc_put16(buf + 2, c->h);
    cpc_put32(buf + 4, last_seq);
    memcpy(buf + 8, c->px, cpc_canvas_bytes(c));
    write_atomic(p, buf, 8 + cpc_canvas_bytes(c));
}

// ---------------------------------------------------------------- Bluetooth start trace
#define BT_TRACE "/int/cpc/bt_trace.txt"

void store_bt_trace(const char* line) {
    if (!mounted) return;
    FILE* f = fopen(BT_TRACE, "w");
    if (!f) return;
    fputs(line, f);
    fflush(f);
    fsync(fileno(f));  // must survive the crash it is meant to explain
    fclose(f);
}

bool store_bt_trace_read(char* out, size_t n) {
    out[0] = 0;
    if (!mounted || n == 0) return false;
    FILE* f = fopen(BT_TRACE, "r");
    if (!f) return false;
    size_t k = fread(out, 1, n - 1, f);
    fclose(f);
    out[k] = 0;
    return k > 0;
}

// ---------------------------------------------------------------- export of the saved drawing to the SD card
export_result_t store_export_snapshot(uint32_t venue, const char* zone, char* out_path, size_t n) {
    static uint8_t buf[27 + CPC_RECENT_IDS * 12 + CPC_MAX_W * CPC_MAX_H * 3 + 4];
    char           src[64];
    out_path[0] = 0;
    if (!mounted) return EXPORT_NO_SAVED;
    path(src, sizeof(src), venue, zone, "bin");
    size_t len = read_all(src, buf, sizeof(buf));
    if (len == 0) return EXPORT_NO_SAVED;
    if (len < 31 || memcmp(buf, "CPCZ", 4) != 0 || cpc_crc32(buf, len - 4) != cpc_get32(buf + len - 4)) return EXPORT_DAMAGED;
    struct stat st;
    if (stat("/sd", &st) != 0 || !S_ISDIR(st.st_mode)) {
        // mount only; bsp_storage_mount never formats (format_if_mount_failed = false)
        if (bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd") != ESP_OK) return EXPORT_NO_SD;
    }
    mkdir("/sd/cpc", 0777);
    char name[64];
    path(name, sizeof(name), venue, zone, "cpcz");  // /int/cpc/<venue>_<zone>.cpcz
    snprintf(out_path, n, "/sd/cpc/%s", strrchr(name, '/') + 1);
    return write_atomic(out_path, buf, len) ? EXPORT_OK : EXPORT_WRITE_FAILED;
}
