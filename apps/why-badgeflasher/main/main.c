// Badge Flasher: flash another WHY2025 badge with the firmware of the web flasher, badge to badge.
// This badge's bottom USB-C port (on a Tanmatsu: its USB host port) becomes a USB host; a USB-C cable goes to the other badge's side port
// (its CH340). The firmware comes over WiFi from the web flasher and is kept on the SD card.
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "appfs.h"
#include "bsp/device.h"
#include "bsp/storage.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "flash.h"
#include "freertos/FreeRTOS.h"
#include "fw.h"
#include "gfx.h"
#include "net.h"
#include "nvs_flash.h"
#include "selfreg.h"
#include "store.h"
#include "theme.h"
#include "ui.h"

#define SLUG "com.github.sebastius.badgeflasher"

static const char* TAG = "badgeflasher";
settings_t          settings;

static char status_buf[96];
static const char* status_text(void) { return net_status(); }

static void mb(uint32_t bytes, char* out, size_t len) {
    snprintf(out, len, "%lu.%lu MB", (unsigned long)(bytes / 1048576), (unsigned long)(bytes % 1048576 * 10 / 1048576));
}

// ---- firmware download ----

static int64_t last_draw;

static bool download_progress(uint32_t done, uint32_t total, const char* name) {
    int64_t now = esp_timer_get_time();
    if (now - last_draw > 200000 || done == total) {
        last_draw = now;
        const theme_t* t = ui_theme();
        char           a[24], b[24], text[160];
        mb(done, a, sizeof(a));
        mb(total, b, sizeof(b));
        snprintf(text, sizeof(text), "Downloading the firmware to the SD card (%s).\n\n%s of %s\n%s", FW_DIR, a, b,
                 name);
        static const char* hints[6] = {"Stop", NULL, NULL, NULL, NULL, NULL};
        ui_frame("Download", hints, NULL);
        int y = ui_wrap_text(24, UI_HEADER_H + 30, GFX_W - 48, ui_font(), text, RGB(t->fg));
        gfx_fill(24, y + 20, GFX_W - 48, 20, RGB(t->bar_bg));
        gfx_fill(24, y + 20, total ? (int)((GFX_W - 48) * (uint64_t)done / total) : 0, 20, RGB(t->accent));
        gfx_present();
    }
    ukey_t k;
    if (ui_get_key(&k, 0) && ui_is_back(&k)) return false;
    return true;
}

static bool download_missing(bool ask) {
    uint32_t bytes = 0;
    int      n     = fw_missing(&bytes);
    if (!n) return true;
    char size[24], text[200];
    mb(bytes, size, sizeof(size));
    if (ask) {
        snprintf(text, sizeof(text), "%d firmware files (%s) are not on the SD card yet. Download them now?", n, size);
        if (!ui_confirm("Firmware", text)) return false;
    }
    if (!net_wait_connected(100)) {
        ui_busy("Download", "Waiting for WiFi...");
        if (!net_wait_connected(20000)) {
            ui_message("Download", "No WiFi. Set up WiFi in the launcher (Settings), then try again.");
            return false;
        }
    }
    char err[128];
    last_draw = 0;
    if (!fw_download(download_progress, err, sizeof(err))) {
        snprintf(text, sizeof(text), "The download did not finish: %s.\n\nWhat arrived is kept; try again to get the rest.", err);
        ui_message("Download", text);
        return false;
    }
    return true;
}

static void check_firmware(bool interactive) {
    ui_busy("Badge Flasher", "Checking for new firmware...");
    if (!net_wait_connected(interactive ? 20000 : 12000)) {
        if (interactive) ui_message("Firmware", "No WiFi. Set up WiFi in the launcher (Settings), then try again.");
        return;
    }
    char err[128];
    int  r = fw_fetch_manifest(err, sizeof(err));
    if (r < 0) {
        char text[200];
        snprintf(text, sizeof(text), "Could not get the firmware list: %s.%s", err,
                 fw.valid ? "\n\nThe firmware on the SD card can still be used." : "");
        ui_message("Firmware", text);
        return;
    }
    if (r == 0 && interactive && !fw_missing(NULL)) {
        char text[160];
        snprintf(text, sizeof(text), "The firmware on the SD card is the newest (%s, launcher %s).", fw.date, fw.launcher);
        ui_message("Firmware", text);
        return;
    }
    download_missing(true);
}

