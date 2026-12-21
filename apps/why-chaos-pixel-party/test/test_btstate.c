// Desktop tests for btstate.c: Bluetooth bring-up / teardown with every step failing, the beacon service state
// machine (never ACTIVE without NimBLE confirming advertising) and the painter diagnosis.
#include <stdio.h>
#include <string.h>
#include "btstate.h"

static int checks, failures;
#define CHECK(c)                                                         \
    do {                                                                 \
        checks++;                                                        \
        if (!(c)) {                                                      \
            failures++;                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);          \
        }                                                                \
    } while (0)

// ---------------------------------------------------------------- fake platform
static uint32_t clock_ms;
static int      fail_at = -1, fail_rc = -7, ctrl_init_fails, sync_after_ms = 100;
static bool     host_started_at_set;
static uint32_t host_started_at;
static char     calls[512];
static int      lock_depth, max_lock_depth;
static char     trace_last[80];
static int      traces;

static int op(bt_step_t s, const char* name) {
    strncat(calls, name, sizeof(calls) - strlen(calls) - 2);
    strncat(calls, " ", sizeof(calls) - strlen(calls) - 1);
    clock_ms += 5;
    return (int)s == fail_at ? fail_rc : 0;
}
static int f_radio(void) { return op(BTS_RADIO, "radio"); }
static int f_hosted(void) { return op(BTS_HOSTED, "hosted"); }
static int f_link(void) { return op(BTS_LINK, "link"); }
static int f_ctrl_init(void) {
    if (ctrl_init_fails > 0) {
        ctrl_init_fails--;
        strncat(calls, "ctrl_init(link-not-up) ", sizeof(calls) - strlen(calls) - 1);
        return -1;
    }
    return op(BTS_CTRL_INIT, "ctrl_init");
}
static int f_ctrl_enable(void) { return op(BTS_CTRL_ENABLE, "ctrl_enable"); }
static int f_host_init(void) { return op(BTS_HOST_INIT, "host_init"); }
static int f_services(void) { return op(BTS_SERVICES, "services"); }
static int f_host_start(void) {
    int rc = op(BTS_HOST_START, "host_start");
    if (!rc) { host_started_at = clock_ms; host_started_at_set = true; }
    return rc;
}
static int f_host_stop(void) { host_started_at_set = false; return op(BTS_STOP_HOST, "host_stop"); }
static int f_host_deinit(void) { return op(BTS_STOP_DEINIT, "host_deinit"); }
static int f_ctrl_disable(void) { return op(BTS_CTRL_DISABLE, "ctrl_disable"); }
static int f_ctrl_deinit(void) { return op(BTS_CTRL_DEINIT, "ctrl_deinit"); }
static void f_fw(char* out, int len) { snprintf(out, len, "2.12.3"); }
static bool f_synced(void) {
    return host_started_at_set && sync_after_ms >= 0 && clock_ms - host_started_at >= (uint32_t)sync_after_ms;
}
static uint32_t f_now(void) { return clock_ms; }
static void f_sleep(uint32_t ms) { clock_ms += ms; }
static void f_lock(void) { if (++lock_depth > max_lock_depth) max_lock_depth = lock_depth; }
static void f_unlock(void) { lock_depth--; }
static void f_trace(const char* l) { snprintf(trace_last, sizeof(trace_last), "%s", l); traces++; }

static const bt_ops_t ops = {f_radio, f_hosted, f_link, f_ctrl_init, f_ctrl_enable, f_host_init, f_services,
                             f_host_start, f_host_stop, f_host_deinit, f_ctrl_disable, f_ctrl_deinit, f_fw, f_synced,
                             f_now, f_sleep, f_lock, f_unlock, f_trace};

static void reset(void) {
    clock_ms = 1000; fail_at = -1; fail_rc = -7; ctrl_init_fails = 0; sync_after_ms = 100;
    host_started_at_set = false; calls[0] = 0; lock_depth = 0; max_lock_depth = 0; traces = 0;
}

