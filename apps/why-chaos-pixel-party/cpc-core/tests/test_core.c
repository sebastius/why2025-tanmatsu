// Desktop tests for the CPC core. Build and run: make -C cpc-core test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cpc/cpc.h"

static int fails, checks;
#define CHECK(c)                                                         \
    do {                                                                 \
        checks++;                                                        \
        if (!(c)) {                                                      \
            fails++;                                                     \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);          \
        }                                                                \
    } while (0)

static void hex(const uint8_t* d, size_t n, char* out) {
    for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", d[i]);
}

static void test_crypto(void) {
    uint8_t h[32];
    char    s[65];
    cpc_sha256((const uint8_t*)"abc", 3, h);
    hex(h, 32, s);
    CHECK(strcmp(s, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
    cpc_sha256((const uint8_t*)"", 0, h);
    hex(h, 32, s);
    CHECK(strcmp(s, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    // 1,000,000 x 'a' crosses many blocks
    static uint8_t a[1000000];
    memset(a, 'a', sizeof(a));
    cpc_sha256(a, sizeof(a), h);
    hex(h, 32, s);
    CHECK(strcmp(s, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0") == 0);
    // RFC 4231 test case 2
    const char* msg = "what do ya want for nothing?";
    cpc_hmac_sha256((const uint8_t*)"Jefe", 4, (const uint8_t*)msg, strlen(msg), h);
    hex(h, 32, s);
    CHECK(strcmp(s, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843") == 0);
    // RFC 4231 test case 6 (key longer than the block)
    uint8_t key[131];
    memset(key, 0xaa, sizeof(key));
    const char* m6 = "Test Using Larger Than Block-Size Key - Hash Key First";
    cpc_hmac_sha256(key, sizeof(key), (const uint8_t*)m6, strlen(m6), h);
    hex(h, 32, s);
    CHECK(strcmp(s, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54") == 0);
    CHECK(cpc_crc32((const uint8_t*)"123456789", 9) == 0xCBF43926u);
}

static void test_colours(void) {
    cpc_rgb_t c;
    CHECK(cpc_parse_hex("#12aBef", &c) && c == 0x12ABEF);
    CHECK(cpc_parse_hex("FF0080", &c) && c == 0xFF0080);
    CHECK(!cpc_parse_hex("#12345", &c));
    CHECK(!cpc_parse_hex("#1234567", &c));
    CHECK(!cpc_parse_hex("#GG0000", &c));
    CHECK(!cpc_parse_hex(NULL, &c));
    char s[8];
    cpc_format_hex(0x0A0B0C, s);
    CHECK(strcmp(s, "#0A0B0C") == 0);
    cpc_rgb_t p[CPC_PALETTE_SIZE];
    cpc_palette_default(p);
    CHECK(p[0] == 0xFF0000);                       // starts at red
    CHECK(p[CPC_PALETTE_SIZE - 1] == 0x000000);    // ends at black
    int distinct = 1;
    for (int i = 0; i < CPC_PALETTE_SIZE; i++)
        for (int j = i + 1; j < CPC_PALETTE_SIZE; j++)
            if (p[i] == p[j]) distinct = 0;
    CHECK(distinct);
    CHECK(cpc_rgb_to_565(0xFFFFFF) == 0xFFFF && cpc_rgb_to_565(0xFF0000) == 0xF800);
}

static cpc_event_t mk(uint64_t id, int x, int y, cpc_rgb_t rgb) {
    cpc_event_t e = {0};
    e.proto_major = CPC_PROTO_MAJOR;
    e.op          = CPC_OP_PAINT;
    e.config_version = 1;
    e.venue_token = cpc_venue_token("home");
    cpc_zone_set(e.zone, "d2");
    e.event_id  = id;
    e.device_id = 0x11223344;
    e.x         = (uint16_t)x;
    e.y         = (uint16_t)y;
    e.rgb       = rgb;
    return e;
}

static void test_events_and_authority(void) {
    static cpc_authority_t a, b;
    cpc_authority_init(&a, "D2", cpc_venue_token("home"), 1, 40, 36);
    CHECK(a.canvas.w == 40 && a.canvas.h == 36);
    CHECK(cpc_canvas_get(&a.canvas, 0, 0) == CPC_BACKGROUND);

    // wire round trip with a custom (non-palette) colour
    cpc_event_t e = mk(0xABCDEF0100000001ull, 3, 4, 0x123456), d;
    uint8_t     key[32];
    memset(key, 7, 32);
    cpc_event_sign(&e, key);
    uint8_t w[CPC_EVENT_WIRE_SIZE];
    cpc_event_encode(&e, w);
    CHECK(cpc_event_decode(w, sizeof(w), &d));
    CHECK(d.rgb == 0x123456 && d.x == 3 && d.y == 4 && d.event_id == e.event_id && cpc_zone_eq(d.zone, e.zone));
    CHECK(cpc_event_verify(&d, key));
    d.seq = 99;  // the beacon's sequence number is not covered by the MAC
    CHECK(cpc_event_verify(&d, key));
    d.rgb ^= 1;  // tampering is
    CHECK(!cpc_event_verify(&d, key));
    CHECK(!cpc_event_decode(w, sizeof(w) - 1, &d));
    w[1] = 9;  // unknown op
    CHECK(!cpc_event_decode(w, sizeof(w), &d));

    uint32_t seq = 0;
    CHECK(cpc_authority_apply(&a, &e, &seq) == CPC_ACCEPTED && seq == 1);
    CHECK(cpc_canvas_get(&a.canvas, 3, 4) == 0x123456);
    // replaying the same event does not apply twice and keeps its sequence number
    cpc_event_t later = mk(0xABCDEF0100000002ull, 3, 4, 0x00FF00);
    CHECK(cpc_authority_apply(&a, &later, &seq) == CPC_ACCEPTED && seq == 2);
    CHECK(cpc_authority_apply(&a, &e, &seq) == CPC_DUPLICATE && seq == 1);
    CHECK(cpc_canvas_get(&a.canvas, 3, 4) == 0x00FF00);  // the duplicate did not paint over the later pixel
    CHECK(a.head_seq == 2);

    // invalid input
    cpc_event_t bad = mk(10, 40, 0, 0);
    CHECK(cpc_authority_apply(&a, &bad, &seq) == CPC_REJ_BOUNDS);
    bad = mk(11, 0, 36, 0);
    CHECK(cpc_authority_apply(&a, &bad, &seq) == CPC_REJ_BOUNDS);
    bad = mk(12, 0, 0, 0);
    cpc_zone_set(bad.zone, "B3");
    CHECK(cpc_authority_apply(&a, &bad, &seq) == CPC_REJ_ZONE);
    bad = mk(13, 0, 0, 0);
    bad.config_version = 2;
    CHECK(cpc_authority_apply(&a, &bad, &seq) == CPC_REJ_ZONE);
    bad = mk(14, 0, 0, 0);
    bad.op = 7;
    CHECK(cpc_authority_apply(&a, &bad, &seq) == CPC_REJ_MALFORMED);
    CHECK(a.head_seq == 2);  // rejected events take no sequence number

    // erase paints the background
    cpc_event_t er = mk(20, 3, 4, 0);
    er.op = CPC_OP_ERASE;
    CHECK(cpc_authority_apply(&a, &er, &seq) == CPC_ACCEPTED);
    CHECK(cpc_canvas_get(&a.canvas, 3, 4) == CPC_BACKGROUND);
    cpc_event_t c2 = mk(21, 39, 35, 0xFEDCBA);
    cpc_authority_apply(&a, &c2, &seq);

    // persistence: save, load, custom colours and duplicate memory survive
    static uint8_t blob[64 * 1024];
    size_t         n = cpc_authority_save(&a, blob, sizeof(blob));
    CHECK(n == cpc_authority_save_size(&a) && n > 0);
    CHECK(cpc_authority_load(&b, blob, n));
    CHECK(cpc_canvas_get(&b.canvas, 39, 35) == 0xFEDCBA);
    CHECK(b.head_seq == a.head_seq && cpc_zone_eq(b.zone, a.zone));
    CHECK(cpc_authority_apply(&b, &e, &seq) == CPC_DUPLICATE && seq == 1);
    CHECK(memcmp(b.canvas.px, a.canvas.px, cpc_canvas_bytes(&a.canvas)) == 0);
    // corruption is detected
    blob[40] ^= 0x55;
    CHECK(!cpc_authority_load(&b, blob, n));
    blob[40] ^= 0x55;
    CHECK(!cpc_authority_load(&b, blob, n - 1));
    CHECK(cpc_authority_save(&a, blob, 10) == 0);

    // replay of the beacon's log after a restart: snapshot at seq 2, log holds seq 1..4
    {
        static cpc_authority_t live, restored;
        cpc_authority_init(&live, "D2", cpc_venue_token("home"), 1, 40, 36);
        cpc_event_t logv[4];
        for (int i = 0; i < 4; i++) {
            logv[i] = mk(5000 + i, i, i, 0x010101u * (uint32_t)(i + 1));
            CHECK(cpc_authority_apply(&live, &logv[i], &logv[i].seq) == CPC_ACCEPTED);
            if (i == 1) {
                size_t sn = cpc_authority_save(&live, blob, sizeof(blob));
                CHECK(cpc_authority_load(&restored, blob, sn));
            }
        }
        int applied = 0;
        for (int pass = 0; pass < 2; pass++)  // twice: the second pass must change nothing
            for (int i = 0; i < 4; i++) applied += cpc_authority_replay(&restored, &logv[i]);
        CHECK(applied == 2);
        CHECK(restored.head_seq == 4 && memcmp(restored.canvas.px, live.canvas.px, cpc_canvas_bytes(&live.canvas)) == 0);
        CHECK(cpc_authority_apply(&restored, &logv[3], &seq) == CPC_DUPLICATE && seq == 4);  // dedup memory restored too
        cpc_event_t gap = mk(6000, 1, 1, 0);
        gap.seq         = 9;
        CHECK(!cpc_authority_replay(&restored, &gap));  // a gap is never filled with a later event
    }

    // the duplicate ring wraps: many events, then the oldest is forgotten but recent ones are not
    cpc_authority_init(&a, "D2", cpc_venue_token("home"), 1, 8, 8);
    for (int i = 0; i < CPC_RECENT_IDS + 10; i++) {
        cpc_event_t x = mk(1000 + i, i % 8, (i / 8) % 8, (cpc_rgb_t)i);
        CHECK(cpc_authority_apply(&a, &x, &seq) == CPC_ACCEPTED);
    }
    cpc_event_t recent = mk(1000 + CPC_RECENT_IDS + 5, 0, 0, 0);
    CHECK(cpc_authority_apply(&a, &recent, &seq) == CPC_DUPLICATE);
    CHECK(a.recent_count == CPC_RECENT_IDS);

    // configurable dimensions
    cpc_canvas_t cv;
    CHECK(cpc_canvas_init(&cv, 64, 64, 0));
    CHECK(!cpc_canvas_init(&cv, 65, 10, 0));
    CHECK(!cpc_canvas_init(&cv, 0, 10, 0));
}

static void test_auth(void) {
    uint8_t secret[32], other[32], dk[32], dk_beacon[32];
    cpc_venue_secret("cpc-home", secret);
    cpc_venue_secret("not-it", other);
    cpc_auth_ctx_t ctx = {.beacon_id = 0xBEEF0001, .device_id = 0x1234};
    cpc_zone_set(ctx.zone, "D2");
    for (int i = 0; i < CPC_NONCE_LEN; i++) {
        ctx.beacon_nonce[i]  = (uint8_t)i;
        ctx.painter_nonce[i] = (uint8_t)(100 + i);
    }
    cpc_device_key(secret, ctx.device_id, dk);
    uint8_t req[CPC_AUTH_REQ_LEN];
    cpc_auth_request(&ctx, dk, req);

    // beacon side: parse, derive the key from the claimed device id, check
    cpc_auth_ctx_t b = ctx;
    uint8_t        mac[32];
    memset(b.painter_nonce, 0, CPC_NONCE_LEN);
    b.device_id = 0;
    CHECK(cpc_auth_parse(req, sizeof(req), &b.device_id, b.painter_nonce, mac));
    CHECK(b.device_id == 0x1234);
    cpc_device_key(secret, b.device_id, dk_beacon);
    CHECK(cpc_auth_check(&b, dk_beacon, mac));
    // replay against a fresh challenge fails
    cpc_auth_ctx_t fresh = b;
    fresh.beacon_nonce[0] ^= 1;
    CHECK(!cpc_auth_check(&fresh, dk_beacon, mac));
    // another venue secret fails
    uint8_t dk_other[32];
    cpc_device_key(other, b.device_id, dk_other);
    CHECK(!cpc_auth_check(&b, dk_other, mac));
    // a device id swapped in by an attacker fails (keys are individual)
    cpc_auth_ctx_t swapped = b;
    swapped.device_id      = 0x9999;
    uint8_t dk_swapped[32];
    cpc_device_key(secret, swapped.device_id, dk_swapped);
    CHECK(!cpc_auth_check(&swapped, dk_swapped, mac));
    CHECK(memcmp(dk_swapped, dk, 32) != 0);
    // beacon proof and session keys agree on both sides
    uint8_t p1[CPC_AUTH_PROOF_LEN], p2[CPC_AUTH_PROOF_LEN], s1[32], s2[32];
    cpc_auth_beacon_proof(&b, dk_beacon, p1);
    cpc_auth_beacon_proof(&ctx, dk, p2);
    CHECK(memcmp(p1, p2, sizeof(p1)) == 0);
    cpc_session_key(&b, dk_beacon, s1);
    cpc_session_key(&ctx, dk, s2);
    CHECK(memcmp(s1, s2, 32) == 0);
    CHECK(!cpc_auth_parse(req, sizeof(req) - 1, &b.device_id, b.painter_nonce, mac));
}

static void test_discovery(void) {
    cpc_adv_t a = {.proto_major = 1, .proto_minor = 0, .venue_token = 0xA1B2C3D4, .beacon_id = 0x01020304,
                   .flags = CPC_ADV_FLAG_OPEN};
    cpc_zone_set(a.zone, "D2");
    uint8_t m[CPC_ADV_MFG_LEN];
    cpc_adv_encode(&a, m);
    cpc_adv_t d;
    CHECK(cpc_adv_decode(m, sizeof(m), &d) && d.beacon_id == a.beacon_id && cpc_zone_eq(d.zone, a.zone));
    m[2] = 'X';  // unrelated device
    CHECK(!cpc_adv_decode(m, sizeof(m), &d));
    CHECK(!cpc_adv_decode(m, 5, &d));

    cpc_selector_t s;
    cpc_selector_init(&s, 0xA1B2C3D4);
    cpc_adv_t b1 = a, b2 = a, foreign = a;
    b2.beacon_id = 0x0B;
    cpc_zone_set(b2.zone, "B3");
    foreign.venue_token = 1;
    foreign.beacon_id   = 0x77;
    uint32_t t = 1000;
    cpc_selector_seen(&s, &foreign, -30, t);
    CHECK(cpc_selector_find(&s, 0x77) == NULL);  // other venue ignored
    cpc_selector_seen(&s, &b1, -60, t);
    CHECK(cpc_selector_choose(&s, CPC_SELECT_AUTO, 0, 0, t) == 0);  // dwell not over yet
    for (int i = 0; i < 20; i++) {
        t += 100;
        cpc_selector_seen(&s, &b1, -60, t);
        cpc_selector_seen(&s, &b2, -64, t);
    }
    CHECK(cpc_selector_choose(&s, CPC_SELECT_AUTO, 0, 0, t) == b1.beacon_id);
    // b2 a few dB stronger: stay on b1 (hysteresis)
    for (int i = 0; i < 30; i++) {
        t += 100;
        cpc_selector_seen(&s, &b1, -62, t);
        cpc_selector_seen(&s, &b2, -57, t);
    }
    CHECK(cpc_selector_choose(&s, CPC_SELECT_AUTO, 0, b1.beacon_id, t) == b1.beacon_id);
    // b2 much stronger: hand over
    for (int i = 0; i < 40; i++) {
        t += 100;
        cpc_selector_seen(&s, &b1, -85, t);
        cpc_selector_seen(&s, &b2, -50, t);
    }
    CHECK(cpc_selector_choose(&s, CPC_SELECT_AUTO, 0, b1.beacon_id, t) == b2.beacon_id);
    // manual and preferred
    CHECK(cpc_selector_choose(&s, CPC_SELECT_MANUAL, b1.beacon_id, 0, t) == b1.beacon_id);
    CHECK(cpc_selector_choose(&s, CPC_SELECT_PREFERRED, b1.beacon_id, 0, t) == b1.beacon_id);
    // weak below threshold is not eligible automatically
    cpc_selector_t w;
    cpc_selector_init(&w, 0xA1B2C3D4);
    for (int i = 0; i < 30; i++) cpc_selector_seen(&w, &b1, -97, 100u * (uint32_t)i);
    CHECK(cpc_selector_choose(&w, CPC_SELECT_AUTO, 0, 0, 3000) == 0);
    // list sorted strongest first, and expiry
    const cpc_beacon_seen_t* l[4];
    CHECK(cpc_selector_list(&s, l, 4) == 2 && l[0]->adv.beacon_id == b2.beacon_id);
    cpc_selector_expire(&s, t + 10000);
    CHECK(cpc_selector_list(&s, l, 4) == 0);
}

int main(void) {
    test_crypto();
    test_colours();
    test_events_and_authority();
    test_auth();
    test_discovery();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