static bool firmware_ready(void) {
    if (!fw.valid) {
        ui_message("Firmware", "There is no firmware on the SD card yet. Connect to WiFi and choose Firmware first.");
        return false;
    }
    if (fw_missing(NULL)) return download_missing(true);
    return true;
}

// ---- the progress screen ----

#define MAX_STEPS 4
typedef struct {
    const char* title;
    char        state[96];
    float       frac;
    int         result;  // 0 waiting/busy, 1 done, -1 failed
} step_t;

static step_t steps[MAX_STEPS];
static int    n_steps, cur_step;
static char   footer_text[200];

static void draw_steps(void) {
    const theme_t* t = ui_theme();
    ui_frame("Flashing", NULL, NULL);
    const bool compact = GFX_H < 600;  // the Tanmatsu's 800x480
    int        y       = UI_HEADER_H + (compact ? 14 : 24);
    for (int i = 0; i < n_steps; i++) {
        step_t*  s   = &steps[i];
        uint32_t col = s->result > 0 ? 0x3FB950 : s->result < 0 ? t->warn : i == cur_step ? t->fg : t->dim;
        gfx_text(24, y, ui_font(), s->title, RGB(col), -1, GFX_W - 48);
        y += compact ? 26 : 28;
        gfx_text(40, y, ui_small(), s->state, RGB(i == cur_step || s->result ? t->fg : t->dim), -1, GFX_W - 64);
        y += compact ? 18 : 22;
        gfx_fill(40, y, GFX_W - 80, 10, RGB(t->bar_bg));
        if (s->frac > 0) gfx_fill(40, y, (int)((GFX_W - 80) * (s->frac > 1 ? 1 : s->frac)), 10, RGB(s->result < 0 ? t->warn : t->accent));
        y += compact ? 20 : 30;
    }
    if (footer_text[0]) ui_wrap_text(24, y + 10, GFX_W - 48, ui_font(), footer_text, RGB(t->fg));
    gfx_present();
}

static void step_status(const char* state, float frac) {
    step_t* s = &steps[cur_step];
    strlcpy(s->state, state, sizeof(s->state));
    if (frac >= 0) s->frac = frac;
    int64_t now = esp_timer_get_time();
    if (now - last_draw > 150000 || frac >= 1) {
        last_draw = now;
        draw_steps();
    }
}

// Wait until the other badge is plugged in; false = cancelled.
static bool wait_for_badge(void) {
    if (fl_connected()) return true;
    static const char* hints[6] = {"Cancel", NULL, NULL, NULL, NULL, NULL};
    for (;;) {
        ui_frame("Connect the other badge", hints, NULL);
        ui_wrap_text(24, UI_HEADER_H + 30, GFX_W - 48, ui_font(),
                     "Connect a USB cable from " FL_HERE " to the side port of the other "
                     "badge (the port next to the power switch).\n\nUse the cable directly: a USB hub does not "
                     "work.\n\nWaiting for the other badge...",
                     RGB(ui_theme()->fg));
        gfx_present();
        ukey_t k;
        if (ui_get_key(&k, 500) && ui_is_back(&k)) return false;
        if (fl_connected()) return true;
    }
}

typedef struct {
    const char*      title;
    fl_chip_t        chip;
    bool             reset_into_loader, reset_after;
    const fl_item_t* items;
    int              n;
    fl_plan_t        plan;
    int              wait_before_ms;  // for the helper to start
} job_t;

