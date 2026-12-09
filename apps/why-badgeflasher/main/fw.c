#include "fw.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "cJSON.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_rom_md5.h"

static const char* TAG = "fw";
EXT_RAM_BSS_ATTR fw_manifest_t fw;  // PSRAM: internal RAM is short

#define MANIFEST_PATH FW_DIR "/manifest.json"
#define FILES_DIR     FW_DIR "/files"

static void* pmalloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }

static void md5_hex(const uint8_t d[16], char out[33]) {
    for (int i = 0; i < 16; i++) sprintf(out + 2 * i, "%02x", d[i]);
}

void fw_md5_bytes(const char* hex, uint8_t out[16]) {
    for (int i = 0; i < 16; i++) {
        unsigned v = 0;
        sscanf(hex + 2 * i, "%2x", &v);
        out[i] = v;
    }
}

static void copy_str(cJSON* o, const char* key, char* dst, size_t len) {
    cJSON* v = cJSON_GetObjectItem(o, key);
    dst[0]   = 0;
    if (cJSON_IsString(v)) strlcpy(dst, v->valuestring, len);
}

static bool read_file_obj(cJSON* o, fw_file_t* f) {
    copy_str(o, "file", f->file, sizeof(f->file));
    copy_str(o, "md5", f->md5, sizeof(f->md5));
    cJSON* a   = cJSON_GetObjectItem(o, "address");
    cJSON* s   = cJSON_GetObjectItem(o, "size");
    f->address = cJSON_IsNumber(a) ? (uint32_t)a->valuedouble : 0;
    f->size    = cJSON_IsNumber(s) ? (uint32_t)s->valuedouble : 0;
    // only plain relative paths: the name goes into a URL
    if (!f->file[0] || strstr(f->file, "..") || f->file[0] == '/' || strlen(f->md5) != 32 || !f->size) return false;
    for (const char* c = f->md5; *c; c++)
        if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f'))) return false;
    return true;
}

static int read_parts(cJSON* parts, const char* group, fw_file_t* list) {
    cJSON* arr = cJSON_GetObjectItem(parts, group);
    int    n   = 0;
    cJSON* it;
    cJSON_ArrayForEach(it, arr) {
        if (n >= FW_MAX_PARTS) break;
        if (!read_file_obj(it, &list[n])) return -1;
        n++;
    }
    return n;
}

// Parse a manifest into m; false when it is not a usable one.
static bool parse(const char* text, fw_manifest_t* m) {
    memset(m, 0, sizeof(*m));
    cJSON* root = cJSON_Parse(text);
    if (!root) return false;
    bool ok = false;
    copy_str(root, "date", m->date, sizeof(m->date));
    copy_str(root, "launcher", m->launcher, sizeof(m->launcher));
    cJSON* parts = cJSON_GetObjectItem(root, "parts");
    cJSON* appfs = cJSON_GetObjectItem(root, "appfs");
    if (!parts || !appfs) goto out;
    m->n_p4     = read_parts(parts, "p4", m->p4);
    m->n_c6     = read_parts(parts, "c6", m->c6);
    m->n_bridge = read_parts(parts, "bridge", m->bridge);
    if (m->n_p4 <= 0 || m->n_c6 <= 0 || m->n_bridge <= 0) goto out;
    cJSON* aa        = cJSON_GetObjectItem(appfs, "address");
    cJSON* as        = cJSON_GetObjectItem(appfs, "size");
    m->appfs_address = cJSON_IsNumber(aa) ? (uint32_t)aa->valuedouble : 0;
    m->appfs_size    = cJSON_IsNumber(as) ? (uint32_t)as->valuedouble : 0;
    if (!m->appfs_address || !m->appfs_size) goto out;
    cJSON* it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(root, "apps")) {
        if (m->n_apps >= FW_MAX_APPS) break;
        fw_app_t* a = &m->apps[m->n_apps];
        copy_str(it, "slug", a->slug, sizeof(a->slug));
        copy_str(it, "title", a->title, sizeof(a->title));
        copy_str(it, "version", a->version, sizeof(a->version));
        copy_str(it, "description", a->description, sizeof(a->description));
        cJSON* r    = cJSON_GetObjectItem(it, "revision");
        a->revision = cJSON_IsNumber(r) ? r->valueint : 1;
        if (!a->slug[0] || !read_file_obj(it, &a->bin)) continue;
        m->n_apps++;
    }
    m->valid = true;
    ok       = true;
out:
    cJSON_Delete(root);
    return ok;
}

static char* slurp(const char* path, size_t* len) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* buf = n > 0 && n < (1 << 20) ? pmalloc(n + 1) : NULL;
    if (buf && fread(buf, 1, n, f) == (size_t)n) {
        buf[n] = 0;
        if (len) *len = n;
    } else {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    return buf;
}

bool fw_load_local(void) {
    char* text = slurp(MANIFEST_PATH, NULL);
    if (!text) return false;
    bool ok = parse(text, &fw);
    free(text);
    return ok;
}

