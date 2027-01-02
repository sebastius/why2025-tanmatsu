// Bluetooth bring-up / teardown sequence and the status texts. Portable: see btstate.h.
#include "btstate.h"
#include <stdio.h>
#include <string.h>

static const char* const step_names[BTS_COUNT] = {
    [BTS_NONE] = "-",
    [BTS_RADIO] = "radio power (ESP32-C6)",
    [BTS_HOSTED] = "ESP-Hosted start",
    [BTS_LINK] = "link to the ESP32-C6",
    [BTS_CTRL_INIT] = "BLE controller init (C6)",
    [BTS_CTRL_ENABLE] = "BLE controller enable (C6)",
    [BTS_HOST_INIT] = "NimBLE host init",
    [BTS_SERVICES] = "GATT services",
    [BTS_HOST_START] = "NimBLE host start",
    [BTS_HOST_SYNC] = "host/controller sync",
    [BTS_READY] = "ready",
    [BTS_STOP_HOST] = "stop host",
    [BTS_STOP_DEINIT] = "host deinit",
    [BTS_CTRL_DISABLE] = "BLE controller disable (C6)",
    [BTS_CTRL_DEINIT] = "BLE controller deinit (C6)",
};

const char* bt_step_name(bt_step_t s) { return (s >= 0 && s < BTS_COUNT && step_names[s]) ? step_names[s] : "?"; }

const char* bt_power_name(bt_power_t p) {
    switch (p) {
        case BT_OFF: return "OFF";
        case BT_STARTING: return "STARTING";
        case BT_ON: return "ON";
        case BT_STOPPING: return "STOPPING";
        case BT_FAILED: return "FAILED";
    }
    return "?";
}

static void set(bt_info_t* bt, const bt_ops_t* o, bt_power_t p, bt_step_t s) {
    uint32_t t = o->now_ms();
    o->lock();
    if (bt->power != p) bt->changed_ms = t;
    bt->power         = p;
    bt->step          = s;
    bt->step_since_ms = t;
    o->unlock();
    if (o->trace) {
        char line[64];
        snprintf(line, sizeof(line), "%s %d %s", bt_power_name(p), (int)s, bt_step_name(s));
        o->trace(line);
    }
}

static bool fail(bt_info_t* bt, const bt_ops_t* o, bt_step_t s, int err, const char* what) {
    o->lock();
    bt->err = err;
    snprintf(bt->error, sizeof(bt->error), "%s failed (%d)%s%s", bt_step_name(s), err, what ? ": " : "", what ? what : "");
    o->unlock();
    set(bt, o, BT_FAILED, s);
    return false;
}

static int step(bt_info_t* bt, const bt_ops_t* o, bt_power_t p, bt_step_t s, int (*fn)(void)) {
    set(bt, o, p, s);
    return fn ? fn() : 0;
}

