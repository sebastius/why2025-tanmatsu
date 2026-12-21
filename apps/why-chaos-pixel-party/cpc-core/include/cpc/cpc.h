// CPC core: hardware-independent canvas, colours, drawing events, beacon authority,
// authentication helpers, advertisement codec and beacon selection.
//
// Pure C99, no allocation, no OS calls. Runs in desktop tests and on the badge.
// Time is always passed in by the caller (milliseconds, monotonic); the core never
// reads a wall clock, and event ordering never depends on one.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------- protocol version
#define CPC_PROTO_MAJOR 1
#define CPC_PROTO_MINOR 0

// ---------------------------------------------------------------- canvas
#define CPC_MAX_W 64
#define CPC_MAX_H 64
#define CPC_ZONE_LEN 4  // zone IDs such as "D2", "B12"; NUL-padded, not necessarily NUL-terminated

typedef uint32_t cpc_rgb_t;  // 0x00RRGGBB, full 24-bit colour

#define CPC_RGB(r, g, b) ((cpc_rgb_t)(((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b)))
#define CPC_R(c)         ((uint8_t)((c) >> 16))
#define CPC_G(c)         ((uint8_t)((c) >> 8))
#define CPC_B(c)         ((uint8_t)(c))
#define CPC_BACKGROUND   CPC_RGB(0xFF, 0xFF, 0xFF)  // what "erase" paints

typedef struct {
    uint16_t w, h;
    uint8_t  px[CPC_MAX_W * CPC_MAX_H * 3];  // row-major RGB triplets
} cpc_canvas_t;

bool      cpc_canvas_init(cpc_canvas_t* c, uint16_t w, uint16_t h, cpc_rgb_t fill);
bool      cpc_canvas_in_bounds(const cpc_canvas_t* c, int x, int y);
cpc_rgb_t cpc_canvas_get(const cpc_canvas_t* c, int x, int y);
bool      cpc_canvas_set(cpc_canvas_t* c, int x, int y, cpc_rgb_t rgb);
size_t    cpc_canvas_bytes(const cpc_canvas_t* c);  // w*h*3: the snapshot payload size

// ---------------------------------------------------------------- colours
#define CPC_PALETTE_SIZE 29  // rainbow strip; the 30th bottom slot is the custom colour

void cpc_palette_default(cpc_rgb_t out[CPC_PALETTE_SIZE]);
bool cpc_parse_hex(const char* s, cpc_rgb_t* out);    // "#RRGGBB" (also without '#'), case-insensitive
void cpc_format_hex(cpc_rgb_t c, char out[8]);        // "#RRGGBB"
uint16_t cpc_rgb_to_565(cpc_rgb_t c);

// ---------------------------------------------------------------- drawing events
typedef enum { CPC_OP_PAINT = 1, CPC_OP_ERASE = 2 } cpc_op_t;

typedef struct {
    uint8_t   proto_major;
    uint8_t   op;               // cpc_op_t
    uint16_t  config_version;   // venue configuration version
    uint32_t  venue_token;      // short public venue identifier
    char      zone[CPC_ZONE_LEN];
    uint64_t  event_id;         // unique per event: (boot nonce << 32) | per-boot counter, chosen by the painter
    uint32_t  device_id;        // painter identity reference
    uint32_t  seq;              // 0 from the painter; assigned by the authoritative beacon
    uint16_t  x, y;
    cpc_rgb_t rgb;
    uint8_t   mac[8];           // truncated HMAC-SHA256 with the session key over the event (seq zeroed)
} cpc_event_t;

#define CPC_EVENT_WIRE_SIZE 44

void cpc_event_encode(const cpc_event_t* e, uint8_t out[CPC_EVENT_WIRE_SIZE]);
bool cpc_event_decode(const uint8_t* in, size_t len, cpc_event_t* e);
void cpc_event_sign(cpc_event_t* e, const uint8_t session_key[32]);
bool cpc_event_verify(const cpc_event_t* e, const uint8_t session_key[32]);

