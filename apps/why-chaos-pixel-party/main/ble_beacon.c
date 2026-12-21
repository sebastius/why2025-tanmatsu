// Beacon role: BLE peripheral that advertises its zone and is the authority for that zone's canvas.
// Painters connect, authenticate with challenge-response, fetch the snapshot and write signed events.
// The beacon validates every write, gives it a sequence number, acknowledges it and tells the other
// connected painters. The canvas, sequence counter and duplicate memory are saved to /int.
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "services/gap/ble_svc_gap.h"

#include "app.h"
#include "ble.h"
#include "store.h"

static const char* TAG = "cpc-beacon";

#define MAX_CONNS 4  // CONFIG_BT_NIMBLE_MAX_CONNECTIONS

typedef struct {
    bool     used;
    uint16_t handle;
    uint8_t  nonce[CPC_NONCE_LEN];
    bool     nonce_valid;
    bool     authorized;
    uint32_t device_id;
    uint8_t  session_key[32];
    uint32_t expires_ms;
    uint16_t snap_off;
    bool     subscribed;
    uint8_t  auth_result[CPC_AUTH_RESULT_LEN];
    int8_t   rssi;  // measured on the link (beacon_tick), 0 = not yet
} conn_t;

typedef struct {
    uint16_t conn;     // BLE_HS_CONN_HANDLE_NONE: every authorized, subscribed painter except `exclude`
    uint16_t exclude;
    uint8_t  len;
    uint8_t  data[16];
} note_t;

static conn_t           conns[MAX_CONNS];
static cpc_authority_t* auth;  // == app.authority, in PSRAM
static uint8_t          venue_secret[32];
static uint8_t          mfg[CPC_ADV_MFG_LEN];
static QueueHandle_t    notes;
static uint16_t         h_info, h_chal, h_auth, h_snap, h_event, h_notify;
static bool             dirty;
static uint32_t         local_counter;
static uint32_t         boot_nonce;
static int              gap_event(struct ble_gap_event* ev, void* arg);

// Accepted events waiting to be appended to the event log on /int
#define LOG_RING 128
static cpc_event_t log_ring[LOG_RING];
static int         log_n;
static bool        log_overflow;

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static conn_t* conn_find(uint16_t h) {
    for (int i = 0; i < MAX_CONNS; i++)
        if (conns[i].used && conns[i].handle == h) return &conns[i];
    return NULL;
}

static void count_painters(void) {
    int n = 0;
    for (int i = 0; i < MAX_CONNS; i++)
        if (conns[i].used && conns[i].authorized) n++;
    app.painters = n;
}

static void queue_note(uint16_t conn, uint16_t exclude, const uint8_t* d, uint8_t len) {
    note_t n = {.conn = conn, .exclude = exclude, .len = len};
    memcpy(n.data, d, len);
    if (xQueueSend(notes, &n, 0) != pdTRUE) ESP_LOGW(TAG, "notify queue full");
}

static void notify_pixel(const cpc_event_t* e, uint32_t seq, uint16_t exclude) {
    uint8_t p[CPC_N_PIXEL_LEN];
    p[0]          = CPC_N_PIXEL;
    cpc_put32(p + 1, seq);
    cpc_put16(p + 5, e->x);
    cpc_put16(p + 7, e->y);
    cpc_rgb_t c = e->op == CPC_OP_ERASE ? CPC_BACKGROUND : e->rgb;
    p[9]        = CPC_R(c);
    p[10]       = CPC_G(c);
    p[11]       = CPC_B(c);
    cpc_put32(p + 12, e->device_id);
    queue_note(BLE_HS_CONN_HANDLE_NONE, exclude, p, sizeof(p));
}

static void log_accepted(const cpc_event_t* e, uint32_t seq) {
    if (log_n < LOG_RING) {
        log_ring[log_n]     = *e;
        log_ring[log_n].seq = seq;
        log_n++;
    } else {
        log_overflow = true;  // more than LOG_RING events in 0.5 s: the next snapshot covers them
    }
    dirty = true;
}