static void ensure_dirs(void) {
    // only new folders of our own on the SD card
    mkdir(FW_DIR, 0777);
    mkdir(FILES_DIR, 0777);
}

// GET a URL into memory (at most max bytes).
static char* http_get(const char* url, size_t max, size_t* out_len, char* err, size_t err_len) {
    esp_http_client_config_t cfg = {
        .url               = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = 20000,
        .buffer_size       = 4096,
        .user_agent        = "why2025-badge-flasher",
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        snprintf(err, err_len, "out of memory");
        return NULL;
    }
    esp_http_client_set_header(c, "Cache-Control", "no-cache");
    char*     buf = NULL;
    esp_err_t e   = esp_http_client_open(c, 0);
    if (e != ESP_OK) {
        snprintf(err, err_len, "no connection (%s)", esp_err_to_name(e));
        goto done;
    }
    esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        snprintf(err, err_len, "HTTP %d", status);
        goto done;
    }
    buf        = pmalloc(max + 1);
    size_t len = 0;
    while (buf) {
        int n = esp_http_client_read(c, buf + len, max - len);
        if (n < 0) {
            snprintf(err, err_len, "download broke off");
            free(buf);
            buf = NULL;
            break;
        }
        if (n == 0) break;
        len += n;
        if (len >= max) {
            snprintf(err, err_len, "too big");
            free(buf);
            buf = NULL;
            break;
        }
    }
    if (buf) {
        buf[len] = 0;
        *out_len = len;
    }
done:
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return buf;
}

int fw_fetch_manifest(char* err, size_t err_len) {
    size_t len  = 0;
    char*  text = http_get(FW_BASE "manifest.json", 256 * 1024, &len, err, err_len);
    if (!text) return -1;
    EXT_RAM_BSS_ATTR static fw_manifest_t fresh;
    if (!parse(text, &fresh)) {
        snprintf(err, err_len, "the firmware list does not read");
        free(text);
        return -1;
    }
    size_t old_len = 0;
    char*  old     = slurp(MANIFEST_PATH, &old_len);
    bool   same    = old && old_len == len && !memcmp(old, text, len) && fw.valid;
    free(old);
    if (same) {
        free(text);
        return 0;
    }
    ensure_dirs();
    FILE* f  = fopen(FW_DIR "/manifest.tmp", "wb");
    bool  ok = f && fwrite(text, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = false;
    free(text);
    if (!ok) {
        snprintf(err, err_len, "could not save to the SD card");
        unlink(FW_DIR "/manifest.tmp");
        return -1;
    }
    unlink(MANIFEST_PATH);
    rename(FW_DIR "/manifest.tmp", MANIFEST_PATH);
    fw = fresh;
    ESP_LOGI(TAG, "new firmware list of %s (launcher %s)", fw.date, fw.launcher);
    return 1;
}

void fw_path(const fw_file_t* f, char* path, size_t len) { snprintf(path, len, FILES_DIR "/%s.bin", f->md5); }

bool fw_present(const fw_file_t* f) {
    char        path[96];
    struct stat st;
    fw_path(f, path, sizeof(path));
    return stat(path, &st) == 0 && st.st_size == f->size;
}

// Every file of the manifest once (the same file can be listed twice, e.g. ota_data_initial.bin).
static int all_files(const fw_file_t** out, int max) {
    int n = 0;
#define ADD(fp)                                                                     \
    do {                                                                            \
        bool dup = false;                                                           \
        for (int k = 0; k < n; k++) dup |= !strcmp(out[k]->md5, (fp)->md5);         \
        if (!dup && n < max) out[n++] = (fp);                                       \
    } while (0)
    for (int i = 0; i < fw.n_p4; i++) ADD(&fw.p4[i]);
    for (int i = 0; i < fw.n_c6; i++) ADD(&fw.c6[i]);
    for (int i = 0; i < fw.n_bridge; i++) ADD(&fw.bridge[i]);
    for (int i = 0; i < fw.n_apps; i++) ADD(&fw.apps[i].bin);
#undef ADD
    return n;
}

int fw_missing(uint32_t* bytes) {
    const fw_file_t* files[64];
    int              n = all_files(files, 64), missing = 0;
    uint32_t         total = 0;
    for (int i = 0; i < n; i++)
        if (!fw_present(files[i])) {
            missing++;
            total += files[i]->size;
        }
    if (bytes) *bytes = total;
    return missing;
}

static bool download_one(const fw_file_t* f, uint32_t* done, uint32_t total,
                         bool (*progress)(uint32_t, uint32_t, const char*), char* err, size_t err_len) {
    char url[160], tmp[96], path[96];
    snprintf(url, sizeof(url), FW_BASE "%s", f->file);
    fw_path(f, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), FILES_DIR "/%s.tmp", f->md5);
    esp_http_client_config_t cfg = {
        .url               = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = 20000,
        .buffer_size       = 8192,
        .user_agent        = "why2025-badge-flasher",
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        snprintf(err, err_len, "out of memory");
        return false;
    }
    bool      ok   = false;
    FILE*     out  = NULL;
    uint8_t*  buf  = NULL;
    uint32_t  got  = 0;
    esp_err_t e    = esp_http_client_open(c, 0);
    if (e != ESP_OK) {
        snprintf(err, err_len, "%s: no connection (%s)", f->file, esp_err_to_name(e));
        goto done;
    }
    esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        snprintf(err, err_len, "%s: HTTP %d", f->file, status);
        goto done;
    }
    out = fopen(tmp, "wb");
    buf = malloc(16384);
    if (!out || !buf) {
        snprintf(err, err_len, "could not write to the SD card");
        goto done;
    }
    md5_context_t md5;
    esp_rom_md5_init(&md5);
    for (;;) {
        int n = esp_http_client_read(c, (char*)buf, 16384);
        if (n < 0) {
            snprintf(err, err_len, "%s: download broke off", f->file);
            goto done;
        }
        if (n == 0) break;
        esp_rom_md5_update(&md5, buf, n);
        if (fwrite(buf, 1, n, out) != (size_t)n) {
            snprintf(err, err_len, "the SD card is full or broken");
            goto done;
        }
        got += n;
        *done += n;
        if (progress && !progress(*done, total, f->file)) {
            snprintf(err, err_len, "stopped");
            goto done;
        }
    }
    uint8_t digest[16];
    char    hex[33];
    esp_rom_md5_final(digest, &md5);
    md5_hex(digest, hex);
    if (got != f->size || strcmp(hex, f->md5)) {
        snprintf(err, err_len, "%s arrived damaged (MD5 does not match)", f->file);
        goto done;
    }
    ok = true;