static void test_bringup_ok(void) {
    reset();
    bt_info_t bt = {0};
    CHECK(bt_bringup(&bt, &ops));
    CHECK(bt.power == BT_ON && bt.step == BTS_READY && bt.synced);
    CHECK(bt.up == (BT_UP_CTRL_INIT | BT_UP_CTRL_ENABLE | BT_UP_HOST_INIT | BT_UP_HOST_TASK));
    CHECK(strcmp(calls, "radio hosted link ctrl_init ctrl_enable host_init services host_start ") == 0);
    CHECK(strcmp(bt.c6_fw, "2.12.3") == 0);
    CHECK(lock_depth == 0 && max_lock_depth == 1);
    CHECK(strstr(trace_last, "ON") && traces >= 10);
    bt_ui_t tone;
    CHECK(strcmp(bt_subsystem_text(&bt, &tone), "Enabled") == 0 && tone == BT_UI_OK);
    // switch off: reverse order, then OFF
    calls[0] = 0;
    CHECK(bt_teardown(&bt, &ops));
    CHECK(strcmp(calls, "host_stop host_deinit ctrl_disable ctrl_deinit ") == 0);
    CHECK(bt.power == BT_OFF && bt.up == 0 && !bt.synced);
    CHECK(strcmp(bt_subsystem_text(&bt, &tone), "Disabled") == 0 && tone == BT_UI_OFF);
    // and on again: the transport (C6 power, ESP-Hosted, link; also WiFi) stays up and is not initialised twice
    CHECK(bt.transport == (BT_TR_RADIO | BT_TR_HOSTED | BT_TR_LINK));
    calls[0] = 0;
    CHECK(bt_bringup(&bt, &ops) && bt.power == BT_ON);
    CHECK(strcmp(calls, "ctrl_init ctrl_enable host_init services host_start ") == 0);
    CHECK(bt.starts == 2);
}

static void test_ctrl_init_retries(void) {
    reset();
    bt_info_t bt = {0};
    ctrl_init_fails = 3;  // ESP-Hosted link reported up a little later than the transport
    CHECK(bt_bringup(&bt, &ops) && bt.power == BT_ON);
    reset();
    bt_info_t bt2 = {0};
    ctrl_init_fails = BT_CTRL_INIT_TRIES;  // never: fails with the step named
    CHECK(!bt_bringup(&bt2, &ops));
    CHECK(bt2.power == BT_FAILED && bt2.step == BTS_CTRL_INIT && bt2.up == 0);
    CHECK(strstr(bt2.error, "BLE controller init") && strstr(bt2.error, "may not offer Bluetooth"));
}

// Every bring-up step fails once: FAILED at that step, error names it, only what came up is taken down on retry.
static void test_every_step_fails(void) {
    const bt_step_t steps[] = {BTS_RADIO, BTS_HOSTED, BTS_LINK, BTS_CTRL_INIT, BTS_CTRL_ENABLE,
                               BTS_HOST_INIT, BTS_SERVICES, BTS_HOST_START};
    for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        reset();
        bt_info_t bt = {0};
        fail_at      = steps[i];
        CHECK(!bt_bringup(&bt, &ops));
        CHECK(bt.power == BT_FAILED && bt.step == steps[i] && bt.err == fail_rc);
        CHECK(strstr(bt.error, bt_step_name(steps[i])) != NULL);
        uint32_t want = 0;
        if (steps[i] > BTS_CTRL_INIT) want |= BT_UP_CTRL_INIT;
        if (steps[i] > BTS_CTRL_ENABLE) want |= BT_UP_CTRL_ENABLE;
        if (steps[i] > BTS_HOST_INIT) want |= BT_UP_HOST_INIT;
        CHECK(bt.up == want);
        bt_ui_t tone;
        CHECK(strcmp(bt_subsystem_text(&bt, &tone), "Unavailable") == 0 && tone == BT_UI_BAD);
        // retry: leftovers down first (reverse order), then a clean start
        fail_at  = -1;
        calls[0] = 0;
        CHECK(bt_bringup(&bt, &ops) && bt.power == BT_ON);
        // the transport resumes at the step that failed (done steps are not repeated); otherwise it is complete
        const char* resume = steps[i] == BTS_RADIO ? "radio" : steps[i] == BTS_HOSTED ? "hosted"
                           : steps[i] == BTS_LINK ? "link" : "ctrl_init";
        char expect_prefix[96];
        snprintf(expect_prefix, sizeof(expect_prefix), "%s%s",
                 want & BT_UP_HOST_INIT ? "host_deinit ctrl_disable ctrl_deinit "
                 : want & BT_UP_CTRL_ENABLE ? "ctrl_disable ctrl_deinit "
                 : want & BT_UP_CTRL_INIT ? "ctrl_deinit " : "", resume);
        CHECK(strncmp(calls, expect_prefix, strlen(expect_prefix)) == 0);
        CHECK(!(steps[i] > BTS_HOSTED) || strstr(calls, "hosted") == NULL);  // ESP-Hosted never initialised twice
    }
}

