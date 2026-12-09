#include "appfs.h"
#include <string.h>
#include "esp_attr.h"
#include "esp_rom_crc.h"

#define DESC     128
#define MAGIC    "AppFsDsc"
#define USE_DATA 0x00
#define USE_FREE 0xff
#define ILLEGAL  0x55

static uint32_t crc32(const uint8_t* d, uint32_t n) { return esp_rom_crc32_le(0, d, n); }

static uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void     wr32(uint8_t* p, uint32_t v) {
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static uint8_t* desc(appfs_meta_t* m, int p) { return m->raw + DESC + p * DESC; }
static const uint8_t* cdesc(const appfs_meta_t* m, int p) { return m->raw + DESC + p * DESC; }

static bool parse_copy(const uint8_t* sector0, int index, uint32_t* serial) {
    EXT_RAM_BSS_ATTR static uint8_t check[APPFS_META_SIZE];  // PSRAM: internal RAM is short
    const uint8_t* raw = sector0 + index * APPFS_META_SIZE;
    if (memcmp(raw, MAGIC, 8)) return false;
    memcpy(check, raw, APPFS_META_SIZE);
    memset(check + 12, 0, 4);
    if (crc32(check, APPFS_META_SIZE) != rd32(raw + 12)) return false;
    *serial = rd32(raw + 8);
    return true;
}

void appfs_read_meta(appfs_meta_t* m, const uint8_t* sector0, uint32_t partition_size) {
    uint32_t s0, s1;
    bool     v0 = parse_copy(sector0, 0, &s0), v1 = parse_copy(sector0, 1, &s1);
    if (v0 || v1) {
        int i     = v0 && (!v1 || s0 >= s1) ? 0 : 1;
        m->index  = i;
        m->serial = i ? s1 : s0;
        memcpy(m->raw, sector0 + i * APPFS_META_SIZE, APPFS_META_SIZE);
        return;
    }
    // an empty AppFS: the commit goes to copy 0 with serial 0
    memset(m->raw, 0xff, APPFS_META_SIZE);
    memcpy(m->raw, MAGIC, 8);
    for (int p = partition_size / APPFS_SECTOR - 1; p < APPFS_PAGES; p++) desc(m, p)[117] = ILLEGAL;
    m->index  = 1;
    m->serial = 0xffffffff;
}

static void text(const uint8_t* src, int max, char* dst) {
    int n = 0;
    while (n < max && src[n] && src[n] != 0xff) n++;
    memcpy(dst, src, n);
    dst[n] = 0;
}

int appfs_list(const appfs_meta_t* m, appfs_app_t* out, int max) {
    int n = 0;
    for (int p = 0; p < APPFS_PAGES && n < max; p++) {
        const uint8_t* d = cdesc(m, p);
        if (d[117] != USE_DATA || d[0] == 0xff) continue;  // free, or a continuation page
        appfs_app_t* a = &out[n++];
        text(d, 48, a->slug);
        text(d + 48, 64, a->title);
        a->size    = rd32(d + 112);
        a->version = d[118] | d[119] << 8;
        a->first   = p;
    }
    return n;
}

uint32_t appfs_free_bytes(const appfs_meta_t* m) {
    uint32_t n = 0;
    for (int p = 0; p < APPFS_PAGES; p++)
        if (cdesc(m, p)[117] == USE_FREE) n++;
    return n * APPFS_SECTOR;
}

static void free_chain(appfs_meta_t* m, int first) {
    int p = first;
    for (int n = 0; n < APPFS_PAGES; n++) {
        int next = desc(m, p)[116];
        memset(desc(m, p), 0xff, DESC);
        if (next == 0) break;
        p = next;
    }
}

static void put_text(uint8_t* dst, const char* s, int max) {
    memset(dst, 0, max);
    strncpy((char*)dst, s, max - 1);
}

int appfs_add(appfs_meta_t* m, const char* slug, const char* title, uint16_t version, const uint8_t* data, uint32_t size,
              appfs_write_t* w, int max_w) {
    int need = (size + APPFS_SECTOR - 1) / APPFS_SECTOR, n = 0;
    int pages[APPFS_PAGES];
    // free pages first: until the commit the old copy of this app stays intact; its pages only if needed
    for (int p = 0; p < APPFS_PAGES && n < need; p++)
        if (desc(m, p)[117] == USE_FREE) pages[n++] = p;
    EXT_RAM_BSS_ATTR static appfs_app_t apps[APPFS_PAGES];
    int         count = appfs_list(m, apps, APPFS_PAGES);
    for (int i = 0; i < count; i++)
        if (!strcmp(apps[i].slug, slug)) free_chain(m, apps[i].first);
    if (n < need) {
        for (int p = 0; p < APPFS_PAGES && n < need; p++) {
            if (desc(m, p)[117] != USE_FREE) continue;
            bool taken = false;
            for (int k = 0; k < n; k++) taken |= pages[k] == p;
            if (!taken) pages[n++] = p;
        }
        for (int i = 1; i < n; i++)  // sort
            for (int j = i; j > 0 && pages[j - 1] > pages[j]; j--) {
                int t        = pages[j];
                pages[j]     = pages[j - 1];
                pages[j - 1] = t;
            }
    }
    if (n < need) return -1;
    for (int i = 0; i < n; i++) {
        uint8_t* d = desc(m, pages[i]);
        memset(d, 0xff, DESC);
        if (i == 0) {
            put_text(d, slug, 48);
            put_text(d + 48, title, 64);
            wr32(d + 112, size);
            d[118] = version;
            d[119] = version >> 8;
        }  // continuation pages keep name, title, size and version at 0xFF, as appfs.c writes them
        d[116] = i + 1 < n ? pages[i + 1] : 0;
        d[117] = USE_DATA;
    }
    int nw = 0;
    for (int i = 0; i < n;) {
        int j = i;
        while (j + 1 < n && pages[j + 1] == pages[j] + 1) j++;
        uint32_t start = i * APPFS_SECTOR, end = (j + 1) * APPFS_SECTOR;
        if (end > size) end = size;
        if (nw >= max_w) return -1;
        w[nw++] = (appfs_write_t){.offset = (pages[i] + 1) * APPFS_SECTOR, .data = data + start, .size = end - start};
        i       = j + 1;
    }
    return nw;
}

uint32_t appfs_commit(const appfs_meta_t* m, uint8_t* buf) {
    int index = (m->index + 1) % 2;
    memcpy(buf, m->raw, APPFS_META_SIZE);
    wr32(buf + 8, m->serial + 1);
    wr32(buf + 12, 0);
    wr32(buf + 12, crc32(buf, APPFS_META_SIZE));
    return index * APPFS_META_SIZE;
}