bool bt_teardown(bt_info_t* bt, const bt_ops_t* o) {
    int rc;
    o->lock();
    uint32_t up = bt->up;
    bt->stops++;
    o->unlock();
    // Reverse order of bring-up; each part only if it is up.
    if (up & BT_UP_HOST_TASK) {
        if ((rc = step(bt, o, BT_STOPPING, BTS_STOP_HOST, o->host_stop)) != 0)
            return fail(bt, o, BTS_STOP_HOST, rc, "restart CPP to switch Bluetooth off");
        o->lock(); bt->up &= ~(uint32_t)BT_UP_HOST_TASK; bt->synced = false; o->unlock();
    }
    if (up & BT_UP_HOST_INIT) {
        if ((rc = step(bt, o, BT_STOPPING, BTS_STOP_DEINIT, o->host_deinit)) != 0)
            return fail(bt, o, BTS_STOP_DEINIT, rc, "restart CPP to switch Bluetooth off");
        o->lock(); bt->up &= ~(uint32_t)BT_UP_HOST_INIT; o->unlock();
    }
    if (up & BT_UP_CTRL_ENABLE) {
        if ((rc = step(bt, o, BT_STOPPING, BTS_CTRL_DISABLE, o->ctrl_disable)) != 0)
            return fail(bt, o, BTS_CTRL_DISABLE, rc, "the C6 did not confirm");
        o->lock(); bt->up &= ~(uint32_t)BT_UP_CTRL_ENABLE; o->unlock();
    }
    if (up & BT_UP_CTRL_INIT) {
        if ((rc = step(bt, o, BT_STOPPING, BTS_CTRL_DEINIT, o->ctrl_deinit)) != 0)
            return fail(bt, o, BTS_CTRL_DEINIT, rc, "the C6 did not confirm");
        o->lock(); bt->up &= ~(uint32_t)BT_UP_CTRL_INIT; o->unlock();
    }
    o->lock();
    bt->synced    = false;
    bt->have_addr = false;
    bt->err       = 0;
    bt->error[0]  = 0;
    o->unlock();
    set(bt, o, BT_OFF, BTS_NONE);
    return true;
}

bool bt_bringup(bt_info_t* bt, const bt_ops_t* o) {
    int rc;
    o->lock();
    bt->starts++;
    bt->err      = 0;
    bt->error[0] = 0;
    uint32_t up  = bt->up;
    o->unlock();
    if (up && !bt_teardown(bt, o)) return false;  // leftovers of a failed start first

    // Transport: once per app run, each step only until it succeeded. OFF never undoes it (ESP-Hosted also
    // carries WiFi), so switching on again does not initialise ESP-Hosted twice.
    o->lock();
    uint32_t tr = bt->transport;
    o->unlock();
    if (!(tr & BT_TR_RADIO)) {
        if ((rc = step(bt, o, BT_STARTING, BTS_RADIO, o->radio_on)) != 0) return fail(bt, o, BTS_RADIO, rc, NULL);
        o->lock(); bt->transport |= BT_TR_RADIO; o->unlock();
    }
    if (!(tr & BT_TR_HOSTED)) {
        if ((rc = step(bt, o, BT_STARTING, BTS_HOSTED, o->hosted_init)) != 0)
            return fail(bt, o, BTS_HOSTED, rc, "radio (ESP32-C6) not responding");
        o->lock(); bt->transport |= BT_TR_HOSTED; o->unlock();
    }
    if (!(tr & BT_TR_LINK)) {
        if ((rc = step(bt, o, BT_STARTING, BTS_LINK, o->hosted_link)) != 0)
            return fail(bt, o, BTS_LINK, rc, "no ESP-Hosted link to the C6");
        o->lock(); bt->transport |= BT_TR_LINK; o->unlock();
    }
    if (o->fw_version && !bt->c6_fw[0]) {
        char v[24] = {0};
        o->fw_version(v, sizeof(v));
        o->lock();
        snprintf(bt->c6_fw, sizeof(bt->c6_fw), "%s", v);
        o->unlock();
    }
    set(bt, o, BT_STARTING, BTS_CTRL_INIT);
    rc = -1;
    for (int i = 0; i < BT_CTRL_INIT_TRIES && rc != 0; i++) {
        if (i) o->sleep_ms(BT_CTRL_RETRY_MS);
        rc = o->ctrl_init();
    }
    if (rc != 0) return fail(bt, o, BTS_CTRL_INIT, rc, "the C6 firmware may not offer Bluetooth");
    o->lock(); bt->up |= BT_UP_CTRL_INIT; o->unlock();
    if ((rc = step(bt, o, BT_STARTING, BTS_CTRL_ENABLE, o->ctrl_enable)) != 0)
        return fail(bt, o, BTS_CTRL_ENABLE, rc, NULL);
    o->lock(); bt->up |= BT_UP_CTRL_ENABLE; o->unlock();
    if ((rc = step(bt, o, BT_STARTING, BTS_HOST_INIT, o->host_init)) != 0) return fail(bt, o, BTS_HOST_INIT, rc, NULL);
    o->lock(); bt->up |= BT_UP_HOST_INIT; o->unlock();
    if (o->services && (rc = step(bt, o, BT_STARTING, BTS_SERVICES, o->services)) != 0)
        return fail(bt, o, BTS_SERVICES, rc, NULL);
    if ((rc = step(bt, o, BT_STARTING, BTS_HOST_START, o->host_start)) != 0) return fail(bt, o, BTS_HOST_START, rc, NULL);
    o->lock(); bt->up |= BT_UP_HOST_TASK; o->unlock();
    set(bt, o, BT_STARTING, BTS_HOST_SYNC);
    uint32_t t0 = o->now_ms();
    while (!o->synced()) {
        if (o->now_ms() - t0 >= BT_SYNC_TIMEOUT_MS)
            return fail(bt, o, BTS_HOST_SYNC, -1, "no HCI answer from the C6 controller");
        o->sleep_ms(50);
    }
    o->lock();
    bt->synced = true;
    o->unlock();
    set(bt, o, BT_ON, BTS_READY);
    return true;
}

