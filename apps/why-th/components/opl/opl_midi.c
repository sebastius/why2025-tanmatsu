// MIDI on the OPL3, with the instrument bank of a Miles Sound System (AIL) game: a "Global Timbre
// Library" such as Theme Hospital's SOUND/SAMPLE.AD. Each timbre is a two-operator OPL voice.
//
// The bank file: entries of 6 bytes {patch, bank, offset (32 bit, little endian)}, ended by a patch or
// bank of 0xff. At each offset: a 16 bit length (14), a transpose byte, then the registers in this
// order: modulator 0x20 0x40 0x60 0x80 0xe0, feedback/connection 0xc0, carrier 0x20 0x40 0x60 0x80 0xe0.
// Bank 0 holds the General MIDI programs; bank 127 the drums of MIDI channel 10, by key, and there the
// transpose byte is the key the drum sounds at.
//
// SPDX-FileCopyrightText: 2026 Anne Jan Brouwer
// SPDX-License-Identifier: MIT
#include "opl_midi.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "opl_chip.h"

#define MAX_VOICES   18
#define DRUM_CHANNEL 9

typedef struct {
    bool    valid;
    int8_t  transpose;
    uint8_t reg[11];  // mod 20 40 60 80 e0, c0, car 20 40 60 80 e0
} timbre_t;

typedef struct {
    uint8_t  program;
    uint8_t  volume, expression, pan;
    bool     sustain;
    int      bend;        // -8192..8191
    int      bend_range;  // semitones
    uint8_t  rpn_msb, rpn_lsb;
} channel_t;

typedef struct {
    bool            on;         // key held (or sustained)
    bool            sustained;  // released while the pedal was down
    int8_t          channel;    // -1: never used
    uint8_t         key;        // the MIDI key that started it
    uint8_t         velocity;
    int             note;  // the note it sounds at, before the bend
    const timbre_t *timbre;
    uint32_t        stamp;
    uint8_t         b0;  // the last block/fnum high byte, for the key off
} voice_t;

static timbre_t  melodic[128], drums[128];
static channel_t channels[16];
static voice_t   voices[MAX_VOICES];
static int       VOICES = MAX_VOICES;  // the chip's: 18 (OPL3) or 9 (OPL2)
static uint32_t  clock_stamp;
static uint8_t   atten[128];  // attenuation for a MIDI level 0..127, in the OPL's 0.75 dB steps
static float     native_rate = 49716.0f;
static bool      have_bank;

static const uint8_t op_offset[9] = {0x00, 0x01, 0x02, 0x08, 0x09, 0x0a, 0x10, 0x11, 0x12};

static int reg_base(int voice) { return voice < 9 ? 0 : 0x100; }
static int chan_of(int voice) { return voice < 9 ? voice : voice - 9; }

bool opl_midi_load_bank(const uint8_t *data, size_t size) {
    memset(melodic, 0, sizeof(melodic));
    memset(drums, 0, sizeof(drums));
    int n = 0;
    for (size_t i = 0; i + 6 <= size; i += 6) {
        uint8_t patch = data[i], bank = data[i + 1];
        if (patch == 0xff || bank == 0xff) break;
        uint32_t off = data[i + 2] | data[i + 3] << 8 | data[i + 4] << 16 | (uint32_t)data[i + 5] << 24;
        if (off + 14 > size || (data[off] | data[off + 1] << 8) < 14 || patch > 127) continue;
        timbre_t *t = bank == 0 ? &melodic[patch] : bank == 127 ? &drums[patch] : NULL;
        if (!t) continue;
        t->valid     = true;
        t->transpose = (int8_t)data[off + 2];
        memcpy(t->reg, data + off + 3, 11);
        n++;
    }
    have_bank = n > 0;
    return have_bank;
}

bool opl_midi_has_bank(void) { return have_bank; }

static void key_off(int v) {
    opl_chip_write(reg_base(v) + 0xb0 + chan_of(v), voices[v].b0 & ~0x20);
    voices[v].on        = false;
    voices[v].sustained = false;
    voices[v].stamp     = ++clock_stamp;
}

