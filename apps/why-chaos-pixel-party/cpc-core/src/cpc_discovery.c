// Advertisement codec (public metadata only) and beacon selection with smoothing, dwell and hysteresis.
#include <string.h>
#include "cpc/cpc.h"

// Manufacturer data: company 0xFFFF (LE) | 'C' 'P' | major minor | venue_token(4) | beacon_id(4) | zone(4) | flags
void cpc_adv_encode(const cpc_adv_t* a, uint8_t o[CPC_ADV_MFG_LEN]) {
    o[0] = 0xFF;
    o[1] = 0xFF;
    o[2] = 'C';
    o[3] = 'P';
    o[4] = a->proto_major;
    o[5] = a->proto_minor;
    cpc_put32(o + 6, a->venue_token);
    cpc_put32(o + 10, a->beacon_id);
    memcpy(o + 14, a->zone, CPC_ZONE_LEN);
    o[18] = a->flags;
}

bool cpc_adv_decode(const uint8_t* m, size_t len, cpc_adv_t* a) {
    if (!m || len != CPC_ADV_MFG_LEN || m[0] != 0xFF || m[1] != 0xFF || m[2] != 'C' || m[3] != 'P') return false;
    a->proto_major = m[4];
    a->proto_minor = m[5];
    if (a->proto_major != CPC_PROTO_MAJOR) return false;
    a->venue_token = cpc_get32(m + 6);
    a->beacon_id   = cpc_get32(m + 10);
    memcpy(a->zone, m + 14, CPC_ZONE_LEN);
    a->flags = m[18];
    return a->beacon_id != 0;
}

void cpc_selector_init(cpc_selector_t* s, uint32_t venue_token) {
    memset(s, 0, sizeof(*s));
    s->venue_token   = venue_token;
    s->min_rssi      = -90.0f;
    s->dwell_ms      = 1500;
    s->stale_ms      = 5000;
    s->hysteresis_db = 8.0f;
}

static cpc_beacon_seen_t* find(cpc_selector_t* s, uint32_t id) {
    for (int i = 0; i < CPC_MAX_BEACONS; i++)
        if (s->b[i].used && s->b[i].adv.beacon_id == id) return &s->b[i];
    return NULL;
}

const cpc_beacon_seen_t* cpc_selector_find(const cpc_selector_t* s, uint32_t id) {
    return find((cpc_selector_t*)s, id);
}

void cpc_selector_seen(cpc_selector_t* s, const cpc_adv_t* adv, int rssi, uint32_t now) {
    if (adv->venue_token != s->venue_token) return;  // another venue: ignore
    cpc_beacon_seen_t* b = find(s, adv->beacon_id);
    if (!b) {
        // a free slot, else the weakest one
        for (int i = 0; i < CPC_MAX_BEACONS && !b; i++)
            if (!s->b[i].used) b = &s->b[i];
        if (!b) {
            b = &s->b[0];
            for (int i = 1; i < CPC_MAX_BEACONS; i++)
                if (s->b[i].rssi_ema < b->rssi_ema) b = &s->b[i];
        }
        memset(b, 0, sizeof(*b));
        b->used          = true;
        b->rssi_ema      = (float)rssi;
        b->first_seen_ms = now;
    } else {
        // gap: start the dwell again
        if (now - b->last_seen_ms > s->stale_ms) b->first_seen_ms = now;
        b->rssi_ema = 0.8f * b->rssi_ema + 0.2f * (float)rssi;
    }
    b->adv          = *adv;
    b->last_seen_ms = now;
}

void cpc_selector_expire(cpc_selector_t* s, uint32_t now) {
    for (int i = 0; i < CPC_MAX_BEACONS; i++)
        if (s->b[i].used && now - s->b[i].last_seen_ms > s->stale_ms) s->b[i].used = false;
}

static bool eligible(const cpc_selector_t* s, const cpc_beacon_seen_t* b, uint32_t now) {
    return b && b->used && (b->adv.flags & CPC_ADV_FLAG_OPEN) && now - b->last_seen_ms <= s->stale_ms &&
           b->rssi_ema >= s->min_rssi && now - b->first_seen_ms >= s->dwell_ms;
}

uint32_t cpc_selector_choose(const cpc_selector_t* s, cpc_select_mode_t mode, uint32_t wanted, uint32_t current,
                             uint32_t now) {
    if (mode == CPC_SELECT_MANUAL) {
        // the user's choice, as long as it is heard at all (no RSSI threshold, no dwell)
        const cpc_beacon_seen_t* b = cpc_selector_find(s, wanted);
        return (b && now - b->last_seen_ms <= s->stale_ms) ? wanted : (current == wanted ? current : 0);
    }
    if (mode == CPC_SELECT_PREFERRED && wanted) {
        const cpc_beacon_seen_t* p = cpc_selector_find(s, wanted);
        if (p && eligible(s, p, now)) return wanted;
    }
    const cpc_beacon_seen_t* cur  = current ? cpc_selector_find(s, current) : NULL;
    const cpc_beacon_seen_t* best = NULL;
    for (int i = 0; i < CPC_MAX_BEACONS; i++)
        if (eligible(s, &s->b[i], now) && (!best || s->b[i].rssi_ema > best->rssi_ema)) best = &s->b[i];
    if (cur && now - cur->last_seen_ms <= s->stale_ms) {
        // stay unless another is clearly stronger (hysteresis): no flapping between neighbours
        if (best && best != cur && best->rssi_ema > cur->rssi_ema + s->hysteresis_db) return best->adv.beacon_id;
        return current;
    }
    if (current && !cur) {
        // connected beacon not heard (a connected peripheral may stop advertising): keep the link
        return current;
    }
    return best ? best->adv.beacon_id : 0;
}

int cpc_selector_list(const cpc_selector_t* s, const cpc_beacon_seen_t** out, int max) {
    int n = 0;
    for (int i = 0; i < CPC_MAX_BEACONS && n < max; i++)
        if (s->b[i].used) out[n++] = &s->b[i];
    for (int i = 1; i < n; i++)  // insertion sort, strongest first
        for (int j = i; j > 0 && out[j]->rssi_ema > out[j - 1]->rssi_ema; j--) {
            const cpc_beacon_seen_t* t = out[j];
            out[j]                     = out[j - 1];
            out[j - 1]                 = t;
        }
    return n;
}