// ---------------------------------------------------------------- texts
const char* bt_subsystem_text(const bt_info_t* bt, bt_ui_t* tone) {
    bt_ui_t     t;
    const char* s;
    switch (bt->power) {
        case BT_ON: s = "Enabled"; t = BT_UI_OK; break;
        case BT_STARTING: s = "Starting"; t = BT_UI_BUSY; break;
        case BT_STOPPING: s = "Stopping"; t = BT_UI_BUSY; break;
        case BT_FAILED: s = "Unavailable"; t = BT_UI_BAD; break;
        default: s = "Disabled"; t = BT_UI_OFF; break;
    }
    if (tone) *tone = t;
    return s;
}

static bool check_fresh(const beacon_obs_t* o, uint32_t now) {
    return o->adv_checked_ms && now - o->adv_checked_ms <= BEACON_CHECK_STALE_MS;
}

beacon_svc_t beacon_service(const bt_info_t* bt, const beacon_obs_t* o, uint32_t now) {
    if (bt->power == BT_FAILED) return BEACON_SVC_FAILED;
    if (bt->power == BT_OFF || bt->power == BT_STOPPING) return BEACON_SVC_OFF;
    if (bt->power != BT_ON || !bt->synced) return BEACON_SVC_STARTING;
    if (!o->services_ok) return BEACON_SVC_FAILED;  // painters could not use it
    if (!check_fresh(o, now)) return BEACON_SVC_STARTING;  // no confirmation yet
    if (o->adv_active) return BEACON_SVC_ACTIVE;
    if (o->max_conns > 0 && o->open_conns >= o->max_conns) return BEACON_SVC_ACTIVE;  // full: silent by design
    if (o->adv_rc != 0) return BEACON_SVC_FAILED;
    return BEACON_SVC_STARTING;  // host up, advertising not (yet) confirmed
}

const char* beacon_service_name(beacon_svc_t s) {
    switch (s) {
        case BEACON_SVC_STARTING: return "STARTING";
        case BEACON_SVC_ACTIVE: return "ACTIVE";
        case BEACON_SVC_FAILED: return "FAILED";
        default: return "OFF";
    }
}

const char* beacon_adv_text(const bt_info_t* bt, const beacon_obs_t* o, uint32_t now, char* buf, int len) {
    if (bt->power != BT_ON) snprintf(buf, len, "NOT ADVERTISING (Bluetooth %s)", bt_power_name(bt->power));
    else if (!check_fresh(o, now)) snprintf(buf, len, "NOT CHECKED YET");
    else if (o->adv_active) snprintf(buf, len, "ACTIVE");
    else if (o->max_conns > 0 && o->open_conns >= o->max_conns)
        snprintf(buf, len, "NOT ADVERTISING (full: %d painters connected)", o->open_conns);
    else if (o->adv_rc) snprintf(buf, len, "NOT ADVERTISING (start failed: %d)", o->adv_rc);
    else snprintf(buf, len, "NOT ADVERTISING");
    return buf;
}

