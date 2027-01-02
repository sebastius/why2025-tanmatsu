// Persistence under the badge's stack limit (CPP 0.2.1).
//
// On the badge the beacon loads its saved zone in the main task, whose stack is CONFIG_ESP_MAIN_TASK_STACK_SIZE =
// 16384 bytes. Up to CPP 0.2.0, cpc_authority_load() kept a ~20 KB copy of the authority on the stack, which
// overflowed that stack on every beacon start with a saved zone (blue screen). Desktop tests run with an 8 MB
// stack and never saw it. This test runs every persistence path in a thread with exactly 16 KB of stack, so the
// old code crashes here (SIGSEGV on the guard page) and the fixed code passes.
//
// It also covers: empty, valid and damaged saved data (the target must stay unchanged when loading fails), and a
// beacon "restart": snapshot + event log of a used venue/zone, loaded again, for several zones.
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpc/cpc.h"

#define BADGE_MAIN_STACK 16384

static int failures, checks;
#define CHECK(c)                                                                  \
    do {                                                                          \
        checks++;                                                                 \
        if (!(c)) {                                                               \
            failures++;                                                           \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
        }                                                                         \
    } while (0)

static cpc_event_t make_event(const cpc_authority_t* a, uint64_t id, int x, int y, cpc_rgb_t rgb) {
    cpc_event_t e;
    memset(&e, 0, sizeof(e));
    e.proto_major    = CPC_PROTO_MAJOR;
    e.op             = CPC_OP_PAINT;
    e.config_version = a->config_version;
    e.venue_token    = a->venue_token;
    memcpy(e.zone, a->zone, CPC_ZONE_LEN);
    e.event_id  = id;
    e.device_id = 0x1234;
    e.x         = (uint16_t)x;
    e.y         = (uint16_t)y;
    e.rgb       = rgb;
    return e;
}

// One "beacon session": paint, save a snapshot, keep painting (those events only in the log), then "restart":
// a fresh authority loads the snapshot and replays the log. Everything is on the heap, as on the badge (PSRAM).
static void session_and_restart(const char* zone, uint32_t venue, int painted, int logged) {
    cpc_authority_t* live = calloc(1, sizeof(*live));
    cpc_authority_t* back = calloc(1, sizeof(*back));
    cpc_event_t*     log  = calloc((size_t)(logged > 0 ? logged : 1), sizeof(*log));
    size_t           cap  = sizeof(cpc_authority_t) + 64;
    uint8_t*         blob = malloc(cap);
    if (!live || !back || !log || !blob) {
        CHECK(!"out of memory");
        return;
    }
    cpc_authority_init(live, zone, venue, 1, 40, 36);
    uint64_t id = 1;
    for (int i = 0; i < painted; i++) {
        cpc_event_t e = make_event(live, id++, i % 40, (i / 40) % 36, CPC_RGB(i, 255 - i, 7));
        uint32_t    seq;
        CHECK(cpc_authority_apply(live, &e, &seq) == CPC_ACCEPTED);
    }
    size_t n = cpc_authority_save(live, blob, cap);
    CHECK(n > 0 && n == cpc_authority_save_size(live));
    for (int i = 0; i < logged; i++) {
        cpc_event_t e = make_event(live, id++, 39 - (i % 40), 35 - ((i / 40) % 36), CPC_RGB(9, 9, i));
        uint32_t    seq;
        CHECK(cpc_authority_apply(live, &e, &seq) == CPC_ACCEPTED);
        e.seq  = seq;  // the log holds events with their assigned sequence number
        log[i] = e;
    }
    // restart
    CHECK(cpc_authority_load(back, blob, n));
    int replayed = 0;
    for (int i = 0; i < logged; i++) replayed += cpc_authority_replay(back, &log[i]);
    CHECK(replayed == logged);
    for (int i = 0; i < logged; i++) CHECK(!cpc_authority_replay(back, &log[i]));  // twice changes nothing
    CHECK(back->head_seq == live->head_seq);
    CHECK(back->canvas.w == 40 && back->canvas.h == 36);
    CHECK(memcmp(back->canvas.px, live->canvas.px, cpc_canvas_bytes(&live->canvas)) == 0);
    CHECK(cpc_zone_eq(back->zone, live->zone) && back->venue_token == venue);
    // and the restarted beacon saves the same snapshot again
    uint8_t* blob2 = malloc(cap);
    size_t   n2    = blob2 ? cpc_authority_save(back, blob2, cap) : 0;
    uint8_t* blob3 = malloc(cap);
    size_t   n3    = blob3 ? cpc_authority_save(live, blob3, cap) : 0;
    CHECK(n2 && n2 == n3 && memcmp(blob2, blob3, n2) == 0);
    free(blob3);
    free(blob2);
    free(blob);
    free(log);
    free(back);
    free(live);
}

