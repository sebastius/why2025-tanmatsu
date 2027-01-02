// Canvas, colours, zone IDs, drawing events and the per-zone beacon authority.
#include <ctype.h>
#include <string.h>
#include "cpc/cpc.h"

// ---------------------------------------------------------------- zone IDs
void cpc_zone_set(char dst[CPC_ZONE_LEN], const char* src) {
    memset(dst, 0, CPC_ZONE_LEN);
    for (int i = 0; i < CPC_ZONE_LEN && src && src[i]; i++) dst[i] = (char)toupper((unsigned char)src[i]);
}
bool cpc_zone_eq(const char a[CPC_ZONE_LEN], const char b[CPC_ZONE_LEN]) { return memcmp(a, b, CPC_ZONE_LEN) == 0; }
void cpc_zone_str(const char z[CPC_ZONE_LEN], char out[CPC_ZONE_LEN + 1]) {
    memcpy(out, z, CPC_ZONE_LEN);
    out[CPC_ZONE_LEN] = 0;
}

// ---------------------------------------------------------------- canvas
bool cpc_canvas_init(cpc_canvas_t* c, uint16_t w, uint16_t h, cpc_rgb_t fill) {
    if (w == 0 || h == 0 || w > CPC_MAX_W || h > CPC_MAX_H) return false;
    c->w = w;
    c->h = h;
    for (int i = 0; i < w * h; i++) {
        c->px[3 * i]     = CPC_R(fill);
        c->px[3 * i + 1] = CPC_G(fill);
        c->px[3 * i + 2] = CPC_B(fill);
    }
    return true;
}
bool cpc_canvas_in_bounds(const cpc_canvas_t* c, int x, int y) { return x >= 0 && y >= 0 && x < c->w && y < c->h; }
cpc_rgb_t cpc_canvas_get(const cpc_canvas_t* c, int x, int y) {
    if (!cpc_canvas_in_bounds(c, x, y)) return CPC_BACKGROUND;
    const uint8_t* p = &c->px[3 * (y * c->w + x)];
    return CPC_RGB(p[0], p[1], p[2]);
}
bool cpc_canvas_set(cpc_canvas_t* c, int x, int y, cpc_rgb_t rgb) {
    if (!cpc_canvas_in_bounds(c, x, y)) return false;
    uint8_t* p = &c->px[3 * (y * c->w + x)];
    p[0]       = CPC_R(rgb);
    p[1]       = CPC_G(rgb);
    p[2]       = CPC_B(rgb);
    return true;
}
size_t cpc_canvas_bytes(const cpc_canvas_t* c) { return (size_t)c->w * c->h * 3; }

// ---------------------------------------------------------------- colours
static cpc_rgb_t hsv(float h, float s, float v) {
    float c = v * s, hp = h / 60.0f;
    float f = hp - 2.0f * (float)(int)(hp / 2.0f) - 1.0f;  // (hp mod 2) - 1, in [-1, 1)
    float x = c * (1.0f - (f < 0 ? -f : f));
    float r = 0, g = 0, b = 0;
    if (hp < 1) { r = c; g = x; }
    else if (hp < 2) { r = x; g = c; }
    else if (hp < 3) { g = c; b = x; }
    else if (hp < 4) { g = x; b = c; }
    else if (hp < 5) { r = x; b = c; }
    else { r = c; b = x; }
    float m = v - c;
    return CPC_RGB((int)((r + m) * 255 + 0.5f), (int)((g + m) * 255 + 0.5f), (int)((b + m) * 255 + 0.5f));
}