// ---------------------------------------------------------------- beacon authority (one zone)
typedef enum {
    CPC_ACCEPTED       = 0,
    CPC_DUPLICATE      = 1,  // already accepted earlier: idempotent, seq is the original one
    CPC_REJ_BOUNDS     = 2,
    CPC_REJ_UNAUTH     = 3,
    CPC_REJ_MAC        = 4,
    CPC_REJ_ZONE       = 5,  // wrong venue, config version or zone
    CPC_REJ_MALFORMED  = 6,
} cpc_status_t;

#define CPC_RECENT_IDS 512

typedef struct {
    uint64_t event_id;
    uint32_t seq;
} cpc_recent_t;

typedef struct {
    cpc_canvas_t canvas;
    char         zone[CPC_ZONE_LEN];
    uint32_t     venue_token;
    uint16_t     config_version;
    uint32_t     head_seq;  // last assigned sequence number (per authority/zone)
    uint16_t     recent_count;
    uint16_t     recent_next;
    cpc_recent_t recent[CPC_RECENT_IDS];  // ring for duplicate suppression
} cpc_authority_t;

void         cpc_authority_init(cpc_authority_t* a, const char* zone, uint32_t venue_token, uint16_t config_version,
                                uint16_t w, uint16_t h);
// Validates and applies one event (MAC already checked by the caller). On CPC_ACCEPTED or CPC_DUPLICATE,
// *out_seq is the event's sequence number.
cpc_status_t cpc_authority_apply(cpc_authority_t* a, const cpc_event_t* e, uint32_t* out_seq);

// Re-applies an event from the beacon's own log after a restart (its seq already assigned). Only the next
// sequence number is taken, so replaying a log twice, or a log older than the snapshot, changes nothing.
bool cpc_authority_replay(cpc_authority_t* a, const cpc_event_t* e);

// Persistence: a self-checking blob (magic, version, CRC32). Returns bytes written / false on any mismatch.
size_t cpc_authority_save_size(const cpc_authority_t* a);
size_t cpc_authority_save(const cpc_authority_t* a, uint8_t* out, size_t cap);
bool   cpc_authority_load(cpc_authority_t* a, const uint8_t* in, size_t len);

// ---------------------------------------------------------------- crypto helpers
void     cpc_sha256(const uint8_t* data, size_t len, uint8_t out[32]);
void     cpc_hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* msg, size_t msg_len, uint8_t out[32]);
uint32_t cpc_crc32(const uint8_t* data, size_t len);
bool     cpc_ct_equal(const uint8_t* a, const uint8_t* b, size_t n);  // constant time

// Credentials (prototype scheme, see docs/SECURITY.md):
//   venue_secret = SHA256(passphrase)            -- held by beacons
//   device_key   = HMAC(venue_secret, "CPC-DEV-1" | device_id)   -- individual per painter
//   session_key  = HMAC(device_key, "CPC-SESS-1" | beacon_nonce | painter_nonce)
void     cpc_venue_secret(const char* passphrase, uint8_t out[32]);
uint32_t cpc_venue_token(const char* venue_id);  // first 4 bytes of SHA256(venue_id), public
void     cpc_device_key(const uint8_t venue_secret[32], uint32_t device_id, uint8_t out[32]);

#define CPC_NONCE_LEN    16
#define CPC_AUTH_REQ_LEN (4 + CPC_NONCE_LEN + 32)
#define CPC_AUTH_PROOF_LEN 16

typedef struct {
    uint32_t beacon_id;
    char     zone[CPC_ZONE_LEN];
    uint8_t  beacon_nonce[CPC_NONCE_LEN];
    uint8_t  painter_nonce[CPC_NONCE_LEN];
    uint32_t device_id;
} cpc_auth_ctx_t;

// Painter: build the AUTH request. Beacon: verify it (deriving the device key from venue_secret).
void cpc_auth_request(const cpc_auth_ctx_t* ctx, const uint8_t device_key[32], uint8_t out[CPC_AUTH_REQ_LEN]);
bool cpc_auth_parse(const uint8_t* in, size_t len, uint32_t* device_id, uint8_t painter_nonce[CPC_NONCE_LEN],
                    uint8_t mac[32]);
