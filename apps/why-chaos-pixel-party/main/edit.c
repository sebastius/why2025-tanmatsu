// Text editor rules: see edit.h. No snprintf("%s") into fixed buffers: lengths are checked, then memcpy.
#include "edit.h"
#include <stdio.h>
#include <string.h>

// Field sizes come from the settings themselves, so changing a field in app.h changes its limit here too.
#define FIELD_SIZE(member) sizeof(((settings_t*)0)->member)

size_t edit_max_len(edit_field_t f) {
    switch (f) {
        case EDIT_VENUE: return FIELD_SIZE(venue_id) - 1;    // 23
        case EDIT_PASS: return FIELD_SIZE(passphrase) - 1;   // 47
        case EDIT_ZONE: return FIELD_SIZE(zone) - 1;         // 4 (CPC_ZONE_LEN)
        case EDIT_NICK: return FIELD_SIZE(nickname) - 1;     // 15
        case EDIT_HEX: return 7;                             // "#RRGGBB"
        default: return 0;
    }
}

bool edit_copy(char* dst, size_t dst_size, const char* src) {
    size_t n = strlen(src);
    if (n >= dst_size) return false;  // would not fit with its NUL: refuse rather than cut it off
    memcpy(dst, src, n + 1);
    return true;
}

void edit_begin(edit_field_t f, const settings_t* s, char* buf, size_t buf_size) {
    const char* src = f == EDIT_VENUE ? s->venue_id
                      : f == EDIT_PASS ? s->passphrase
                      : f == EDIT_ZONE ? s->zone
                      : f == EDIT_NICK ? s->nickname
                                       : "#";
    if (!edit_copy(buf, buf_size, src)) buf[0] = 0;
}

edit_status_t edit_insert(edit_field_t f, char* buf, size_t buf_size, char ch) {
    if (ch < 32 || ch > 126) return EDIT_BAD_CHAR;
    size_t len = strlen(buf);
    size_t max = edit_max_len(f);
    if (max > buf_size - 1) max = buf_size - 1;
    if (len >= max) return EDIT_FULL;
    buf[len]     = ch;
    buf[len + 1] = 0;
    return EDIT_OK;
}

void edit_backspace(char* buf) {
    size_t len = strlen(buf);
    if (len) buf[len - 1] = 0;
}

edit_status_t edit_commit(edit_field_t f, const char* buf, settings_t* s, cpc_rgb_t* colour) {
    size_t len = strlen(buf);
    if (len > edit_max_len(f)) return EDIT_TOO_LONG;
    switch (f) {
        case EDIT_VENUE:
            if (!len) return EDIT_EMPTY;
            return edit_copy(s->venue_id, sizeof(s->venue_id), buf) ? EDIT_OK : EDIT_TOO_LONG;
        case EDIT_PASS:
            if (len < EDIT_PASS_MIN) return EDIT_TOO_SHORT;
            return edit_copy(s->passphrase, sizeof(s->passphrase), buf) ? EDIT_OK : EDIT_TOO_LONG;
        case EDIT_ZONE: {
            char z[CPC_ZONE_LEN];
            cpc_zone_set(z, buf);  // upper case, NUL-padded; len <= CPC_ZONE_LEN was checked above
            if (!z[0]) return EDIT_EMPTY;
            memcpy(s->zone, z, CPC_ZONE_LEN);
            s->zone[CPC_ZONE_LEN] = 0;
            return EDIT_OK;
        }
        case EDIT_NICK:  // may be empty: anonymous
            return edit_copy(s->nickname, sizeof(s->nickname), buf) ? EDIT_OK : EDIT_TOO_LONG;
        case EDIT_HEX:
            return cpc_parse_hex(buf, colour) ? EDIT_OK : EDIT_BAD_COLOUR;
        default: return EDIT_OK;
    }
}

const char* edit_status_text(edit_status_t st, edit_field_t f, char* out, size_t out_size) {
    switch (st) {
        case EDIT_FULL:
        case EDIT_TOO_LONG: snprintf(out, out_size, "maximum %u characters", (unsigned)edit_max_len(f)); break;
        case EDIT_BAD_CHAR: snprintf(out, out_size, "only letters, digits and symbols"); break;
        case EDIT_EMPTY: snprintf(out, out_size, "this cannot be empty"); break;
        case EDIT_TOO_SHORT: snprintf(out, out_size, "passphrase: at least %d characters", EDIT_PASS_MIN); break;
        case EDIT_BAD_COLOUR: snprintf(out, out_size, "not a colour: use #RRGGBB"); break;
        default: snprintf(out, out_size, "ok"); break;
    }
    return out;
}