// Sends the queued notifications outside the BLE callbacks.
static void notify_task(void* arg) {
    note_t n;
    for (;;) {
        if (xQueueReceive(notes, &n, portMAX_DELAY) != pdTRUE) continue;
        uint16_t targets[MAX_CONNS];
        int      count = 0;
        app_lock();
        uint32_t now = now_ms();
        for (int i = 0; i < MAX_CONNS; i++) {
            conn_t* c = &conns[i];
            if (!c->used || !c->subscribed) continue;
            if (n.conn != BLE_HS_CONN_HANDLE_NONE ? c->handle == n.conn
                                                   : (c->authorized && (int32_t)(c->expires_ms - now) > 0 &&
                                                      c->handle != n.exclude))
                targets[count++] = c->handle;
        }
        app_unlock();
        for (int i = 0; i < count; i++) {
            struct os_mbuf* om = ble_hs_mbuf_from_flat(n.data, n.len);
            if (!om) continue;
            int rc = ble_gatts_notify_custom(targets[i], h_notify, om);  // frees om
            if (rc) ESP_LOGW(TAG, "notify to %u failed: %d", targets[i], rc);
        }
    }
}

// ---------------------------------------------------------------- GATT access
static int read_flat(struct ble_gatt_access_ctxt* ctxt, uint8_t* buf, uint16_t cap, uint16_t* len) {
    return ble_hs_mbuf_to_flat(ctxt->om, buf, cap, len);
}

static void build_info(uint8_t o[CPC_INFO_LEN]) {
    o[0] = CPC_PROTO_MAJOR;
    o[1] = CPC_PROTO_MINOR;
    cpc_put32(o + 2, auth->venue_token);
    cpc_put16(o + 6, auth->config_version);
    memcpy(o + 8, auth->zone, CPC_ZONE_LEN);
    cpc_put16(o + 12, auth->canvas.w);
    cpc_put16(o + 14, auth->canvas.h);
    cpc_put32(o + 16, app.beacon_id);
    cpc_put32(o + 20, auth->head_seq);
    o[24] = CPC_ADV_FLAG_OPEN;
}

static void handle_auth(conn_t* c, const uint8_t* buf, uint16_t len) {
    uint8_t  status = CPC_REJ_UNAUTH, mac[32], dk[32];
    uint8_t  proof[CPC_AUTH_PROOF_LEN] = {0};
    uint32_t device_id                 = 0;
    cpc_auth_ctx_t ctx                 = {.beacon_id = app.beacon_id};
    memcpy(ctx.zone, auth->zone, CPC_ZONE_LEN);
    if (c->nonce_valid && cpc_auth_parse(buf, len, &device_id, ctx.painter_nonce, mac)) {
        memcpy(ctx.beacon_nonce, c->nonce, CPC_NONCE_LEN);
        ctx.device_id = device_id;
        cpc_device_key(venue_secret, device_id, dk);
        if (cpc_auth_check(&ctx, dk, mac)) {
            status        = CPC_ACCEPTED;
            c->authorized = true;
            c->device_id  = device_id;
            c->expires_ms = now_ms() + CPC_SESSION_TTL_S * 1000u;
            cpc_session_key(&ctx, dk, c->session_key);
            cpc_auth_beacon_proof(&ctx, dk, proof);
        }
    }
    c->nonce_valid = false;  // every challenge is used once: no replay
    if (status != CPC_ACCEPTED) c->authorized = false;
    c->auth_result[0] = status;
    cpc_put16(c->auth_result + 1, status == CPC_ACCEPTED ? CPC_SESSION_TTL_S : 0);
    memcpy(c->auth_result + 3, proof, CPC_AUTH_PROOF_LEN);
    count_painters();
    if (status == CPC_ACCEPTED) {
        app_message("painter %08lX authorized", (unsigned long)device_id);
    } else {
        app_message("painter rejected (wrong venue passphrase?)");
    }
}

