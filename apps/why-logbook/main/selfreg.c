// Give the launcher this app's name and icons when it was installed into AppFS only (for example by
// the web flasher's "update"): write /int/apps/<slug>/ with metadata.json and the icons, which are
// built into the app. Not when the app has a folder already (SD card or /int). A folder written
// here carries a marker, so it is removed again once the app is installed on the SD card.
#include "selfreg.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern const uint8_t meta_json_start[] asm("_binary_metadata_json_start");
extern const uint8_t meta_json_end[] asm("_binary_metadata_json_end");
extern const uint8_t icon16_start[] asm("_binary_icon16_png_start");
extern const uint8_t icon16_end[] asm("_binary_icon16_png_end");
extern const uint8_t icon32_start[] asm("_binary_icon32_png_start");
extern const uint8_t icon32_end[] asm("_binary_icon32_png_end");
extern const uint8_t icon64_start[] asm("_binary_icon64_png_start");
extern const uint8_t icon64_end[] asm("_binary_icon64_png_end");

static bool exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static bool same(const char* path, const uint8_t* start, const uint8_t* end) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    bool ok = true;
    for (const uint8_t* p = start; p < end && ok; p++) ok = fgetc(f) == *p;
    ok = ok && fgetc(f) == EOF;
    fclose(f);
    return ok;
}

static bool write_file(const char* dir, const char* name, const uint8_t* start, const uint8_t* end) {
    char path[128];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    size_t n  = end - start;
    bool   ok = fwrite(start, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}

void selfreg(const char* slug) {
    char sd[96], dir[96], meta[128], marker[128];
    snprintf(sd, sizeof(sd), "/sd/apps/%s/metadata.json", slug);
    snprintf(dir, sizeof(dir), "/int/apps/%s", slug);
    snprintf(meta, sizeof(meta), "%s/metadata.json", dir);
    snprintf(marker, sizeof(marker), "%s/selfreg", dir);
    if (exists(sd)) {
        // installed on the SD card now: remove our own folder in /int, not one the launcher made
        if (exists(marker)) {
            const char* files[] = {"metadata.json", "icon16.png", "icon32.png", "icon64.png", "selfreg"};
            for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
                char p[128];
                snprintf(p, sizeof(p), "%s/%s", dir, files[i]);
                unlink(p);
            }
            rmdir(dir);  // only if empty: other files of the app stay
        }
        return;
    }
    if (exists(meta) && !exists(marker)) return;  // installed by the launcher or the web flasher
    if (exists(marker) && same(meta, meta_json_start, meta_json_end)) return;  // up to date
    // (re)write: also refreshes our own folder after an update of the app
    mkdir("/int/apps", 0777);
    mkdir(dir, 0777);
    if (write_file(dir, "metadata.json", meta_json_start, meta_json_end) &&
        write_file(dir, "icon16.png", icon16_start, icon16_end) &&
        write_file(dir, "icon32.png", icon32_start, icon32_end) &&
        write_file(dir, "icon64.png", icon64_start, icon64_end))
        write_file(dir, "selfreg", (const uint8_t*)"", (const uint8_t*)"");
}
