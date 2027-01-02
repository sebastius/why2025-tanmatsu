// Logbook: a journal and notes in Markdown, for the WHY2025 badge and the Tanmatsu
#include <stdlib.h>
#include "app.h"

static void leave(void) {
    if (settings.dav_auto && dav_configured() && !dav.running && dav_waiting()) dav_sync_start();
    static const hints_t hints = {{"Do not wait"}};
    while (dav.running) {
        ui_frame(":~/sync", "Sync", _("Syncing..."), &hints);
        text(40, BAR_H + 50, UI(20), _("Sending the notes to your server..."), -1, T.fg);
        ui_show();
        key_ev_t k;
        if (ui_key(&k, 300) && ui_back(&k)) break;
    }
}

#ifdef HOST
int main(void) {
#else
void app_main(void) {
#endif
    if (!plat_init() || !gfx_init()) plat_exit();
    settings_load();
    bool stored = store_init();
    if (!fonts_init()) plat_exit();
    settings_apply();
    if (!stored) ui_message("storage", _("There is no place to keep notes: no memory card, and the internal storage does not open."));
    else {
        dav_load();
        if (settings.dav_auto && dav_configured()) dav_sync_start();
        screen_home();
        leave();
    }
    plat_exit();
}