static void handle_event(conn_t* c, const uint8_t* buf, uint16_t len) {
    cpc_event_t  e;
    uint32_t     seq    = 0;
    cpc_status_t status;
    bool         ok_len = cpc_event_decode(buf, len, &e);
    if (!ok_len) {
        status = CPC_REJ_MALFORMED;
        memset(&e, 0, sizeof(e));
        if (len >= 20) e.event_id = cpc_get64(buf + 12);
    } else if (!c->authorized || (int32_t)(c->expires_ms - now_ms()) <= 0) {
        c->authorized = false;
        status        = CPC_REJ_UNAUTH;
    } else if (e.device_id != c->device_id || !cpc_event_verify(&e, c->session_key)) {
        status = CPC_REJ_MAC;
    } else {
        status = cpc_authority_apply(auth, &e, &seq);
    }
    uint8_t a[CPC_N_ACK_LEN];
    a[0] = CPC_N_ACK;
    cpc_put64(a + 1, e.event_id);
    cpc_put32(a + 9, seq);
    a[13] = (uint8_t)status;
    queue_note(c->handle, 0, a, sizeof(a));
    if (status == CPC_ACCEPTED) {
        app.accepted++;
        log_accepted(&e, seq);
        notify_pixel(&e, seq, c->handle);
    } else if (status != CPC_DUPLICATE) {
        app.rejected++;
    }
    count_painters();
}

static int access_cb(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt* ctxt, void* arg) {
    int rc = 0;
    app_lock();
    conn_t* c = conn_find(conn_handle);
    if (!c) {
        app_unlock();
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t  buf[64];
    uint16_t len = 0;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (attr_handle == h_info) {
            uint8_t o[CPC_INFO_LEN];
            build_info(o);
            rc = os_mbuf_append(ctxt->om, o, sizeof(o)) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
        } else if (attr_handle == h_chal) {
            esp_fill_random(c->nonce, CPC_NONCE_LEN);
            c->nonce_valid = true;
            rc = os_mbuf_append(ctxt->om, c->nonce, CPC_NONCE_LEN) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
        } else if (attr_handle == h_auth) {
            rc = os_mbuf_append(ctxt->om, c->auth_result, CPC_AUTH_RESULT_LEN) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
        } else if (attr_handle == h_snap) {
            if (!c->authorized) {
                rc = BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
            } else {
                uint16_t total = (uint16_t)cpc_canvas_bytes(&auth->canvas);
                uint16_t mtu   = ble_att_mtu(conn_handle);
                int      room  = (int)mtu - 1 - 4;
                if (room > CPC_SNAP_CHUNK) room = CPC_SNAP_CHUNK;
                if (room < 1) room = 1;
                uint16_t off = c->snap_off > total ? total : c->snap_off;
                uint16_t n   = (uint16_t)((total - off) < room ? (total - off) : room);
                uint8_t  hdr[4];
                cpc_put16(hdr, off);
                cpc_put16(hdr + 2, total);
                rc = (os_mbuf_append(ctxt->om, hdr, 4) || os_mbuf_append(ctxt->om, auth->canvas.px + off, n))
                         ? BLE_ATT_ERR_INSUFFICIENT_RES
                         : 0;
            }
        } else {
            rc = BLE_ATT_ERR_UNLIKELY;
        }
    } else if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        if (read_flat(ctxt, buf, sizeof(buf), &len) != 0) {
            rc = BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        } else if (attr_handle == h_auth) {
            if (len != CPC_AUTH_REQ_LEN) rc = BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            else handle_auth(c, buf, len);
        } else if (attr_handle == h_snap) {
            if (len != 2) rc = BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            else c->snap_off = cpc_get16(buf);
        } else if (attr_handle == h_event) {
            handle_event(c, buf, len);  // the answer comes as a notification (ACK), also for rejections
        } else {
            rc = BLE_ATT_ERR_UNLIKELY;
        }
    }
    app_unlock();
    return rc;
}

static const ble_uuid128_t u_svc = CPC_UUID128(CPC_UUID_SERVICE), u_info = CPC_UUID128(CPC_UUID_INFO),
                           u_chal = CPC_UUID128(CPC_UUID_CHALLENGE), u_auth = CPC_UUID128(CPC_UUID_AUTH),
                           u_snap = CPC_UUID128(CPC_UUID_SNAPSHOT), u_event = CPC_UUID128(CPC_UUID_EVENT),
                           u_notify = CPC_UUID128(CPC_UUID_NOTIFY);