// Loading must fail and leave the target exactly as it was.
static void load_fails_untouched(const uint8_t* in, size_t len, const char* what) {
    cpc_authority_t* t    = malloc(sizeof(*t));
    cpc_authority_t* copy = malloc(sizeof(*copy));
    if (!t || !copy) {
        CHECK(!"out of memory");
        return;
    }
    memset(t, 0xA5, sizeof(*t));
    memcpy(copy, t, sizeof(*t));
    bool ok = cpc_authority_load(t, in, len);
    if (ok) fprintf(stderr, "loaded although %s\n", what);
    CHECK(!ok);
    CHECK(memcmp(t, copy, sizeof(*t)) == 0);
    free(copy);
    free(t);
}

static void damaged_data(void) {
    cpc_authority_t* a = calloc(1, sizeof(*a));
    size_t           cap = sizeof(cpc_authority_t) + 64;
    uint8_t*         b   = malloc(cap);
    uint8_t*         m   = malloc(cap);
    if (!a || !b || !m) {
        CHECK(!"out of memory");
        return;
    }
    cpc_authority_init(a, "D2", 0xCAFEBABE, 1, 40, 36);
    for (int i = 0; i < 50; i++) {
        cpc_event_t e = make_event(a, (uint64_t)i + 1, i % 40, i % 36, CPC_RGB(1, 2, 3));
        uint32_t    seq;
        cpc_authority_apply(a, &e, &seq);
    }
    size_t n = cpc_authority_save(a, b, cap);
    CHECK(n > 0);

    load_fails_untouched(NULL, 0, "no data");
    load_fails_untouched(b, 0, "empty file");
    load_fails_untouched(b, 10, "shorter than the header");
    load_fails_untouched(b, n - 1, "truncated by one byte");
    load_fails_untouched(b, n / 2, "half written");
    memcpy(m, b, n);
    memset(m + n, 0, 8);
    load_fails_untouched(m, n + 8, "trailing bytes");
    // every single flipped byte (header, ring, pixels, CRC) is caught by the CRC or the structure checks
    int caught = 0;
    for (size_t i = 0; i < n; i++) {
        memcpy(m, b, n);
        m[i] ^= 0x5A;
        cpc_authority_t* t = malloc(sizeof(*t));
        if (!t) break;
        memset(t, 0xA5, sizeof(*t));
        if (!cpc_authority_load(t, m, n)) caught++;
        free(t);
    }
    CHECK(caught == (int)n);
    // structurally invalid blobs with a correct CRC (a writer bug, not a disk error): refused too
    struct {
        size_t off;
        int    val;
        const char* what;
    } bad[] = {{4, 2, "unknown version"},     {5, 0, "width 0"},  {5, 65, "width above the maximum"},
               {7, 0, "height 0"},            {7, 65, "height above the maximum"},
               {23, CPC_RECENT_IDS + 1, "too many recent IDs"}, {25, CPC_RECENT_IDS, "ring index out of range"}};
    for (size_t k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        memcpy(m, b, n);
        if (bad[k].off == 4) m[4] = (uint8_t)bad[k].val;
        else cpc_put16(m + bad[k].off, (uint16_t)bad[k].val);
        cpc_put32(m + n - 4, cpc_crc32(m, n - 4));
        load_fails_untouched(m, n, bad[k].what);
    }
    memcpy(m, b, n);
    memcpy(m, "CPCX", 4);
    cpc_put32(m + n - 4, cpc_crc32(m, n - 4));
    load_fails_untouched(m, n, "wrong magic");
    free(m);
    free(b);
    free(a);
}

static void* run(void* arg) {
    (void)arg;
    // one used zone, restarted several times, and several saved zones
    for (int round = 0; round < 3; round++) session_and_restart("D2", 0xCAFEBABE, 200 + round * 300, 25);
    session_and_restart("A1", 0xCAFEBABE, 1440, 0);   // every cell painted, no log
    session_and_restart("B12", 0x01020304, 0, 40);     // only log entries after an empty snapshot
    session_and_restart("Z9", 0xCAFEBABE, 600, 600);   // more than the recent-ID ring holds
    damaged_data();
    return NULL;
}

int main(void) {
    pthread_attr_t attr;
    pthread_t      th;
    pthread_attr_init(&attr);
    if (pthread_attr_setstacksize(&attr, BADGE_MAIN_STACK) != 0) {
        fprintf(stderr, "cannot set a %d-byte stack\n", BADGE_MAIN_STACK);
        return 1;
    }
    if (pthread_create(&th, &attr, run, NULL) != 0) {
        fprintf(stderr, "cannot start the test thread\n");
        return 1;
    }
    pthread_join(th, NULL);
    printf("persistence under a %d-byte stack: %d checks, %d failed\n", BADGE_MAIN_STACK, checks, failures);
    return failures ? 1 : 0;
}
