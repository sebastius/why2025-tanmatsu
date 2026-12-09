#pragma once
// AppFS (badgeteam/appfs) of the other badge, edited here: the same steps as docs/js/appfs.js.
//
// The first 64 KB sector holds two copies of the metadata (32 KB each: a 128-byte header with magic,
// serial and CRC32, then 255 page descriptors of 128 bytes). The copy with a valid CRC and the highest
// serial counts. Page n is the 64 KB sector n + 1. Writing the new metadata into the other copy commits.
#include <stdbool.h>
#include <stdint.h>

#define APPFS_SECTOR    (64 * 1024)
#define APPFS_PAGES     255
#define APPFS_META_SIZE (128 * (APPFS_PAGES + 1))

typedef struct {
    uint8_t  raw[APPFS_META_SIZE];
    int      index;  // the copy it came from
    uint32_t serial;
} appfs_meta_t;

typedef struct {
    char     slug[49];
    char     title[65];
    uint32_t size;
    uint16_t version;
    int      first;
} appfs_app_t;

// One flash write, relative to the start of the partition.
typedef struct {
    uint32_t       offset;
    const uint8_t* data;
    uint32_t       size;
} appfs_write_t;

void     appfs_read_meta(appfs_meta_t* m, const uint8_t* sector0, uint32_t partition_size);
int      appfs_list(const appfs_meta_t* m, appfs_app_t* out, int max);
uint32_t appfs_free_bytes(const appfs_meta_t* m);
// Put an app into m (replacing one with the same slug); its data writes go into w (returns how many, -1 = no room).
int appfs_add(appfs_meta_t* m, const char* slug, const char* title, uint16_t version, const uint8_t* data, uint32_t size,
              appfs_write_t* w, int max_w);
// The commit: the new metadata (in buf, APPFS_META_SIZE bytes) and its offset.
uint32_t appfs_commit(const appfs_meta_t* m, uint8_t* buf);