static void test_sync_timeout(void) {
    reset();
    bt_info_t bt = {0};
    sync_after_ms = -1;  // controller never answers over HCI
    uint32_t t0   = clock_ms;
    CHECK(!bt_bringup(&bt, &ops));
    CHECK(bt.power == BT_FAILED && bt.step == BTS_HOST_SYNC && !bt.synced);
    CHECK(clock_ms - t0 >= BT_SYNC_TIMEOUT_MS && clock_ms - t0 < BT_SYNC_TIMEOUT_MS + 1000);
    CHECK(bt.up & BT_UP_HOST_TASK);  // host task runs: a retry or OFF must stop it
    calls[0] = 0;
    CHECK(bt_teardown(&bt, &ops) && bt.power == BT_OFF);
    CHECK(strcmp(calls, "host_stop host_deinit ctrl_disable ctrl_deinit ") == 0);
}

static void test_teardown_fails(void) {
    const bt_step_t steps[] = {BTS_STOP_HOST, BTS_STOP_DEINIT, BTS_CTRL_DISABLE, BTS_CTRL_DEINIT};
    for (unsigned i = 0; i < 4; i++) {
        reset();
        bt_info_t bt = {0};
        CHECK(bt_bringup(&bt, &ops));
        fail_at = steps[i];
        CHECK(!bt_teardown(&bt, &ops));
        CHECK(bt.power == BT_FAILED && bt.step == steps[i]);  // never "OFF" when it is not
        bt_ui_t tone;
        CHECK(strcmp(bt_subsystem_text(&bt, &tone), "Unavailable") == 0);
        fail_at = -1;
        CHECK(bt_teardown(&bt, &ops) && bt.power == BT_OFF && bt.up == 0);  // the rest, on a second try
    }
}

static void test_beacon_service(void) {
    bt_info_t    bt = {.power = BT_ON, .synced = true};
    beacon_obs_t o  = {.services_ok = true, .adv_active = false, .adv_checked_ms = 0, .max_conns = 4};
    uint32_t     now = 50000;
    char         buf[64];
    // pressing the button is not enough: never checked -> STARTING
    CHECK(beacon_service(&bt, &o, now) == BEACON_SVC_STARTING);
    CHECK(strcmp(beacon_adv_text(&bt, &o, now, buf, sizeof(buf)), "NOT CHECKED YET") == 0);
    o.adv_checked_ms = now - 400;
    CHECK(beacon_service(&bt, &o, now) == BEACON_SVC_STARTING);  // checked, not advertising, no error yet
    o.adv_active = true;
    CHECK(beacon_service(&bt, &o, now) == BEACON_SVC_ACTIVE);
    CHECK(strcmp(beacon_adv_text(&bt, &o, now, buf, sizeof(buf)), "ACTIVE") == 0);
    // an old confirmation proves nothing
    CHECK(beacon_service(&bt, &o, now + BEACON_CHECK_STALE_MS + 1000) == BEACON_SVC_STARTING);
    // full: advertising stops by design, service still active
    o.adv_active = false;
    o.open_conns = 4;
    CHECK(beacon_service(&bt, &o, now) == BEACON_SVC_ACTIVE);
    CHECK(strstr(beacon_adv_text(&bt, &o, now, buf, sizeof(buf)), "full: 4"));
    o.open_conns = 1;
    o.adv_rc     = 6;  // ble_gap_adv_start failed
    CHECK(beacon_service(&bt, &o, now) == BEACON_SVC_FAILED);
    CHECK(strstr(beacon_adv_text(&bt, &o, now, buf, sizeof(buf)), "start failed: 6"));
    o.adv_rc      = 0;
    o.services_ok = false;
    o.adv_active  = true;
    CHECK(beacon_service(&bt, &o, now) == BEACON_SVC_FAILED);  // advertising a service that is not there
    o.services_ok = true;
    bt.power      = BT_STARTING;
    bt.synced     = false;
    CHECK(beacon_service(&bt, &o, now) == BEACON_SVC_STARTING);  // stale adv flag never counts while starting
    bt.power = BT_FAILED;
    CHECK(beacon_service(&bt, &o, now) == BEACON_SVC_FAILED);
    bt.power = BT_OFF;
    CHECK(beacon_service(&bt, &o, now) == BEACON_SVC_OFF);
    CHECK(strstr(beacon_adv_text(&bt, &o, now, buf, sizeof(buf)), "Bluetooth OFF"));
    CHECK(strcmp(beacon_service_name(BEACON_SVC_ACTIVE), "ACTIVE") == 0);
}