painter_diag_t painter_diagnose(const bt_info_t* bt, const painter_obs_t* o, uint32_t now) {
    if (bt->power == BT_FAILED) return PD_BT_UNAVAILABLE;
    if (bt->power == BT_OFF || bt->power == BT_STOPPING) return PD_BT_DISABLED;
    if (bt->power != BT_ON || !bt->synced) return PD_BT_INITIALIZING;
    if (o->connected && o->authorized) return PD_READY;
    if (o->reject_ms && now - o->reject_ms <= PAINTER_REJECT_SHOW_MS) return PD_NOT_AUTHORIZED;
    if (o->connected) return PD_AUTHORIZING;
    if (o->connecting) return PD_CONNECTING;
    if (!o->scan_active) return o->scan_fail_ms ? PD_SCANNER_UNAVAILABLE : PD_BT_INITIALIZING;
    if (o->heard > 0) return PD_BEACON_DETECTED;
    if (o->other_venue_ms && now - o->other_venue_ms <= PAINTER_OTHER_VENUE_MS) return PD_OTHER_VENUE;
    return PD_NO_BEACON;
}

const char* painter_diag_label(painter_diag_t d, bt_ui_t* tone) {
    bt_ui_t     t = BT_UI_BAD;
    const char* s = "?";
    switch (d) {
        case PD_BT_UNAVAILABLE: s = "Bluetooth not available"; break;
        case PD_BT_DISABLED: s = "Bluetooth off (B: on)"; t = BT_UI_OFF; break;
        case PD_BT_INITIALIZING: s = "Bluetooth starting"; t = BT_UI_BUSY; break;
        case PD_SCANNER_UNAVAILABLE: s = "cannot search for beacons"; break;
        case PD_NOT_AUTHORIZED: s = "refused by beacon"; break;
        case PD_NO_BEACON: s = "searching: no beacon found"; t = BT_UI_BUSY; break;
        case PD_OTHER_VENUE: s = "only beacons of another venue"; t = BT_UI_BUSY; break;
        case PD_BEACON_DETECTED: s = "beacon found"; t = BT_UI_BUSY; break;
        case PD_CONNECTING: s = "beacon selected: connecting"; t = BT_UI_BUSY; break;
        case PD_AUTHORIZING: s = "connected: authorizing"; t = BT_UI_BUSY; break;
        case PD_READY: s = "connected: draw!"; t = BT_UI_OK; break;
    }
    if (tone) *tone = t;
    return s;
}

const char* painter_diag_hint(painter_diag_t d) {
    switch (d) {
        case PD_BT_UNAVAILABLE: return "Bluetooth could not start: press B to try again, F2 shows the step and error";
        case PD_BT_DISABLED: return "Bluetooth is off: press B to switch it on";
        case PD_BT_INITIALIZING: return "starting Bluetooth...";
        case PD_SCANNER_UNAVAILABLE: return "scanning could not be started: see Bluetooth (F2)";
        case PD_NOT_AUTHORIZED: return "the beacon refused this badge: same venue ID and passphrase on both? (Setup)";
        case PD_NO_BEACON: return "no CPP beacon heard: is a beacon running (ACTIVE) nearby?";
        case PD_OTHER_VENUE: return "only beacons with another venue ID heard: check Setup on both badges";
        case PD_BEACON_DETECTED: return "beacon found, not selected yet";
        case PD_CONNECTING: return "connecting to the beacon...";
        case PD_AUTHORIZING: return "authorizing with the beacon...";
        case PD_READY: return "";
    }
    return "";
}