bool cpc_auth_check(const cpc_auth_ctx_t* ctx, const uint8_t device_key[32], const uint8_t mac[32]);
// Beacon proves it knows the venue secret, so a painter only trusts real beacons (mutual authentication).
void cpc_auth_beacon_proof(const cpc_auth_ctx_t* ctx, const uint8_t device_key[32], uint8_t out[CPC_AUTH_PROOF_LEN]);
void cpc_session_key(const cpc_auth_ctx_t* ctx, const uint8_t device_key[32], uint8_t out[32]);

// ---------------------------------------------------------------- advertisement (public metadata only)
// Manufacturer-specific data (AD type 0xFF), company ID 0xFFFF (testing), then "CP" magic.
#define CPC_ADV_MFG_LEN 19

typedef struct {
    uint8_t  proto_major, proto_minor;
    uint32_t venue_token;
    uint32_t beacon_id;
    char     zone[CPC_ZONE_LEN];
    uint8_t  flags;  // bit0: accepting painters
} cpc_adv_t;

#define CPC_ADV_FLAG_OPEN 0x01

void cpc_adv_encode(const cpc_adv_t* a, uint8_t out[CPC_ADV_MFG_LEN]);
bool cpc_adv_decode(const uint8_t* mfg, size_t len, cpc_adv_t* a);  // false for unrelated devices

// ---------------------------------------------------------------- beacon selection (RSSI heuristics)
// RSSI is a rough, noisy signal: smoothed (EMA), with dwell time and hysteresis. Never a proof of distance.
#define CPC_MAX_BEACONS 16

typedef enum { CPC_SELECT_AUTO = 0, CPC_SELECT_MANUAL = 1, CPC_SELECT_PREFERRED = 2 } cpc_select_mode_t;

typedef struct {
    cpc_adv_t adv;
    float     rssi_ema;
    uint32_t  first_seen_ms;
    uint32_t  last_seen_ms;
    bool      used;
} cpc_beacon_seen_t;

typedef struct {
    cpc_beacon_seen_t b[CPC_MAX_BEACONS];
    uint32_t          venue_token;    // only beacons of this venue are considered
    float             min_rssi;       // eligibility threshold (dBm), default -90
    uint32_t          dwell_ms;       // seen at least this long before auto-connecting, default 1500
    uint32_t          stale_ms;       // forget after this silence, default 5000
    float             hysteresis_db;  // a new beacon must be this much stronger to take over, default 8
} cpc_selector_t;

void cpc_selector_init(cpc_selector_t* s, uint32_t venue_token);
void cpc_selector_seen(cpc_selector_t* s, const cpc_adv_t* adv, int rssi, uint32_t now_ms);
void cpc_selector_expire(cpc_selector_t* s, uint32_t now_ms);
// Returns the beacon_id to be connected to (0 = none). current_id: the connected beacon or 0.
// MANUAL / PREFERRED: wanted_id is the chosen / preferred beacon.
uint32_t cpc_selector_choose(const cpc_selector_t* s, cpc_select_mode_t mode, uint32_t wanted_id,
                             uint32_t current_id, uint32_t now_ms);
const cpc_beacon_seen_t* cpc_selector_find(const cpc_selector_t* s, uint32_t beacon_id);
int cpc_selector_list(const cpc_selector_t* s, const cpc_beacon_seen_t** out, int max);  // sorted by RSSI

// ---------------------------------------------------------------- little-endian helpers
static inline void     cpc_put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void     cpc_put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline void     cpc_put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline uint16_t cpc_get16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t cpc_get32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t cpc_get64(const uint8_t* p) { return (uint64_t)cpc_get32(p) | ((uint64_t)cpc_get32(p + 4) << 32); }

void cpc_zone_set(char dst[CPC_ZONE_LEN], const char* src);  // copy, upper-case, NUL-pad
bool cpc_zone_eq(const char a[CPC_ZONE_LEN], const char b[CPC_ZONE_LEN]);
void cpc_zone_str(const char z[CPC_ZONE_LEN], char out[CPC_ZONE_LEN + 1]);

#ifdef __cplusplus
}
#endif
