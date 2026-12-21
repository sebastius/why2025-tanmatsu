// Shared application state. One instance, protected by app_lock()/app_unlock() because the BLE host task
// and the UI task both touch it. Portable: the desktop preview fills one in and renders it.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cpc/cpc.h"
#include "btstate.h"

// Zone canvas and on-screen layout (720x720 panel). 40x36 cells of 18 px = 720x648: 90% of the screen.
#define ZONE_W     40
#define ZONE_H     36
#define CELL       18
#define HEADER_H   28
#define CANVAS_Y   30
#define SWATCH     24                     // 30 equal square slots x 24 px = 720 px, full width
#define PALETTE_Y  (CANVAS_Y + ZONE_H * CELL + 10)
#define SLOTS      (CPC_PALETTE_SIZE + 1) // 29 rainbow + 1 custom

#define VENUE_CONFIG_VERSION 1
#define PENDING_MAX          64
#define RECENT_CUSTOM        6

typedef enum { ROLE_NONE = 0, ROLE_PAINTER = 1, ROLE_BEACON = 2 } role_t;

typedef enum {
    LINK_STARTING = 0,  // radio coming up
    LINK_SCANNING,      // looking for beacons
    LINK_CONNECTING,
    LINK_CONNECTED,     // GATT link up (authorization separate)
    LINK_ADVERTISING,   // beacon role
    LINK_NO_RADIO,      // BLE could not be started: see message
} link_t;

typedef struct {
    char      venue_id[24];
    char      passphrase[48];
    char      zone[CPC_ZONE_LEN + 1];  // beacon role
    char      nickname[16];            // optional, empty = anonymous (stored only for now)
    uint8_t   select_mode;             // cpc_select_mode_t
    uint32_t  preferred_beacon;
    cpc_rgb_t recent_custom[RECENT_CUSTOM];
    uint8_t   recent_count;
    uint8_t   last_role;
} settings_t;

typedef struct {
    bool      used;
    uint64_t  event_id;
    char      zone[CPC_ZONE_LEN];  // the zone it was drawn in: never sent to another zone's beacon
    uint16_t  x, y;
    uint8_t   op;
    cpc_rgb_t rgb;
    uint8_t   tries;
    uint32_t  sent_ms;  // 0 = not sent on the current link yet
} pending_t;

typedef enum { EDIT_NONE = 0, EDIT_VENUE, EDIT_PASS, EDIT_ZONE, EDIT_NICK, EDIT_HEX } edit_field_t;

typedef enum { SCREEN_ROLE = 0, SCREEN_SETUP, SCREEN_CANVAS, SCREEN_BLUETOOTH, SCREEN_BEACON } screen_t;

// Beacon role: a connected painter as the status screen lists it
#define PEERS_MAX 4
typedef struct {
    uint32_t device_id;  // 0 until it authenticated
    bool     authorized;
    int      rssi;       // dBm, measured on the link; 0 = not measured yet
} peer_t;

typedef struct {
    // identity and configuration
    role_t     role;
    settings_t set;
    uint32_t   device_id;
    uint32_t   venue_token;
    char       version[48];  // "0.1.0 (revision 1)": from the image's esp_app_desc_t and CPC_REVISION

    // canvas shown on screen: painter = beacon truth, beacon = its authority's canvas
    cpc_canvas_t     view;
    cpc_authority_t* authority;  // beacon role only
    pending_t        pending[PENDING_MAX];
    uint32_t         last_seq;    // painter: last sequence number applied from the beacon

    // status line
    link_t   link;
    bool     authorized;
    bool     beacon_trusted;     // painter: beacon proved it knows the venue secret
    char     zone[CPC_ZONE_LEN + 1];
    uint32_t beacon_id;          // painter: connected beacon; beacon: own id
    int      rssi;
    int      painters;           // beacon: authorized connections
    uint32_t accepted, rejected; // counters for the status line
    char     message[96];
    uint32_t message_until_ms;

    // Bluetooth (0.1.1): written by the BLE task and the role code, read by the screens (all under the lock)
    bt_info_t     bt;
    beacon_obs_t  bobs;              // beacon: service registered, advertising confirmed, connections
    peer_t        peers[PEERS_MAX];  // beacon: connected painters
    int           peers_n;
    painter_obs_t pobs;              // painter: scanner, beacons heard, refusals
    char          detect_hint[72];   // painter: why a heard beacon is not connected (yet)
    char          reject_reason[72]; // painter: what the beacon said when it refused us

    // UI
    screen_t     screen;
    screen_t     back_screen;   // where Esc returns from the Bluetooth / beacon status screens
    int          role_sel;      // 0 painter, 1 beacon
    int          setup_sel;
    int          cx, cy;        // cursor cell
    int          sel;           // selected slot 0..SLOTS-1 (last = custom)
    cpc_rgb_t    palette[CPC_PALETTE_SIZE];
    cpc_rgb_t    custom;
    bool         erase_mode;
    bool         menu_open;
    int          menu_sel;
    bool         list_open;     // manual beacon list
    int          list_sel;
    edit_field_t edit;          // text editor overlay
    char         edit_buf[64];
    uint32_t     now_ms;
} app_t;

extern app_t app;

void app_lock(void);
void app_unlock(void);

// Shown in the status line for a few seconds.
void app_message(const char* fmt, ...);

// Selected colour (palette slot or custom).
cpc_rgb_t app_selected_colour(const app_t* a);

// Rendering (view.c, portable)
void view_draw(const app_t* a);

// Menu entries (view.c / ui.c agree on these)
typedef enum {
    MENU_ERASE = 0,
    MENU_CHOOSE_BEACON,
    MENU_MODE,
    MENU_PREFER_THIS,
    MENU_RESYNC,
    MENU_CLEAR_CUSTOM,
    MENU_BLUETOOTH,
    MENU_STATUS,
    MENU_EXPORT,
    MENU_EXIT,
    MENU_COUNT
} menu_item_t;
const char* view_menu_label(const app_t* a, int item, char* buf, int len);

// Setup entries
typedef enum { SETUP_VENUE = 0, SETUP_PASS, SETUP_ZONE, SETUP_NICK, SETUP_MODE, SETUP_BACK, SETUP_COUNT } setup_item_t;

// Beacon list for the manual-selection overlay, filled by the painter BLE code (under the lock)
#define LIST_MAX 8
typedef struct {
    uint32_t beacon_id;
    char     zone[CPC_ZONE_LEN + 1];
    int      rssi;
} list_entry_t;
extern list_entry_t app_list[LIST_MAX];
extern int          app_list_n;