// Frequency of the voice's note with its channel's bend, written with the key on or off.
static void write_pitch(int v, bool key) {
    voice_t   *vo = &voices[v];
    channel_t *ch = &channels[vo->channel];
    float      semis = (float)vo->note + (float)ch->bend * (float)ch->bend_range / 8192.0f;
    float      hz    = 440.0f * exp2f((semis - 69.0f) / 12.0f);
    int        block = 0, fnum = 0;
    for (block = 0; block < 8; block++) {
        fnum = (int)(hz * (float)(1 << (20 - block)) / native_rate + 0.5f);
        if (fnum < 1024) break;
    }
    if (block > 7) {
        block = 7;
        fnum  = 1023;
    }
    int c  = chan_of(v), base = reg_base(v);
    vo->b0 = (uint8_t)((key ? 0x20 : 0) | block << 2 | (fnum >> 8 & 3));
    opl_chip_write(base + 0xa0 + c, fnum & 0xff);
    opl_chip_write(base + 0xb0 + c, vo->b0);
}

// Every voice 6 dB (8 steps of 0.75 dB) quieter than the bank says, and opl_chip_render 6 dB louder after the
// chip: at full level, the loudest chords of CANDY and FORTUNE went past the chip's 16-bit output and clipped.
#define HEADROOM 8

static int level_of(int tl_reg, int extra) {
    int tl = (tl_reg & 0x3f) + extra;
    return (tl_reg & 0xc0) | (tl > 63 ? 63 : tl);
}

// Volume and pan of a voice: from its velocity and its channel.
static void write_level(int v) {
    voice_t        *vo = &voices[v];
    channel_t      *ch = &channels[vo->channel];
    const timbre_t *t  = vo->timbre;
    int             c = chan_of(v), base = reg_base(v), mod = base + op_offset[c], car = mod + 3;
    int             extra = HEADROOM + atten[vo->velocity] + atten[ch->volume] + atten[ch->expression];
    bool            additive = t->reg[5] & 1;
    opl_chip_write(car + 0x40, level_of(t->reg[7], extra));
    opl_chip_write(mod + 0x40, additive ? level_of(t->reg[1], extra) : t->reg[1]);
    int pan = ch->pan < 44 ? 0x10 : ch->pan > 84 ? 0x20 : 0x30;
    opl_chip_write(base + 0xc0 + c, (t->reg[5] & 0x0f) | pan);
}

static void write_timbre(int v) {
    const timbre_t *t = voices[v].timbre;
    int             c = chan_of(v), mod = reg_base(v) + op_offset[c], car = mod + 3;
    opl_chip_write(mod + 0x40, 0x3f);  // silent while the envelope changes
    opl_chip_write(car + 0x40, 0x3f);
    opl_chip_write(mod + 0x20, t->reg[0]);
    opl_chip_write(mod + 0x60, t->reg[2]);
    opl_chip_write(mod + 0x80, t->reg[3]);
    opl_chip_write(mod + 0xe0, t->reg[4]);
    opl_chip_write(car + 0x20, t->reg[6]);
    opl_chip_write(car + 0x60, t->reg[8]);
    opl_chip_write(car + 0x80, t->reg[9]);
    opl_chip_write(car + 0xe0, t->reg[10]);
}

static int voices_peak;  // most voices keyed at once, for opl_midi_peak_voices()

int opl_midi_peak_voices(void) {
    int p       = voices_peak;
    voices_peak = 0;
    return p;
}

static int pick_voice(void) {
    int best = -1;
    // A voice that is not sounding, released the longest ago.
    for (int v = 0; v < VOICES; v++)
        if (!voices[v].on && (best < 0 || voices[v].stamp < voices[best].stamp)) best = v;
    if (best >= 0) return best;
    // All busy: the oldest one.
    best = 0;
    for (int v = 1; v < VOICES; v++)
        if (voices[v].stamp < voices[best].stamp) best = v;
    key_off(best);
    return best;
}

