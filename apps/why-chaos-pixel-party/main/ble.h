// CPC over BLE: one GATT service on the beacon (peripheral), used by painters (central).
// See docs/BLE_GATT.md for the byte layouts.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cpc/cpc.h"

// 128-bit UUIDs 5c1d000X-0f0e-4c9a-a3e2-7c9d5a6b2e10 (written little-endian for NimBLE's BLE_UUID128_INIT).
#define CPC_UUID128(x) \
    BLE_UUID128_INIT(0x10, 0x2e, 0x6b, 0x5a, 0x9d, 0x7c, 0xe2, 0xa3, 0x9a, 0x4c, 0x0e, 0x0f, (x), 0x00, 0x1d, 0x5c)

#define CPC_UUID_SERVICE   0x01
#define CPC_UUID_INFO      0x02  // read: zone metadata
#define CPC_UUID_CHALLENGE 0x03  // read: fresh 16-byte nonce for this connection
#define CPC_UUID_AUTH      0x04  // write: auth request; read: result + beacon proof
#define CPC_UUID_SNAPSHOT  0x05  // write: u16 offset; read: chunk at that offset
#define CPC_UUID_EVENT     0x06  // write: one signed drawing event
#define CPC_UUID_NOTIFY    0x07  // notify: acks and accepted pixels

#define CPC_INFO_LEN 25
// INFO: major minor | venue_token(4) | config_version(2) | zone(4) | w(2) h(2) | beacon_id(4) | head_seq(4) | flags

#define CPC_AUTH_RESULT_LEN (1 + 2 + CPC_AUTH_PROOF_LEN)  // status | ttl seconds | beacon proof

#define CPC_SNAP_CHUNK 200  // data bytes per snapshot read; header is offset(2) total(2)

#define CPC_SESSION_TTL_S 600  // authorization lasts 10 minutes, then the painter authenticates again

// NOTIFY message types
#define CPC_N_ACK   0x01  // type | event_id(8) | seq(4) | status(1)                         = 14
#define CPC_N_PIXEL 0x02  // type | seq(4) | x(2) y(2) | r g b | device_id(4)                 = 16
#define CPC_N_ACK_LEN   14
#define CPC_N_PIXEL_LEN 16

// Radio bring-up shared by both roles (ESP-Hosted on the C6, NimBLE host on the P4). It runs in its own task
// (btstate.c sequence): app.bt always says which step is running, failed, or that Bluetooth is ON / OFF.
//
// 0.2.1: the BLE task exists from the start of the app (ble_init), so Bluetooth can be switched before a role is
// chosen. The beacon's GATT service is registered at every start, whatever the role (NimBLE only accepts services
// before the host starts); it is only reachable while the beacon advertises. The role is attached later
// (ble_set_role): if the host is already in sync, the role's on_sync runs at once. See docs/BLUETOOTH_ARCHITECTURE.md.
typedef struct {
    void (*on_sync)(void);  // host and controller in sync (NimBLE host task, or the caller of ble_set_role)
    void (*on_stop)(void);  // Bluetooth is being switched off: forget links, stop using NimBLE
} ble_role_t;
void    ble_init(void);                      // once, at app start: BLE task and request queue (no radio yet)
void    ble_set_role(const ble_role_t* role); // once, when the role starts
void    ble_request(bool on);                // asynchronous: switch on (also: retry after a failure) / off;
                                             // marks app.bt.pending until the BLE task has handled it
bool    ble_ready(void);                     // ON and synced: NimBLE may be used
bool    ble_host_synced(void);               // host synced (already true inside the sync callback, before ON)
uint8_t ble_own_addr_type(void);

// Beacon role
int  beacon_register_services(void);  // GATT service + device name; the BLE task calls it at every start
void beacon_start(void);
void beacon_local_paint(int x, int y, cpc_rgb_t rgb, uint8_t op);  // the beacon's own badge draws too
void beacon_tick(uint32_t now_ms);                                  // persistence, status checks (UI task)

// Painter role
void painter_start(void);
void painter_paint(int x, int y, cpc_rgb_t rgb, uint8_t op);
void painter_resync(void);
void painter_choose(uint32_t beacon_id);  // manual selection
void painter_tick(uint32_t now_ms);       // refresh the beacon list for the UI (UI task)