// ---------------------------------------------------------------- the Bluetooth switch (0.2.1)
bt_switch_t bt_switch_action(const bt_info_t* bt) {
    if (bt->pending || bt->power == BT_STARTING || bt->power == BT_STOPPING) return BT_SWITCH_BUSY;
    return bt->power == BT_ON ? BT_SWITCH_OFF : BT_SWITCH_ON;  // OFF and FAILED: (try) on
}

const char* bt_switch_text(const bt_info_t* bt, char* buf, int len, bt_ui_t* tone) {
    bt_ui_t t;
    switch (bt->power) {
        case BT_ON: snprintf(buf, len, "Bluetooth: ON"); t = BT_UI_OK; break;
        case BT_STARTING: snprintf(buf, len, "Bluetooth: STARTING (%s)", bt_step_name(bt->step)); t = BT_UI_BUSY; break;
        case BT_STOPPING: snprintf(buf, len, "Bluetooth: STOPPING"); t = BT_UI_BUSY; break;
        case BT_FAILED: snprintf(buf, len, "Bluetooth: ERROR (%s)", bt_step_name(bt->step)); t = BT_UI_BAD; break;
        default:
            if (bt->pending) { snprintf(buf, len, "Bluetooth: STARTING"); t = BT_UI_BUSY; }
            else { snprintf(buf, len, "Bluetooth: OFF"); t = BT_UI_OFF; }
            break;
    }
    if (bt->pending && bt->power == BT_ON) { snprintf(buf, len, "Bluetooth: STOPPING"); t = BT_UI_BUSY; }
    if (tone) *tone = t;
    return buf;
}

const char* bt_switch_hint(const bt_info_t* bt) {
    switch (bt_switch_action(bt)) {
        case BT_SWITCH_BUSY: return "please wait";
        case BT_SWITCH_OFF: return "B: switch off";
        default: return bt->power == BT_FAILED ? "B: try again" : "B: switch on";
    }
}

beacon_phase_t beacon_phase(const bt_info_t* bt, const beacon_obs_t* o, uint32_t now) {
    if (bt->power == BT_FAILED) return BP_ERROR;
    if (bt->power == BT_OFF || bt->power == BT_STOPPING) return bt->pending && bt->power == BT_OFF ? BP_BT_STARTING : BP_BT_OFF;
    if (bt->power != BT_ON || !bt->synced) return BP_BT_STARTING;
    if (!o->services_ok) return BP_ERROR;
    if (!check_fresh(o, now)) return BP_ADV_STARTING;  // no confirmation from NimBLE yet
    if (o->adv_active) return BP_ADV_ACTIVE;
    if (o->max_conns > 0 && o->open_conns >= o->max_conns) return BP_ADV_FULL;
    if (o->adv_rc != 0) return BP_ERROR;
    return BP_ADV_STARTING;
}

const char* beacon_phase_label(beacon_phase_t p, bt_ui_t* tone) {
    bt_ui_t     t;
    const char* s;
    switch (p) {
        case BP_BT_OFF: s = "Bluetooth off: painters cannot find this beacon"; t = BT_UI_OFF; break;
        case BP_BT_STARTING: s = "Bluetooth starting"; t = BT_UI_BUSY; break;
        case BP_ADV_STARTING: s = "Bluetooth on, advertising starting"; t = BT_UI_BUSY; break;
        case BP_ADV_ACTIVE: s = "Advertising: painters can connect"; t = BT_UI_OK; break;
        case BP_ADV_FULL: s = "Advertising paused: all painter places taken"; t = BT_UI_OK; break;
        default: s = "Beacon error"; t = BT_UI_BAD; break;
    }
    if (tone) *tone = t;
    return s;
}

void bt_format_uptime(uint32_t ms, char* buf, int len) {
    uint32_t s = ms / 1000;
    if (s >= 3600) snprintf(buf, len, "%lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
    else snprintf(buf, len, "%02lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
}