static void test_painter_diagnosis(void) {
    bt_info_t     bt  = {.power = BT_ON, .synced = true};
    painter_obs_t o   = {0};
    uint32_t      now = 100000;
    bt_ui_t       tone;
    // the separate conditions of the brief, each reachable
    bt_info_t failed = {.power = BT_FAILED};
    CHECK(painter_diagnose(&failed, &o, now) == PD_BT_UNAVAILABLE);
    bt_info_t off = {.power = BT_OFF};
    CHECK(painter_diagnose(&off, &o, now) == PD_BT_DISABLED);
    bt_info_t starting = {.power = BT_STARTING};
    CHECK(painter_diagnose(&starting, &o, now) == PD_BT_INITIALIZING);
    o.scan_fail_ms = now - 100;
    o.scan_rc      = 3;
    CHECK(painter_diagnose(&bt, &o, now) == PD_SCANNER_UNAVAILABLE);
    o.scan_active = true;
    CHECK(painter_diagnose(&bt, &o, now) == PD_NO_BEACON);
    CHECK(strcmp(painter_diag_label(PD_NO_BEACON, &tone), "searching: no beacon found") == 0);
    o.other_venue_ms = now - 1000;
    CHECK(painter_diagnose(&bt, &o, now) == PD_OTHER_VENUE);
    CHECK(painter_diagnose(&bt, &o, now + PAINTER_OTHER_VENUE_MS + 1) == PD_NO_BEACON);  // loss
    o.heard = 1;
    CHECK(painter_diagnose(&bt, &o, now) == PD_BEACON_DETECTED);
    o.heard = 0;
    CHECK(painter_diagnose(&bt, &o, now + PAINTER_OTHER_VENUE_MS + 1) == PD_NO_BEACON);  // beacon lost again
    o.heard      = 1;
    o.connecting = true;
    CHECK(painter_diagnose(&bt, &o, now) == PD_CONNECTING);
    o.connecting = false;
    o.connected  = true;
    CHECK(painter_diagnose(&bt, &o, now) == PD_AUTHORIZING);
    o.reject_ms = now - 500;  // beacon refused: not the same as "no beacon"
    CHECK(painter_diagnose(&bt, &o, now) == PD_NOT_AUTHORIZED);
    o.connected = false;
    CHECK(painter_diagnose(&bt, &o, now) == PD_NOT_AUTHORIZED);
    CHECK(strstr(painter_diag_hint(PD_NOT_AUTHORIZED), "passphrase"));
    CHECK(strstr(painter_diag_hint(PD_NO_BEACON), "beacon") && !strstr(painter_diag_hint(PD_NOT_AUTHORIZED), "go near"));
    CHECK(painter_diagnose(&bt, &o, now + PAINTER_REJECT_SHOW_MS + 1) == PD_BEACON_DETECTED);
    o.connected  = true;
    o.authorized = true;
    CHECK(painter_diagnose(&bt, &o, now) == PD_READY);  // authorized wins over an old refusal
    CHECK(strcmp(painter_diag_label(PD_READY, &tone), "connected: draw!") == 0 && tone == BT_UI_OK);
    // (0.2.1) the user is told what happens, in plain words, for each stage the brief names
    CHECK(strstr(painter_diag_label(PD_BEACON_DETECTED, NULL), "found"));
    CHECK(strstr(painter_diag_label(PD_CONNECTING, NULL), "selected") && strstr(painter_diag_label(PD_CONNECTING, NULL), "connecting"));
    CHECK(strstr(painter_diag_label(PD_AUTHORIZING, NULL), "authoriz"));
    CHECK(strstr(painter_diag_label(PD_NOT_AUTHORIZED, NULL), "refused"));
    CHECK(strstr(painter_diag_label(PD_BT_UNAVAILABLE, NULL), "not available"));
    CHECK(strstr(painter_diag_hint(PD_BT_DISABLED), "press B"));
    // labels distinct
    for (int a = PD_BT_UNAVAILABLE; a <= PD_READY; a++)
        for (int b = a + 1; b <= PD_READY; b++) CHECK(strcmp(painter_diag_label(a, NULL), painter_diag_label(b, NULL)) != 0);
}