static void run(const job_t* jobs, int n, const char* final_message) {
    if (!wait_for_badge()) return;
    n_steps        = n;
    footer_text[0] = 0;
    for (int i = 0; i < n; i++) {
        steps[i] = (step_t){.title = jobs[i].title, .frac = 0, .result = 0};
        strlcpy(steps[i].state, "waiting", sizeof(steps[i].state));
    }
    int64_t t0 = esp_timer_get_time();
    bool    ok = true;
    char    err[160];
    for (int i = 0; i < n && ok; i++) {
        cur_step = i;
        if (jobs[i].wait_before_ms) {
            step_status("waiting for the helper to start", -1);
            vTaskDelay(pdMS_TO_TICKS(jobs[i].wait_before_ms));
        }
        int64_t s0 = esp_timer_get_time();
        ok         = fl_session(jobs[i].chip, jobs[i].reset_into_loader, jobs[i].reset_after, jobs[i].items, jobs[i].n,
                                jobs[i].plan, step_status, err, sizeof(err));
        steps[i].result = ok ? 1 : -1;
        if (ok) {
            snprintf(steps[i].state, sizeof(steps[i].state), "done in %d s (%lu baud)",
                     (int)((esp_timer_get_time() - s0) / 1000000), (unsigned long)fl_last_baud());
            steps[i].frac = 1;
        } else {
            strlcpy(steps[i].state, err, sizeof(steps[i].state));
        }
        draw_steps();
    }
    if (ok)
        snprintf(footer_text, sizeof(footer_text), "%s\n\nAll done in %d s.", final_message,
                 (int)((esp_timer_get_time() - t0) / 1000000));
    else
        snprintf(footer_text, sizeof(footer_text),
                 "Failed: %s\n\nNothing is lost that cannot be flashed again: try again, or run the single steps.", err);
    ESP_LOGI(TAG, "%s", footer_text);
    draw_steps();
    ukey_t k;
    vTaskDelay(pdMS_TO_TICKS(300));
    while (!(ui_get_key(&k, 60000) && (ui_is_back(&k) || ui_is_enter(&k)))) {
    }
}

// ---- the actions ----

static fl_item_t items[16];
static uint8_t*  blank_core;
static uint8_t*  blank_nvs;

static int add_part(int n, const fw_file_t* list, int count, const char* name) {
    const fw_file_t* f = fw_part(list, count, name);
    if (f) items[n++] = (fl_item_t){.address = f->address, .file = f, .label = name};
    return n;
}

static int launcher_items(int n, bool storage, bool apps) {
    n = add_part(n, fw.p4, fw.n_p4, "bootloader.bin");
    n = add_part(n, fw.p4, fw.n_p4, "partition-table.bin");
    n = add_part(n, fw.p4, fw.n_p4, "ota_data_initial.bin");
    n = add_part(n, fw.p4, fw.n_p4, "launcher.bin");
    if (apps) n = add_part(n, fw.p4, fw.n_p4, "appfs.bin");
    if (storage) {
        // Fresh install: internal storage, and empty NVS and coredump partitions (BadgeVMS data lived there).
        n = add_part(n, fw.p4, fw.n_p4, "locfd.bin");
        if (!blank_core) {
            blank_core = heap_caps_malloc(0x10000, MALLOC_CAP_SPIRAM);
            blank_nvs  = heap_caps_malloc(0x4000, MALLOC_CAP_SPIRAM);
            memset(blank_core, 0xff, 0x10000);
            memset(blank_nvs, 0xff, 0x4000);
        }
        items[n++] = (fl_item_t){.address = 0x9000, .data = blank_core, .size = 0x10000, .label = "empty coredump"};
        items[n++] = (fl_item_t){.address = 0x19000, .data = blank_nvs, .size = 0x4000, .label = "empty NVS"};
    }
    return n;
}

static void do_update(void) {
    if (!firmware_ready()) return;
    int   n   = launcher_items(0, false, false);
    job_t job = {"ESP32-P4: launcher", FL_P4, true, true, items, n, NULL, 0};
    run(&job, 1, "The other badge restarts into the new launcher. Its apps and data are kept.");
}

static fl_item_t bridge_items[FW_MAX_PARTS], c6_items[FW_MAX_PARTS];

static job_t bridge_job(void) {
    for (int i = 0; i < fw.n_bridge; i++)
        bridge_items[i] = (fl_item_t){.address = fw.bridge[i].address, .file = &fw.bridge[i]};
    return (job_t){"ESP32-P4: helper (UART bridge to the C6)", FL_P4, true, true, bridge_items, fw.n_bridge, NULL, 0};
}

static job_t c6_job(int wait) {
    for (int i = 0; i < fw.n_c6; i++) c6_items[i] = (fl_item_t){.address = fw.c6[i].address, .file = &fw.c6[i]};
    return (job_t){"ESP32-C6: WiFi firmware (115200 baud)", FL_C6, false, false, c6_items, fw.n_c6, NULL, wait};
}

static job_t launcher_full_job(void) {
    int n = launcher_items(0, true, true);
    return (job_t){"ESP32-P4: launcher and empty storage", FL_P4, true, true, items, n, NULL, 0};
}

