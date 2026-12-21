// SHA-256 (FIPS 180-4), HMAC-SHA256 (RFC 2104), CRC32 (IEEE). Small, portable, no dependencies,
// so the badge and the desktop tests compute exactly the same thing.
#include <string.h>
#include "cpc/cpc.h"

typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t  buf[64];
    size_t   used;
} sha256_t;

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
    0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
    0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
    0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(sha256_t* s, const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) | ((uint32_t)p[4 * i + 2] << 8) | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i]        = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K[i] + w[i];
        uint32_t S0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha_init(sha256_t* s) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, iv, sizeof(iv));
    s->len  = 0;
    s->used = 0;
}

static void sha_update(sha256_t* s, const uint8_t* d, size_t n) {
    s->len += n;
    while (n) {
        size_t take = 64 - s->used;
        if (take > n) take = n;
        memcpy(s->buf + s->used, d, take);
        s->used += take;
        d += take;
        n -= take;
        if (s->used == 64) {
            sha_block(s, s->buf);
            s->used = 0;
        }
    }
}

static void sha_final(sha256_t* s, uint8_t out[32]) {
    uint64_t bits = s->len * 8;
    uint8_t  pad  = 0x80;
    sha_update(s, &pad, 1);
    uint8_t zero = 0;
    while (s->used != 56) sha_update(s, &zero, 1);
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_update(s, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i]     = (uint8_t)(s->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)s->h[i];
    }
}

void cpc_sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
    sha256_t s;
    sha_init(&s);
    sha_update(&s, data, len);
    sha_final(&s, out);
}

void cpc_hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* msg, size_t msg_len, uint8_t out[32]) {
    uint8_t k[64] = {0};
    if (key_len > 64) {
        cpc_sha256(key, key_len, k);
    } else {
        memcpy(k, key, key_len);
    }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; i++) {
        ipad[i] = k[i] ^ 0x36;
        opad[i] = k[i] ^ 0x5c;
    }
    sha256_t s;
    uint8_t  inner[32];
    sha_init(&s);
    sha_update(&s, ipad, 64);
    sha_update(&s, msg, msg_len);
    sha_final(&s, inner);
    sha_init(&s);
    sha_update(&s, opad, 64);
    sha_update(&s, inner, 32);
    sha_final(&s, out);
}

uint32_t cpc_crc32(const uint8_t* data, size_t len) {
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        c ^= data[i];
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
    }
    return c ^ 0xffffffffu;
}

bool cpc_ct_equal(const uint8_t* a, const uint8_t* b, size_t n) {
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d |= a[i] ^ b[i];
    return d == 0;
}

void cpc_venue_secret(const char* passphrase, uint8_t out[32]) {
    cpc_sha256((const uint8_t*)passphrase, strlen(passphrase), out);
}

uint32_t cpc_venue_token(const char* venue_id) {
    uint8_t h[32];
    cpc_sha256((const uint8_t*)venue_id, strlen(venue_id), h);
    return cpc_get32(h);
}

void cpc_device_key(const uint8_t venue_secret[32], uint32_t device_id, uint8_t out[32]) {
    uint8_t msg[9 + 4];
    memcpy(msg, "CPC-DEV-1", 9);
    cpc_put32(msg + 9, device_id);
    cpc_hmac_sha256(venue_secret, 32, msg, sizeof(msg), out);
}

// ---- challenge-response ----
// Transcript: label | beacon_id | zone | beacon_nonce | painter_nonce | device_id
static size_t transcript(const char* label, const cpc_auth_ctx_t* c, uint8_t* out) {
    size_t n = strlen(label);
    memcpy(out, label, n);
    cpc_put32(out + n, c->beacon_id);
    n += 4;
    memcpy(out + n, c->zone, CPC_ZONE_LEN);
    n += CPC_ZONE_LEN;
    memcpy(out + n, c->beacon_nonce, CPC_NONCE_LEN);
    n += CPC_NONCE_LEN;
    memcpy(out + n, c->painter_nonce, CPC_NONCE_LEN);
    n += CPC_NONCE_LEN;
    cpc_put32(out + n, c->device_id);
    return n + 4;
}

void cpc_auth_request(const cpc_auth_ctx_t* ctx, const uint8_t device_key[32], uint8_t out[CPC_AUTH_REQ_LEN]) {
    uint8_t t[64];
    size_t  n = transcript("CPC-AUTH-1", ctx, t);
    cpc_put32(out, ctx->device_id);
    memcpy(out + 4, ctx->painter_nonce, CPC_NONCE_LEN);
    cpc_hmac_sha256(device_key, 32, t, n, out + 4 + CPC_NONCE_LEN);
}

bool cpc_auth_parse(const uint8_t* in, size_t len, uint32_t* device_id, uint8_t painter_nonce[CPC_NONCE_LEN],
                    uint8_t mac[32]) {
    if (len != CPC_AUTH_REQ_LEN) return false;
    *device_id = cpc_get32(in);
    memcpy(painter_nonce, in + 4, CPC_NONCE_LEN);
    memcpy(mac, in + 4 + CPC_NONCE_LEN, 32);
    return true;
}

bool cpc_auth_check(const cpc_auth_ctx_t* ctx, const uint8_t device_key[32], const uint8_t mac[32]) {
    uint8_t t[64], want[32];
    size_t  n = transcript("CPC-AUTH-1", ctx, t);
    cpc_hmac_sha256(device_key, 32, t, n, want);
    return cpc_ct_equal(want, mac, 32);
}

void cpc_auth_beacon_proof(const cpc_auth_ctx_t* ctx, const uint8_t device_key[32], uint8_t out[CPC_AUTH_PROOF_LEN]) {
    uint8_t t[64], full[32];
    size_t  n = transcript("CPC-BCN-1", ctx, t);
    cpc_hmac_sha256(device_key, 32, t, n, full);
    memcpy(out, full, CPC_AUTH_PROOF_LEN);
}

void cpc_session_key(const cpc_auth_ctx_t* ctx, const uint8_t device_key[32], uint8_t out[32]) {
    uint8_t t[64];
    size_t  n = transcript("CPC-SESS-1", ctx, t);
    cpc_hmac_sha256(device_key, 32, t, n, out);
}
