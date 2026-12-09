#pragma once
// The firmware of the web flasher (manifest.json and its files), kept on the SD card in /sd/badgeflasher.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FW_BASE "https://sebastius.github.io/why2025-tanmatsu/firmware/"
#define FW_DIR  "/sd/badgeflasher"

typedef struct {
    char     file[64];  // path below FW_BASE, e.g. p4/launcher.bin
    uint32_t address;
    uint32_t size;
    char     md5[33];  // hex
} fw_file_t;

typedef struct {
    char      slug[48];
    char      title[64];
    char      version[16];
    int       revision;
    char      description[200];
    fw_file_t bin;  // address unused
} fw_app_t;

#define FW_MAX_PARTS 8
#define FW_MAX_APPS  24

typedef struct {
    bool      valid;
    char      date[16];
    char      launcher[16];
    fw_file_t p4[FW_MAX_PARTS], c6[FW_MAX_PARTS], bridge[FW_MAX_PARTS];
    int       n_p4, n_c6, n_bridge;
    uint32_t  appfs_address, appfs_size;
    fw_app_t  apps[FW_MAX_APPS];
    int       n_apps;
} fw_manifest_t;

extern fw_manifest_t fw;

// Read the saved manifest (false: none, or unreadable).
bool fw_load_local(void);
// Download the manifest: 1 = a newer one (saved and loaded), 0 = the same, -1 = failed (err set).
int fw_fetch_manifest(char* err, size_t err_len);
// Where a file of the manifest is kept: FW_DIR/files/<md5>.bin (content-addressed: present means checked).
void fw_path(const fw_file_t* f, char* path, size_t len);
bool fw_present(const fw_file_t* f);
// Files still to download, and their total size.
int fw_missing(uint32_t* bytes);
// Download the missing files. progress() gets the bytes done of all, the file name; false = stop.
bool fw_download(bool (*progress)(uint32_t done, uint32_t total, const char* name), char* err, size_t err_len);
// A part by name, e.g. fw_part(fw.p4, fw.n_p4, "launcher.bin")
const fw_file_t* fw_part(const fw_file_t* list, int n, const char* name);
// Read a file of the manifest into PSRAM and check its MD5 (NULL on failure; free() it).
uint8_t* fw_read(const fw_file_t* f, char* err, size_t err_len);
// Remove files of older firmware from FW_DIR/files.
void fw_cleanup(void);
// Hex MD5 to 16 bytes
void fw_md5_bytes(const char* hex, uint8_t out[16]);