static const struct ble_gatt_svc_def services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &u_svc.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {.uuid = &u_info.u, .access_cb = access_cb, .flags = BLE_GATT_CHR_F_READ, .val_handle = &h_info},
                {.uuid = &u_chal.u, .access_cb = access_cb, .flags = BLE_GATT_CHR_F_READ, .val_handle = &h_chal},
                {.uuid       = &u_auth.u,
                 .access_cb  = access_cb,
                 .flags      = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
                 .val_handle = &h_auth},
                {.uuid       = &u_snap.u,
                 .access_cb  = access_cb,
                 .flags      = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
                 .val_handle = &h_snap},
                {.uuid = &u_event.u, .access_cb = access_cb, .flags = BLE_GATT_CHR_F_WRITE, .val_handle = &h_event},
                {.uuid = &u_notify.u, .access_cb = access_cb, .flags = BLE_GATT_CHR_F_NOTIFY, .val_handle = &h_notify},
                {0},
            },
    },
    {0},
};

// ---------------------------------------------------------------- advertising and GAP
static int open_conns(void) {
    int open = 0;
    for (int i = 0; i < MAX_CONNS; i++)
        if (conns[i].used) open++;
    return open;
}

// Starts advertising if allowed and not running. The result is recorded; the status screen only says ACTIVE
// after beacon_tick read ble_gap_adv_active() back from NimBLE.
static void advertise(void) {
    // host synced: also from the sync callback itself, before the BLE task has reported ON. While Bluetooth is
    // being switched off the flag is already false, so nothing is started on a stopping host.
    if (!ble_host_synced() || ble_gap_adv_active()) return;
    app_lock();
    int open = open_conns();
    app_unlock();
    if (open >= MAX_CONNS) return;  // full: stay silent until someone leaves
    struct ble_hs_adv_fields f = {0};
    f.flags                    = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.mfg_data                 = mfg;
    f.mfg_data_len             = CPC_ADV_MFG_LEN;
    int rc                     = ble_gap_adv_set_fields(&f);
    if (rc == 0) {
        struct ble_gap_adv_params p = {0};
        p.conn_mode                 = BLE_GAP_CONN_MODE_UND;
        p.disc_mode                 = BLE_GAP_DISC_MODE_GEN;
        p.itvl_min                  = 160;  // 100 ms (units of 0.625 ms)
        p.itvl_max                  = 240;  // 150 ms
        rc = ble_gap_adv_start(ble_own_addr_type(), NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
        if (rc == BLE_HS_EALREADY) rc = 0;
    }
    app_lock();
    app.bobs.adv_rc = rc;
    if (rc == 0) app.link = LINK_ADVERTISING;
    app_unlock();
    if (rc) {
        ESP_LOGE(TAG, "advertising failed: %d", rc);
        app_message("BLE advertising failed (%d)", rc);
    }
}

static int gap_event(struct ble_gap_event* ev, void* arg) {
    switch (ev->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (ev->connect.status == 0) {
                app_lock();
                for (int i = 0; i < MAX_CONNS; i++) {
                    if (!conns[i].used) {
                        memset(&conns[i], 0, sizeof(conns[i]));
                        conns[i].used   = true;
                        conns[i].handle = ev->connect.conn_handle;
                        break;
                    }
                }
                app_unlock();
                ESP_LOGI(TAG, "painter connected (handle %u)", ev->connect.conn_handle);
            }
            advertise();  // keep advertising for the next painter
            break;
        case BLE_GAP_EVENT_DISCONNECT: {
            app_lock();
            conn_t* c = conn_find(ev->disconnect.conn.conn_handle);
            if (c) c->used = false;
            count_painters();
            app_unlock();
            ESP_LOGI(TAG, "painter left (reason 0x%x)", ev->disconnect.reason);
            advertise();
            break;
        }
        case BLE_GAP_EVENT_ADV_COMPLETE: advertise(); break;
        case BLE_GAP_EVENT_SUBSCRIBE:
            if (ev->subscribe.attr_handle == h_notify) {
                app_lock();
                conn_t* c = conn_find(ev->subscribe.conn_handle);
                if (c) c->subscribed = ev->subscribe.cur_notify;
                app_unlock();
            }
            break;
        case BLE_GAP_EVENT_MTU:
            ESP_LOGI(TAG, "MTU %u on %u", ev->mtu.value, ev->mtu.conn_handle);
            break;
        default: break;
    }
    return 0;
}

// Called by the BLE task at every Bluetooth start, whatever the role (ble_common.c p_services).
int beacon_register_services(void) {
    int rc = ble_gatts_count_cfg(services);
    if (rc == 0) rc = ble_gatts_add_svcs(services);
    if (rc) ESP_LOGE(TAG, "GATT registration failed: %d", rc);
    char name[16];
    snprintf(name, sizeof(name), "CPC-%s", app.set.zone);
    ble_svc_gap_device_name_set(name);
    app_lock();
    app.bobs.services_ok = rc == 0;
    app_unlock();
    return rc;
}

static void on_sync(void) { advertise(); }

// Bluetooth goes off: every link ends with the host. Forget them so nothing is sent on a dead handle.
static void on_stop(void) {
    app_lock();
    memset(conns, 0, sizeof(conns));
    app.painters          = 0;
    app.peers_n           = 0;
    app.bobs.adv_active   = false;
    app.bobs.open_conns   = 0;
    app.bobs.services_ok  = false;
    app.bobs.adv_checked_ms = 0;
    app.link              = LINK_STARTING;
    app_unlock();
}

// ---------------------------------------------------------------- start, local drawing, persistence
void beacon_start(void) {
    boot_nonce = esp_random();
    auth = heap_caps_calloc(1, sizeof(cpc_authority_t), MALLOC_CAP_SPIRAM);
    if (!auth) {
        app_message("out of memory");
        return;
    }
    cpc_venue_secret(app.set.passphrase, venue_secret);
    cpc_zone_set(app.zone, app.set.zone);  // normalised (upper case)
    app.zone[CPC_ZONE_LEN] = 0;
    // The saved canvas of this venue and zone, if any; a mismatch never overwrites another zone's file.
    if (!store_load_zone(app.venue_token, app.zone, auth) || auth->venue_token != app.venue_token ||
        auth->config_version != VENUE_CONFIG_VERSION || memcmp(auth->zone, app.zone, CPC_ZONE_LEN) != 0 ||
        auth->canvas.w != ZONE_W || auth->canvas.h != ZONE_H) {
        cpc_authority_init(auth, app.zone, app.venue_token, VENUE_CONFIG_VERSION, ZONE_W, ZONE_H);
    }
    // events accepted after the last snapshot (power cut between snapshots)
    int replayed = store_replay_log(app.venue_token, app.zone, auth);
    if (replayed) {
        ESP_LOGI(TAG, "replayed %d logged events, head seq %lu", replayed, (unsigned long)auth->head_seq);
        dirty = true;  // fold them into a snapshot soon
    }
    app_lock();
    app.authority = auth;
    app.beacon_id = app.device_id;
    app_unlock();
    cpc_adv_t adv = {.proto_major = CPC_PROTO_MAJOR, .proto_minor = CPC_PROTO_MINOR, .venue_token = app.venue_token,
                     .beacon_id = app.beacon_id, .flags = CPC_ADV_FLAG_OPEN};
    memcpy(adv.zone, auth->zone, CPC_ZONE_LEN);
    cpc_adv_encode(&adv, mfg);

    notes = xQueueCreate(32, sizeof(note_t));
    xTaskCreatePinnedToCore(notify_task, "cpc-notify", 4096, NULL, 5, NULL, 1);
    app_lock();
    app.bobs.max_conns = MAX_CONNS;
    app_unlock();
    char name[16];
    snprintf(name, sizeof(name), "CPC-%s", app.set.zone);  // zone may have changed in Setup since Bluetooth started
    ble_svc_gap_device_name_set(name);
    const ble_role_t r = {.on_sync = on_sync, .on_stop = on_stop};
    ble_set_role(&r);  // Bluetooth already on (switched on before the role): advertising starts now
    app_lock();
    bt_power_t p = app.bt.power;
    bool pending = app.bt.pending;
    app_unlock();
    if (!pending && (p == BT_OFF || p == BT_FAILED)) ble_request(true);  // a beacon needs Bluetooth: switch it on
}

void beacon_local_paint(int x, int y, cpc_rgb_t rgb, uint8_t op) {
    if (!auth) return;
    cpc_event_t e = {.proto_major = CPC_PROTO_MAJOR, .op = op, .config_version = auth->config_version,
                     .venue_token = auth->venue_token, .device_id = app.device_id, .x = (uint16_t)x,
                     .y = (uint16_t)y, .rgb = rgb};
    memcpy(e.zone, auth->zone, CPC_ZONE_LEN);
    e.event_id   = ((uint64_t)boot_nonce << 32) | ++local_counter;
    uint32_t seq = 0;
    app_lock();
    if (cpc_authority_apply(auth, &e, &seq) == CPC_ACCEPTED) {
        log_accepted(&e, seq);
        if (notes) notify_pixel(&e, seq, BLE_HS_CONN_HANDLE_NONE);
    }
    app_unlock();
}

// Every UI tick (0.5 s): accepted events go to the log on /int at once (44 bytes each, synced), so an
// acknowledged pixel survives a power cut. Every 10 s with changes: a full snapshot, then the log is cleared.
// Status checks for the Beacon Status screen (UI task, every 0.5 s): advertising as NimBLE reports it, the
// connected painters and their signal strength on the link. Restarts advertising if it stopped unexpectedly.
static void status_tick(uint32_t now) {
    static uint32_t last_rssi, last_retry;
    bool            ready = ble_ready();
    bool            adv   = ready && ble_gap_adv_active();  // NimBLE's own state (atomic read)
    app_lock();
    int open = open_conns();
    app.bobs.open_conns = open;
    if (ready) {
        app.bobs.adv_active     = adv;
        app.bobs.adv_checked_ms = now ? now : 1;
    } else {
        app.bobs.adv_active = false;
    }
    bool measure = ready && now - last_rssi >= 2000;
    if (measure) last_rssi = now;
    uint16_t handles[MAX_CONNS];
    int      nh = 0;
    for (int i = 0; i < MAX_CONNS; i++)
        if (conns[i].used) handles[nh++] = conns[i].handle;
    app_unlock();
    int8_t rssi[MAX_CONNS] = {0};
    for (int i = 0; measure && i < nh; i++)
        if (ble_gap_conn_rssi(handles[i], &rssi[i]) != 0) rssi[i] = 0;
    app_lock();
    if (measure)
        for (int i = 0; i < nh; i++) {
            conn_t* c = conn_find(handles[i]);
            if (c) c->rssi = rssi[i];
        }
    app.peers_n = 0;
    for (int i = 0; i < MAX_CONNS && app.peers_n < PEERS_MAX; i++)
        if (conns[i].used)
            app.peers[app.peers_n++] = (peer_t){.device_id = conns[i].authorized ? conns[i].device_id : 0,
                                                 .authorized = conns[i].authorized, .rssi = conns[i].rssi};
    app_unlock();
    if (ready && !adv && open < MAX_CONNS && now - last_retry >= 3000) {
        last_retry = now;
        advertise();
    }
}

void beacon_tick(uint32_t now) {
    static uint32_t    last_snapshot;
    static uint8_t*    blob;
    static cpc_event_t pending_log[LOG_RING];
    status_tick(now);
    if (!auth) return;
    if (!blob) blob = heap_caps_malloc(16 * 1024, MALLOC_CAP_SPIRAM);
    if (!blob) return;
    bool   snapshot = dirty && (now - last_snapshot >= 10000 || log_overflow);
    size_t n        = 0;
    app_lock();
    int ln = log_n;
    memcpy(pending_log, log_ring, sizeof(cpc_event_t) * ln);
    log_n = 0;
    if (snapshot) {
        n            = cpc_authority_save(auth, blob, 16 * 1024);  // contains every event logged so far
        dirty        = false;
        log_overflow = false;
    }
    app_unlock();
    if (ln) store_append_log(app.venue_token, app.zone, pending_log, ln);
    if (snapshot) {
        last_snapshot = now;
        if (n && store_save_zone(app.venue_token, app.zone, blob, n)) store_clear_log(app.venue_token, app.zone);
    }
}
