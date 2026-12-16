// SSH terminal for the WHY2025 badge (Tanmatsu launcher app).
#include <stdio.h>
#include <stdlib.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gfx.h"
#include "selfreg.h"
#include "net.h"
#include "nvs_flash.h"
#include "screens.h"
#include "session.h"
#include "sshconn.h"
#include "store.h"
#include "tsnet.h"
#include "wgnet.h"
#include "ui.h"

static const char* TAG = "sshterm";

// Header status: WiFi, plus Tailscale and WireGuard when they are switched on.
static const char* app_status(void) {
    static char buf[80];
    const char* ts = "";
    const char* wg = "";
    if (settings.tailscale) {
        switch (tsnet_state()) {
            case TS_CONNECTED: ts = "  TS on"; break;
            case TS_NEEDS_LOGIN: ts = "  TS login"; break;
            case TS_ERROR: ts = "  TS error"; break;
            default: ts = "  TS ..."; break;
        }
    }
    if (settings.wireguard) {
        switch (wgnet_state()) {
            case WG_CONNECTED: wg = "  WG on"; break;
            case WG_ERROR:
            case WG_UNSET: wg = "  WG error"; break;
            default: wg = "  WG ..."; break;
        }
    }
    snprintf(buf, sizeof(buf), "%s%s%s", net_status(), ts, wg);
    return buf;
}

void app_main(void) {
    // The launcher keeps the WiFi networks in NVS: never erase it here.
    esp_err_t res = nvs_flash_init();
    if (res != ESP_OK) ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(res));

    if (!gfx_init()) {
        ESP_LOGE(TAG, "display init failed");
        return;
    }
    ui_input_init();
    ui_status_text = app_status;
    bool stored    = store_init();
    // libssh expands %d (default identities, known_hosts) to $HOME; there is no passwd database here.
    setenv("HOME", STORE_DIR, 1);
    ssh_global_init();
    net_start();
    tsnet_start();  // only if switched on in the settings
    wgnet_start();  // likewise
    if (stored) {
        sd_mount();  // never formats; tells selfreg whether the app is installed on the card
        selfreg("com.github.sebastius.sshterm");  // name and icon for the launcher after an AppFS-only install
    }
    if (!stored) ui_message("Storage", "Could not open the internal storage (/int). Keys and hosts cannot be saved.");
    ui_idle = sessions_poll;  // sessions in the background keep reading while menus are open
    screen_hosts();
}