done:
    if (out && fclose(out) != 0) ok = false;
    free(buf);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (ok) {
        unlink(path);
        ok = rename(tmp, path) == 0;
        if (!ok) snprintf(err, err_len, "could not save %s", f->file);
    }
    if (!ok) {
        unlink(tmp);
        *done -= got;
    }
    return ok;
}

bool fw_download(bool (*progress)(uint32_t done, uint32_t total, const char* name), char* err, size_t err_len) {
    ensure_dirs();
    const fw_file_t* files[64];
    int              n     = all_files(files, 64);
    uint32_t         total = 0, done = 0;
    fw_missing(&total);
    for (int i = 0; i < n; i++) {
        if (fw_present(files[i])) continue;
        bool ok = false;
        for (int attempt = 0; attempt < 3 && !ok; attempt++) {
            ok = download_one(files[i], &done, total, progress, err, err_len);
            if (!ok && !strcmp(err, "stopped")) return false;
        }
        if (!ok) return false;
    }
    fw_cleanup();
    return true;
}

const fw_file_t* fw_part(const fw_file_t* list, int n, const char* name) {
    for (int i = 0; i < n; i++) {
        const char* slash = strrchr(list[i].file, '/');
        if (!strcmp(slash ? slash + 1 : list[i].file, name)) return &list[i];
    }
    return NULL;
}

uint8_t* fw_read(const fw_file_t* f, char* err, size_t err_len) {
    char path[96];
    fw_path(f, path, sizeof(path));
    FILE* in = fopen(path, "rb");
    if (!in) {
        snprintf(err, err_len, "%s is not on the SD card: download the firmware first", f->file);
        return NULL;
    }
    uint8_t* data = pmalloc(f->size);
    bool     ok   = data && fread(data, 1, f->size, in) == f->size;
    fclose(in);
    if (ok) {
        md5_context_t md5;
        uint8_t       digest[16];
        char          hex[33];
        esp_rom_md5_init(&md5);
        esp_rom_md5_update(&md5, data, f->size);
        esp_rom_md5_final(digest, &md5);
        md5_hex(digest, hex);
        if (strcmp(hex, f->md5)) {
            snprintf(err, err_len, "%s on the SD card is damaged: it is downloaded again next time", f->file);
            unlink(path);
            ok = false;
        }
    } else {
        snprintf(err, err_len, data ? "could not read %s" : "out of memory for %s", f->file);
    }
    if (!ok) {
        free(data);
        return NULL;
    }
    return data;
}

void fw_cleanup(void) {
    if (!fw.valid) return;
    const fw_file_t* files[64];
    int              n = all_files(files, 64);
    DIR*             d = opendir(FILES_DIR);
    if (!d) return;
    struct dirent* e;
    char           doomed[16][48];
    int            nd = 0;
    while ((e = readdir(d)) && nd < 16) {
        bool keep = false;
        for (int i = 0; i < n && !keep; i++) keep = !strncmp(e->d_name, files[i]->md5, 32) && !strcmp(e->d_name + 32, ".bin");
        // only our own files: <32 hex>.bin or .tmp
        if (!keep && strlen(e->d_name) == 36) strlcpy(doomed[nd++], e->d_name, sizeof(doomed[0]));
    }
    closedir(d);
    for (int i = 0; i < nd; i++) {
        char path[96];
        snprintf(path, sizeof(path), FILES_DIR "/%s", doomed[i]);
        unlink(path);
    }
}