// ---------------------------------------------------------------- 0.2.1: the switch, from every context
// Pressing B maps to one action; the screen only says ON / OFF after the bring-up / teardown confirmed it.
static void test_switch(void) {
    reset();
    bt_info_t bt = {0};
    char      b[64];
    bt_ui_t   tone;
    // before the role is chosen: OFF -> B -> ON (the BLE task runs the same sequence for every context)
    CHECK(bt_switch_action(&bt) == BT_SWITCH_ON);
    CHECK(strcmp(bt_switch_text(&bt, b, sizeof(b), &tone), "Bluetooth: OFF") == 0 && tone == BT_UI_OFF);
    CHECK(strcmp(bt_switch_hint(&bt), "B: switch on") == 0);
    bt.pending = true;  // request queued, task not started yet: busy, and not yet "ON"
    CHECK(bt_switch_action(&bt) == BT_SWITCH_BUSY);
    CHECK(strcmp(bt_switch_text(&bt, b, sizeof(b), &tone), "Bluetooth: STARTING") == 0 && tone == BT_UI_BUSY);
    CHECK(strcmp(bt_switch_hint(&bt), "please wait") == 0);
    bt.pending = false;
    CHECK(bt_bringup(&bt, &ops) && bt.power == BT_ON);
    CHECK(bt_switch_action(&bt) == BT_SWITCH_OFF);
    CHECK(strcmp(bt_switch_text(&bt, b, sizeof(b), &tone), "Bluetooth: ON") == 0 && tone == BT_UI_OK);
    CHECK(strcmp(bt_switch_hint(&bt), "B: switch off") == 0);
    bt.pending = true;  // OFF queued: not "OFF" until the teardown confirmed it
    CHECK(strcmp(bt_switch_text(&bt, b, sizeof(b), &tone), "Bluetooth: STOPPING") == 0 && bt_switch_action(&bt) == BT_SWITCH_BUSY);
    bt.pending = false;
    CHECK(bt_teardown(&bt, &ops) && bt.power == BT_OFF);
    CHECK(strcmp(bt_switch_text(&bt, b, sizeof(b), &tone), "Bluetooth: OFF") == 0);
    // while a step runs: busy, the step is named
    bt.power = BT_STARTING;
    bt.step  = BTS_CTRL_ENABLE;
    CHECK(bt_switch_action(&bt) == BT_SWITCH_BUSY);
    CHECK(strstr(bt_switch_text(&bt, b, sizeof(b), &tone), "STARTING (") && tone == BT_UI_BUSY);
    bt.power = BT_STOPPING;
    CHECK(bt_switch_action(&bt) == BT_SWITCH_BUSY);
    // a failed start: ERROR with the step; B tries again; recovery works
    reset();
    bt_info_t f = {0};
    fail_at     = BTS_CTRL_ENABLE;
    CHECK(!bt_bringup(&f, &ops));
    CHECK(strstr(bt_switch_text(&f, b, sizeof(b), &tone), "ERROR (") && tone == BT_UI_BAD);
    CHECK(bt_switch_action(&f) == BT_SWITCH_ON && strcmp(bt_switch_hint(&f), "B: try again") == 0);
    fail_at = -1;
    CHECK(bt_bringup(&f, &ops) && f.power == BT_ON);
}