static void note_on(int channel, int key, int velocity) {
    const timbre_t *t;
    int             note;
    if (channel == DRUM_CHANNEL) {
        t    = &drums[key];
        note = t->transpose ? t->transpose : key;
    } else {
        t    = &melodic[channels[channel].program];
        note = key + t->transpose;
    }
    if (!t->valid) return;
    if (note < 0) note = 0;
    if (note > 127) note = 127;
    int      v  = pick_voice();
    voice_t *vo = &voices[v];
    if (vo->on) key_off(v);
    if (vo->timbre != t) {
        vo->timbre = t;
        write_timbre(v);
    }
    vo->channel   = (int8_t)channel;
    vo->key       = (uint8_t)key;
    vo->velocity  = (uint8_t)velocity;
    vo->note      = note;
    vo->on        = true;
    vo->sustained = false;
    vo->stamp     = ++clock_stamp;
    write_level(v);
    write_pitch(v, true);
    int keyed = 0;
    for (int i = 0; i < VOICES; i++) keyed += voices[i].on;
    if (keyed > voices_peak) voices_peak = keyed;
}

static void note_off(int channel, int key) {
    for (int v = 0; v < VOICES; v++) {
        voice_t *vo = &voices[v];
        if (vo->on && !vo->sustained && vo->channel == channel && vo->key == key) {
            if (channels[channel].sustain)
                vo->sustained = true;
            else
                key_off(v);
        }
    }
}

static void each_voice_of(int channel, void (*fn)(int v)) {
    for (int v = 0; v < VOICES; v++)
        if (voices[v].on && voices[v].channel == channel) fn(v);
}

static void bend_voice(int v) { write_pitch(v, true); }

static void release_sustained(int v) {
    if (voices[v].sustained) key_off(v);
}

static void reset_channel(int c) {
    channel_t *ch  = &channels[c];
    ch->volume     = 100;
    ch->expression = 127;
    ch->pan        = 64;
    ch->sustain    = false;
    ch->bend       = 0;
    ch->bend_range = 2;
    ch->rpn_msb = ch->rpn_lsb = 127;
}

void opl_midi_reset(int rate) {
    (void)rate;
    opl_chip_init(rate);
    VOICES = opl_chip_voices();
    native_rate = 49716.0f;
    for (int i = 1; i < 128; i++) {
        float db = -20.0f * log10f((float)i / 127.0f);
        int   a  = (int)(db / 0.75f + 0.5f);
        atten[i] = (uint8_t)(a > 63 ? 63 : a);
    }
    atten[0] = 63;
    memset(voices, 0, sizeof(voices));
    for (int v = 0; v < VOICES; v++) voices[v].channel = -1;
    for (int c = 0; c < 16; c++) {
        reset_channel(c);
        channels[c].program = 0;
    }
}

void opl_midi_all_off(void) {
    for (int v = 0; v < VOICES; v++)
        if (voices[v].on) key_off(v);
    for (int c = 0; c < 16; c++) reset_channel(c);
}

void opl_midi_event(uint8_t status, uint8_t a, uint8_t b) {
    int c = status & 0x0f;
    switch (status & 0xf0) {
        case 0x80: note_off(c, a); break;
        case 0x90:
            if (b)
                note_on(c, a, b);
            else
                note_off(c, a);
            break;
        case 0xc0: channels[c].program = a & 0x7f; break;
        case 0xe0:
            channels[c].bend = ((b << 7) | a) - 8192;
            each_voice_of(c, bend_voice);
            break;
        case 0xb0: {
            channel_t *ch = &channels[c];
            switch (a) {
                case 7:
                case 11:
                case 10:
                    if (a == 7) ch->volume = b;
                    if (a == 11) ch->expression = b;
                    if (a == 10) ch->pan = b;
                    for (int v = 0; v < VOICES; v++)
                        if (voices[v].on && voices[v].channel == c) write_level(v);
                    break;
                case 64:
                    ch->sustain = b >= 64;
                    if (!ch->sustain) each_voice_of(c, release_sustained);
                    break;
                case 101: ch->rpn_msb = b; break;
                case 100: ch->rpn_lsb = b; break;
                case 6:
                    if (ch->rpn_msb == 0 && ch->rpn_lsb == 0) ch->bend_range = b > 24 ? 24 : b;
                    break;
                case 120:
                case 123:
                    for (int v = 0; v < VOICES; v++)
                        if (voices[v].on && voices[v].channel == c) key_off(v);
                    break;
                case 121: reset_channel(c); break;
            }
            break;
        }
    }
}