static void do_full(void) {
    if (!firmware_ready()) return;
    if (!ui_confirm("Full install",
                    "This erases BadgeVMS and all data in the flash of the other badge (not its SD card), "
                    "and installs the WiFi firmware and the launcher, without apps.\n\nContinue?"))
        return;
    job_t jobs[3] = {bridge_job(), c6_job(3000), launcher_full_job()};
    run(jobs, 3, "The other badge restarts into the launcher. Set up WiFi there under Settings.");
}

static void do_single_steps(void) {
    int sel = 0;
    for (;;) {
        ui_item_t list[3] = {{"1. Helper on the P4", "UART bridge to the C6"},
                             {"2. WiFi firmware on the C6", "after step 1"},
                             {"3. Launcher and storage", "erases /int"}};
        int       r       = ui_list("Single steps", list, 3, &sel, NULL, "Run", NULL);
        if (r < 0) return;
        if (r != 'E' || !firmware_ready()) continue;
        job_t job;
        if (sel == 0) {
            job = bridge_job();
            run(&job, 1, "The helper is running: now do step 2.");
        } else if (sel == 1) {
            job = c6_job(0);
            run(&job, 1, "The WiFi firmware is written: now do step 3.");
        } else if (ui_confirm("Step 3", "Step 3 writes the internal storage (/int) of the other badge fresh: "
                                        "files saved there are lost. Continue?")) {
            job = launcher_full_job();
            run(&job, 1, "The other badge restarts into the launcher.");
        }
    }
}

// Installing apps: read the AppFS metadata of the other badge, write the apps into free pages, then commit.
static bool          chosen[FW_MAX_APPS];
static uint8_t*      app_data[FW_MAX_APPS];
static appfs_meta_t* meta;
static uint8_t*      commit_buf;

static int plan_apps(fl_read_t read, fl_item_t* out, int max, char* err, size_t err_len) {
    uint8_t* sector0 = heap_caps_malloc(APPFS_SECTOR, MALLOC_CAP_SPIRAM);
    if (!sector0 || !read(fw.appfs_address, sector0, APPFS_SECTOR)) {
        free(sector0);
        snprintf(err, err_len, "could not read the apps of the other badge");
        return -1;
    }
    appfs_read_meta(meta, sector0, fw.appfs_size);
    free(sector0);
    int n = 0;
    for (int i = 0; i < fw.n_apps; i++) {
        if (!chosen[i]) continue;
        fw_app_t*     a = &fw.apps[i];
        appfs_write_t w[16];
        int nw = appfs_add(meta, a->slug, a->title, a->revision, app_data[i], a->bin.size, w, 16);
        if (nw < 0) {
            char need[24], free_[24];
            mb(a->bin.size, need, sizeof(need));
            mb(appfs_free_bytes(meta), free_, sizeof(free_));
            snprintf(err, err_len, "no room for %s (%s needed, %s free): remove an app there first", a->title, need,
                     free_);
            return -1;
        }
        for (int k = 0; k < nw && n < max - 1; k++)
            out[n++] = (fl_item_t){.address = fw.appfs_address + w[k].offset, .data = w[k].data, .size = w[k].size,
                                   .label = a->title};
    }
    uint32_t off = appfs_commit(meta, commit_buf);  // last: until here the old apps stay intact
    out[n++]     = (fl_item_t){.address = fw.appfs_address + off, .data = commit_buf, .size = APPFS_META_SIZE,
                               .label = "app list"};
    return n;
}