// Repeated ON/OFF: always the same steps, nothing left up, ESP-Hosted (WiFi) initialised exactly once.
static void test_repeated_switching(void) {
    reset();
    bt_info_t bt = {0};
    int hosted = 0, cycles = 25;
    for (int i = 0; i < cycles; i++) {
        calls[0] = 0;
        CHECK(bt_bringup(&bt, &ops) && bt.power == BT_ON && bt.synced);
        if (strstr(calls, "hosted")) hosted++;
        CHECK(strstr(calls, "radio") == NULL || i == 0);
        calls[0] = 0;
        CHECK(bt_teardown(&bt, &ops) && bt.power == BT_OFF && bt.up == 0 && !bt.synced);
        // OFF stops the host and the controller only: no transport call at all
        CHECK(strcmp(calls, "host_stop host_deinit ctrl_disable ctrl_deinit ") == 0);
        CHECK(bt.transport == (BT_TR_RADIO | BT_TR_HOSTED | BT_TR_LINK));
    }
    CHECK(hosted == 1);
    CHECK((int)bt.starts == cycles && lock_depth == 0);
    // a failing step in the middle of the cycles recovers cleanly
    fail_at = BTS_HOST_START;
    CHECK(!bt_bringup(&bt, &ops) && bt.power == BT_FAILED);
    fail_at = -1;
    CHECK(bt_bringup(&bt, &ops) && bt.power == BT_ON);
    CHECK(bt_teardown(&bt, &ops) && bt.up == 0);
}

// The beacon: Bluetooth and advertising are separate facts.
static void test_beacon_phase(void) {
    bt_info_t    bt  = {0};
    beacon_obs_t o   = {.max_conns = 4};
    uint32_t     now = 70000;
    bt_ui_t      tone;
    CHECK(beacon_phase(&bt, &o, now) == BP_BT_OFF);
    bt.pending = true;
    CHECK(beacon_phase(&bt, &o, now) == BP_BT_STARTING);
    bt.pending = false;
    bt.power   = BT_STARTING;
    CHECK(beacon_phase(&bt, &o, now) == BP_BT_STARTING);
    bt.power  = BT_ON;
    bt.synced = true;
    o.services_ok = true;
    CHECK(beacon_phase(&bt, &o, now) == BP_ADV_STARTING);  // controller on is not advertising
    o.adv_checked_ms = now - 100;
    CHECK(beacon_phase(&bt, &o, now) == BP_ADV_STARTING);
    o.adv_active = true;
    CHECK(beacon_phase(&bt, &o, now) == BP_ADV_ACTIVE);
    CHECK(strstr(beacon_phase_label(BP_ADV_ACTIVE, &tone), "Advertising") && tone == BT_UI_OK);
    CHECK(beacon_phase(&bt, &o, now + BEACON_CHECK_STALE_MS + 500) == BP_ADV_STARTING);  // stale proves nothing
    o.adv_active = false;
    o.open_conns = 4;
    CHECK(beacon_phase(&bt, &o, now) == BP_ADV_FULL);
    o.open_conns = 0;
    o.adv_rc     = 5;
    CHECK(beacon_phase(&bt, &o, now) == BP_ERROR);
    o.adv_rc      = 0;
    o.services_ok = false;
    CHECK(beacon_phase(&bt, &o, now) == BP_ERROR);
    bt.power = BT_FAILED;
    CHECK(beacon_phase(&bt, &o, now) == BP_ERROR);
    bt.power = BT_STOPPING;
    CHECK(beacon_phase(&bt, &o, now) == BP_BT_OFF);
    for (int a = BP_BT_OFF; a <= BP_ERROR; a++)
        for (int c = a + 1; c <= BP_ERROR; c++) CHECK(strcmp(beacon_phase_label(a, NULL), beacon_phase_label(c, NULL)) != 0);
    CHECK(strstr(beacon_phase_label(BP_BT_STARTING, NULL), "starting") && strstr(beacon_phase_label(BP_ADV_STARTING, NULL), "advertising starting"));
}

static void test_uptime(void) {
    char b[16];
    bt_format_uptime(754000, b, sizeof(b));
    CHECK(strcmp(b, "12:34") == 0);
    bt_format_uptime(3723000, b, sizeof(b));
    CHECK(strcmp(b, "1:02:03") == 0);
}

int main(void) {
    test_bringup_ok();
    test_ctrl_init_retries();
    test_every_step_fails();
    test_sync_timeout();
    test_teardown_fails();
    test_beacon_service();
    test_painter_diagnosis();
    test_switch();
    test_repeated_switching();
    test_beacon_phase();
    test_uptime();
    printf("%d bluetooth state checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