// A continuous strip: 23 hues around the wheel (red .. magenta), then a brown, then neutrals white .. black.
void cpc_palette_default(cpc_rgb_t out[CPC_PALETTE_SIZE]) {
    int n = 0;
    for (int i = 0; i < 23; i++) out[n++] = hsv(360.0f * i / 23.0f, 1.0f, 1.0f);
    out[n++] = CPC_RGB(0x8B, 0x4A, 0x1C);  // brown
    out[n++] = CPC_RGB(0xFF, 0xFF, 0xFF);
    out[n++] = CPC_RGB(0xC0, 0xC0, 0xC0);
    out[n++] = CPC_RGB(0x80, 0x80, 0x80);
    out[n++] = CPC_RGB(0x40, 0x40, 0x40);
    out[n++] = CPC_RGB(0x00, 0x00, 0x00);
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool cpc_parse_hex(const char* s, cpc_rgb_t* out) {
    if (!s) return false;
    if (*s == '#') s++;
    uint32_t v = 0;
    for (int i = 0; i < 6; i++) {
        int h = hexval(s[i]);
        if (h < 0) return false;
        v = (v << 4) | (uint32_t)h;
    }
    if (s[6] != 0) return false;
    *out = v;
    return true;
}

void cpc_format_hex(cpc_rgb_t c, char out[8]) {
    static const char* d = "0123456789ABCDEF";
    out[0]               = '#';
    for (int i = 0; i < 6; i++) out[1 + i] = d[(c >> (20 - 4 * i)) & 0xF];
    out[7] = 0;
}

uint16_t cpc_rgb_to_565(cpc_rgb_t c) {
    return (uint16_t)(((CPC_R(c) & 0xF8) << 8) | ((CPC_G(c) & 0xFC) << 3) | (CPC_B(c) >> 3));
}

// ---------------------------------------------------------------- events
// Wire format v1, little-endian, 44 bytes:
//  0 proto_major  1 op  2 config_version(2)  4 venue_token(4)  8 zone(4)  12 event_id(8)
// 20 device_id(4)  24 seq(4)  28 x(2)  30 y(2)  32 r g b  35 reserved(0)  36 mac(8)
void cpc_event_encode(const cpc_event_t* e, uint8_t o[CPC_EVENT_WIRE_SIZE]) {
    memset(o, 0, CPC_EVENT_WIRE_SIZE);
    o[0] = e->proto_major;
    o[1] = e->op;
    cpc_put16(o + 2, e->config_version);
    cpc_put32(o + 4, e->venue_token);
    memcpy(o + 8, e->zone, CPC_ZONE_LEN);
    cpc_put64(o + 12, e->event_id);
    cpc_put32(o + 20, e->device_id);
    cpc_put32(o + 24, e->seq);
    cpc_put16(o + 28, e->x);
    cpc_put16(o + 30, e->y);
    o[32] = CPC_R(e->rgb);
    o[33] = CPC_G(e->rgb);
    o[34] = CPC_B(e->rgb);
    memcpy(o + 36, e->mac, 8);
}

bool cpc_event_decode(const uint8_t* in, size_t len, cpc_event_t* e) {
    if (len != CPC_EVENT_WIRE_SIZE) return false;
    e->proto_major    = in[0];
    e->op             = in[1];
    e->config_version = cpc_get16(in + 2);
    e->venue_token    = cpc_get32(in + 4);
    memcpy(e->zone, in + 8, CPC_ZONE_LEN);
    e->event_id  = cpc_get64(in + 12);
    e->device_id = cpc_get32(in + 20);
    e->seq       = cpc_get32(in + 24);
    e->x         = cpc_get16(in + 28);
    e->y         = cpc_get16(in + 30);
    e->rgb       = CPC_RGB(in[32], in[33], in[34]);
    memcpy(e->mac, in + 36, 8);
    return e->proto_major == CPC_PROTO_MAJOR && (e->op == CPC_OP_PAINT || e->op == CPC_OP_ERASE);
}

static void event_mac(const cpc_event_t* e, const uint8_t key[32], uint8_t out[8]) {
    cpc_event_t c = *e;
    c.seq         = 0;  // assigned by the beacon after signing
    memset(c.mac, 0, 8);
    uint8_t w[CPC_EVENT_WIRE_SIZE], full[32];
    cpc_event_encode(&c, w);
    cpc_hmac_sha256(key, 32, w, 36, full);
    memcpy(out, full, 8);
}

void cpc_event_sign(cpc_event_t* e, const uint8_t session_key[32]) { event_mac(e, session_key, e->mac); }

bool cpc_event_verify(const cpc_event_t* e, const uint8_t session_key[32]) {
    uint8_t want[8];
    event_mac(e, session_key, want);
    return cpc_ct_equal(want, e->mac, 8);
}

// ---------------------------------------------------------------- authority
void cpc_authority_init(cpc_authority_t* a, const char* zone, uint32_t venue_token, uint16_t config_version,
                        uint16_t w, uint16_t h) {
    memset(a, 0, sizeof(*a));
    cpc_zone_set(a->zone, zone);
    a->venue_token    = venue_token;
    a->config_version = config_version;
    cpc_canvas_init(&a->canvas, w, h, CPC_BACKGROUND);
}

static const cpc_recent_t* find_recent(const cpc_authority_t* a, uint64_t id) {
    for (int i = 0; i < a->recent_count; i++)
        if (a->recent[i].event_id == id) return &a->recent[i];
    return NULL;
}

static cpc_status_t validate(const cpc_authority_t* a, const cpc_event_t* e) {
    if (e->proto_major != CPC_PROTO_MAJOR || (e->op != CPC_OP_PAINT && e->op != CPC_OP_ERASE))
        return CPC_REJ_MALFORMED;
    if (e->venue_token != a->venue_token || e->config_version != a->config_version || !cpc_zone_eq(e->zone, a->zone))
        return CPC_REJ_ZONE;
    if (!cpc_canvas_in_bounds(&a->canvas, e->x, e->y)) return CPC_REJ_BOUNDS;
    return CPC_ACCEPTED;
}

static void commit(cpc_authority_t* a, const cpc_event_t* e, uint32_t seq) {
    cpc_canvas_set(&a->canvas, e->x, e->y, e->op == CPC_OP_ERASE ? CPC_BACKGROUND : (e->rgb & 0xFFFFFF));
    a->head_seq               = seq;
    a->recent[a->recent_next] = (cpc_recent_t){.event_id = e->event_id, .seq = seq};
    a->recent_next            = (uint16_t)((a->recent_next + 1) % CPC_RECENT_IDS);
    if (a->recent_count < CPC_RECENT_IDS) a->recent_count++;
}

cpc_status_t cpc_authority_apply(cpc_authority_t* a, const cpc_event_t* e, uint32_t* out_seq) {
    cpc_status_t st = validate(a, e);
    if (st == CPC_REJ_MALFORMED || st == CPC_REJ_ZONE) return st;
    const cpc_recent_t* r = find_recent(a, e->event_id);
    if (r) {
        if (out_seq) *out_seq = r->seq;
        return CPC_DUPLICATE;
    }
    if (st != CPC_ACCEPTED) return st;
    commit(a, e, a->head_seq + 1);
    if (out_seq) *out_seq = a->head_seq;
    return CPC_ACCEPTED;
}

bool cpc_authority_replay(cpc_authority_t* a, const cpc_event_t* e) {
    if (e->seq != a->head_seq + 1 || validate(a, e) != CPC_ACCEPTED) return false;
    commit(a, e, e->seq);
    return true;
}

// Blob: "CPCZ" | ver(1) | w(2) h(2) | zone(4) | venue_token(4) | config_version(2) | head_seq(4)
//       | recent_count(2) recent_next(2) | recent[n]*(8+4) | pixels | crc32(4)
#define SAVE_HDR 27
size_t cpc_authority_save_size(const cpc_authority_t* a) {
    return SAVE_HDR + (size_t)a->recent_count * 12 + cpc_canvas_bytes(&a->canvas) + 4;
}

size_t cpc_authority_save(const cpc_authority_t* a, uint8_t* o, size_t cap) {
    size_t need = cpc_authority_save_size(a);
    if (cap < need) return 0;
    memcpy(o, "CPCZ", 4);
    o[4] = 1;
    cpc_put16(o + 5, a->canvas.w);
    cpc_put16(o + 7, a->canvas.h);
    memcpy(o + 9, a->zone, CPC_ZONE_LEN);
    cpc_put32(o + 13, a->venue_token);
    cpc_put16(o + 17, a->config_version);
    cpc_put32(o + 19, a->head_seq);
    cpc_put16(o + 23, a->recent_count);
    cpc_put16(o + 25, a->recent_next);
    size_t n = SAVE_HDR;
    for (int i = 0; i < a->recent_count; i++) {
        cpc_put64(o + n, a->recent[i].event_id);
        cpc_put32(o + n + 8, a->recent[i].seq);
        n += 12;
    }
    memcpy(o + n, a->canvas.px, cpc_canvas_bytes(&a->canvas));
    n += cpc_canvas_bytes(&a->canvas);
    cpc_put32(o + n, cpc_crc32(o, n));
    return n + 4;
}

// Every check below only reads `in`; *a is written only after the blob has passed all of them, so a damaged or
// invalid blob never leaves a half-loaded authority behind. *a is filled in place: no local copy, because a
// cpc_authority_t is about 20 KB and on the badge this runs on the 16 KB main-task stack (CPP 0.2.1 fix of the
// beacon crash, docs/DEVELOPMENT_HISTORY.md). `a` must not overlap `in`.
bool cpc_authority_load(cpc_authority_t* a, const uint8_t* in, size_t len) {
    if (!a || !in) return false;
    if (len < SAVE_HDR + 4 || memcmp(in, "CPCZ", 4) != 0 || in[4] != 1) return false;
    if (cpc_crc32(in, len - 4) != cpc_get32(in + len - 4)) return false;
    uint16_t w = cpc_get16(in + 5), h = cpc_get16(in + 7), rc = cpc_get16(in + 23), rn = cpc_get16(in + 25);
    if (w == 0 || h == 0 || w > CPC_MAX_W || h > CPC_MAX_H || rc > CPC_RECENT_IDS || rn >= CPC_RECENT_IDS) return false;
    if (len != SAVE_HDR + (size_t)rc * 12 + (size_t)w * h * 3 + 4) return false;
    // valid: from here on nothing can fail
    memset(a, 0, sizeof(*a));
    a->canvas.w = w;
    a->canvas.h = h;
    memcpy(a->zone, in + 9, CPC_ZONE_LEN);
    a->venue_token    = cpc_get32(in + 13);
    a->config_version = cpc_get16(in + 17);
    a->head_seq       = cpc_get32(in + 19);
    a->recent_count   = rc;
    a->recent_next    = rn;
    size_t n          = SAVE_HDR;
    for (int i = 0; i < rc; i++) {
        a->recent[i].event_id = cpc_get64(in + n);
        a->recent[i].seq      = cpc_get32(in + n + 8);
        n += 12;
    }
    memcpy(a->canvas.px, in + n, (size_t)w * h * 3);
    return true;
}