static void do_apps(void) {
    if (!firmware_ready()) return;
    if (!fw.n_apps) {
        ui_message("Apps", "The firmware list has no apps.");
        return;
    }
    int sel = 0;
    for (;;) {
        static ui_item_t list[FW_MAX_APPS];
        static char      text[FW_MAX_APPS][80], detail[FW_MAX_APPS][32];
        int              count = 0;
        for (int i = 0; i < fw.n_apps; i++) {
            char size[24];
            mb(fw.apps[i].bin.size, size, sizeof(size));
            snprintf(text[i], sizeof(text[i]), "[%c] %s", chosen[i] ? 'x' : ' ', fw.apps[i].title);
            snprintf(detail[i], sizeof(detail[i]), "%s%s, %s", fw.apps[i].version[0] ? "v" : "", fw.apps[i].version, size);
            list[i] = (ui_item_t){text[i], detail[i]};
            count += chosen[i];
        }
        const char* hints[6] = {"Back", count ? "Install" : NULL, NULL, NULL, NULL, NULL};
        int         r        = ui_list("Install apps", list, fw.n_apps, &sel, hints, "Select", NULL);
        if (r < 0 || r == 0) return;
        if (r == 'E') {
            chosen[sel] = !chosen[sel];
            continue;
        }
        if (r != 1 || !count) continue;
        char err[160];
        bool ok = true;
        for (int i = 0; i < fw.n_apps && ok; i++) {
            if (!chosen[i] || app_data[i]) continue;
            ui_busy("Install apps", "Reading the apps from the SD card...");
            app_data[i] = fw_read(&fw.apps[i].bin, err, sizeof(err));
            if (!app_data[i]) {
                ui_message("Install apps", err);
                ok = false;
            }
        }
        if (!ok) continue;
        if (!meta) meta = heap_caps_malloc(sizeof(appfs_meta_t), MALLOC_CAP_SPIRAM);
        if (!commit_buf) commit_buf = heap_caps_malloc(APPFS_META_SIZE, MALLOC_CAP_SPIRAM);
        job_t job = {"ESP32-P4: apps", FL_P4, true, true, NULL, 0, plan_apps, 0};
        run(&job, 1, "The other badge restarts into the launcher; the apps are under Apps.");
        for (int i = 0; i < fw.n_apps; i++) {
            free(app_data[i]);
            app_data[i] = NULL;
        }
        return;
    }
}

static void show_help(void) {
    ui_message("How it works",
               "This device flashes a WHY2025 badge, like the web flasher does from a computer.\n\n"
               "Connect a USB cable from " FL_HERE " to the side port of the other badge. "
               "This device powers the other one and resets it into its loader by itself.\n\n"
               "Update: only the launcher; apps and data stay.\nApps: add or update apps.\n"
               "Full install: from BadgeVMS or a broken badge: WiFi firmware, launcher and empty storage; add apps afterwards.");
}

static void main_menu(void) {
    int sel = 0;
    for (;;) {
        char fwline[64];
        if (fw.valid) {
            uint32_t bytes;
            int      missing = fw_missing(&bytes);
            if (missing) snprintf(fwline, sizeof(fwline), "%s, %d files to download", fw.date, missing);
            else snprintf(fwline, sizeof(fwline), "%s, launcher %s", fw.date, fw.launcher);
        } else {
            strlcpy(fwline, "none yet", sizeof(fwline));
        }
        ui_item_t list[7] = {
            {"Update the launcher", "keeps apps and data"},
            {"Install apps", NULL},
            {"Full install", "erases the other badge"},
            {"Single steps", NULL},
            {"Firmware", fwline},
            {"How it works", NULL},
            {"Settings", NULL},
        };
        static const char* hints[6] = {"Quit", NULL, NULL, NULL, NULL, NULL};
        int                r        = ui_list("Badge Flasher", list, CC_TANMATSU ? 6 : 7, &sel, hints, "Choose", NULL);  // Settings: rotation only
        if (r == 0 || r < 0) return;
        if (r != 'E') continue;
        switch (sel) {
            case 0: do_update(); break;
            case 1: do_apps(); break;
            case 2: do_full(); break;
            case 3: do_single_steps(); break;
            case 4: check_firmware(true); break;
            case 5: show_help(); break;
            case 6: ui_settings_screen(); break;
        }
    }
}

void app_main(void) {
    // The launcher keeps the WiFi networks in NVS: never erase it here.
    nvs_flash_init();
    if (!gfx_init()) return;
    ui_input_init();
    ui_status_text = status_text;
    // Mounting never formats (format_if_mount_failed = false in the BSP).
    bool int_ok = bsp_storage_mount(BSP_STORAGE_TYPE_INTERNAL, "/int") == ESP_OK;
    if (int_ok) selfreg(SLUG);
    struct stat st;
    if (bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd") != ESP_OK || stat("/sd", &st) != 0) {
        ui_message("Badge Flasher", "This app needs an SD card: the firmware (about 15 MB) is kept there.");
        bsp_device_restart_to_launcher();
        return;
    }
    if (!fl_usb_start()) ui_message("Badge Flasher", "Could not start USB on " FL_HERE ".");
    net_start();
    fw_load_local();
    check_firmware(false);
    main_menu();
    fl_usb_stop();
    bsp_device_restart_to_launcher();
}
