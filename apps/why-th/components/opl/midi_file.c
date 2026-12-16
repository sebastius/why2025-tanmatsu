// Standard MIDI Files (format 0 and 1) played into the OPL3 (opl_midi.c), timed to the output frame.
//
// Time is kept without floating point: one output frame is division * 1000000 / (tempo * rate) ticks,
// so `acc` counts the part of a tick that has passed in units of 1 / (tempo * rate) ticks, and each
// frame adds division * 1000000 to it.
//
// SPDX-FileCopyrightText: 2026 Anne Jan Brouwer
// SPDX-License-Identifier: MIT
#include <stdlib.h>
#include <string.h>

#include "opl_chip.h"
#include "opl_midi.h"

#define MAX_TRACKS 64

typedef struct {
    const uint8_t *start, *p, *end;
    uint32_t       next_tick;
    uint8_t        running;
    bool           done;
} track_t;

struct midi_file {
    int      ntracks;
    uint32_t division;
    uint32_t tempo;  // microseconds a quarter note
    uint32_t tick;
    uint64_t acc;
    track_t  tracks[MAX_TRACKS];
};

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static uint32_t varlen(track_t *t) {
    uint32_t v = 0;
    for (int i = 0; i < 4 && t->p < t->end; i++) {
        uint8_t c = *t->p++;
        v         = v << 7 | (c & 0x7f);
        if (!(c & 0x80)) return v;
    }
    return v;
}

static void track_start(track_t *t) {
    t->p         = t->start;
    t->running   = 0;
    t->done      = t->p >= t->end;
    t->next_tick = t->done ? 0 : varlen(t);
}

midi_file_t *midi_file_open(const uint8_t *data, size_t size) {
    if (size < 14 || memcmp(data, "MThd", 4) || be32(data + 4) < 6) return NULL;
    uint32_t division = data[12] << 8 | data[13];
    if (division == 0 || (division & 0x8000)) return NULL;  // SMPTE time: not used by games
    midi_file_t *mf = calloc(1, sizeof(*mf));
    if (!mf) return NULL;
    mf->division = division;
    size_t at    = 8 + be32(data + 4);
    while (at + 8 <= size && mf->ntracks < MAX_TRACKS) {
        uint32_t len = be32(data + at + 4);
        if (len > size - at - 8) len = (uint32_t)(size - at - 8);
        if (!memcmp(data + at, "MTrk", 4)) {
            track_t *t = &mf->tracks[mf->ntracks++];
            t->start   = data + at + 8;
            t->end     = t->start + len;
        }
        at += 8 + (size_t)len;
    }
    if (!mf->ntracks) {
        free(mf);
        return NULL;
    }
    midi_file_rewind(mf);
    return mf;
}

void midi_file_close(midi_file_t *mf) { free(mf); }

void midi_file_rewind(midi_file_t *mf) {
    mf->tempo = 500000;
    mf->tick  = 0;
    mf->acc   = 0;
    for (int i = 0; i < mf->ntracks; i++) track_start(&mf->tracks[i]);
}

// One event of track t; then its next delta time.
static void track_step(midi_file_t *mf, track_t *t, int rate) {
    if (t->p >= t->end) {
        t->done = true;
        return;
    }
    uint8_t status = *t->p;
    if (status & 0x80)
        t->p++;
    else
        status = t->running;
    if (status == 0xff) {  // meta event
        if (t->p >= t->end) {
            t->done = true;
            return;
        }
        uint8_t  type = *t->p++;
        uint32_t len  = varlen(t);
        if (len > (uint32_t)(t->end - t->p)) len = (uint32_t)(t->end - t->p);
        if (type == 0x2f) {
            t->done = true;
            return;
        }
        if (type == 0x51 && len >= 3) {
            uint32_t tempo = t->p[0] << 16 | t->p[1] << 8 | t->p[2];
            if (tempo) {  // keep the part of a tick that has passed
                uint64_t old_s = (uint64_t)mf->tempo * rate, new_s = (uint64_t)tempo * rate;
                mf->acc        = mf->acc * new_s / old_s;
                mf->tempo      = tempo;
            }
        }
        t->p += len;
    } else if (status == 0xf0 || status == 0xf7) {  // system exclusive
        uint32_t len = varlen(t);
        if (len > (uint32_t)(t->end - t->p)) len = (uint32_t)(t->end - t->p);
        t->p += len;
    } else if (status >= 0x80) {
        t->running = status;
        uint8_t a = 0, b = 0;
        if (t->p < t->end) a = *t->p++ & 0x7f;
        uint8_t kind = status & 0xf0;
        if (kind != 0xc0 && kind != 0xd0 && t->p < t->end) b = *t->p++ & 0x7f;
        opl_midi_event(status, a, b);
    } else {  // a data byte with no running status: broken track
        t->done = true;
        return;
    }
    if (t->p >= t->end)
        t->done = true;
    else
        t->next_tick += varlen(t);
}

bool midi_file_render(midi_file_t *mf, int32_t *stereo, int frames, int rate, int gain) {
    const uint64_t step = (uint64_t)mf->division * 1000000u;  // per output frame
    for (;;) {
        // Everything due now.
        bool     live = false;
        uint32_t next = UINT32_MAX;
        for (int i = 0; i < mf->ntracks; i++) {
            track_t *t = &mf->tracks[i];
            while (!t->done && t->next_tick <= mf->tick) track_step(mf, t, rate);
            if (!t->done) {
                live = true;
                if (t->next_tick < next) next = t->next_tick;
            }
        }
        if (!live) {
            opl_chip_render(stereo, frames, gain);  // let the last notes ring
            return false;
        }
        uint64_t s    = (uint64_t)mf->tempo * rate;
        uint64_t need = (uint64_t)(next - mf->tick) * s;
        uint64_t n    = need > mf->acc ? (need - mf->acc + step - 1) / step : 0;
        if (n >= (uint64_t)frames) {
            opl_chip_render(stereo, frames, gain);
            mf->acc += (uint64_t)frames * step;
            uint64_t ticks = mf->acc / s;
            mf->tick += (uint32_t)ticks;
            mf->acc -= ticks * s;
            return true;
        }
        opl_chip_render(stereo, (int)n, gain);
        stereo += 2 * n;
        frames -= (int)n;
        mf->acc += n * step;
        mf->acc -= need;
        mf->tick = next;
    }
}
