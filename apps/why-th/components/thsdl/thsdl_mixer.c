// SDL_mixer stand-in for CorsixTH: sound effect channels, mixed into 16 bit stereo for the platform's
// audio output. Chunks keep the format of their WAV (8 or 16 bit, mono or stereo, any rate) and are
// resampled while mixing, so they take no more memory than the WAV itself. Music: MIDI files (CorsixTH turns
// the game's XMI into MIDI) on an emulated OPL3 with the game's own AdLib instrument bank (components/opl).
//
// SPDX-License-Identifier: MIT
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "SDL_mixer.h"
#include "opl_midi.h"
#include "thsdl_platform.h"

typedef struct {
    Mix_Chunk pub;
    int       rate;
    int       channels;  // 1 or 2
    int       bits;      // 8 (unsigned) or 16 (signed)
    Uint32    frames;
} chunk_t;

typedef struct {
    chunk_t *chunk;
    Uint32   pos;   // 16.16 source frames
    Uint32   step;  // 16.16 source frames per output frame
    int      loops;
    int      volume;
    bool     paused;
} channel_t;

#define MAX_CHANNELS 64
static channel_t   channels[MAX_CHANNELS];
static int         channel_count = 8;
static int         out_rate;
static bool        opened;
static void      (*finished_cb)(int channel);
static atomic_uint_least64_t finished_mask;  // channels that ended, reported from the event loop
static const char *mix_error = "";

// The music (further down)
struct _Mix_Music {
    Uint8       *data;
    midi_file_t *file;
};

static Mix_Music  *music_now;  // playing (under the audio lock)
static int         music_loops;  // plays left after this one; -1: for ever
static bool        music_paused;
static int         music_volume = MIX_MAX_VOLUME;
static void      (*music_finished_cb)(void);
static atomic_bool music_ended;  // reported from the event loop


const char *Mix_GetError(void) { return mix_error; }

int Mix_OpenAudio(int frequency, Uint16 format, int nchannels, int chunksize) {
    (void)format;
    (void)nchannels;
    (void)chunksize;
    if (opened) return 0;
    out_rate = frequency > 0 ? frequency : MIX_DEFAULT_FREQUENCY;
    for (int i = 0; i < MAX_CHANNELS; i++) channels[i].volume = MIX_MAX_VOLUME;
    if (!thsdl_platform_audio_start(out_rate)) {
        mix_error = "No audio output";
        return -1;
    }
    opened = true;
    return 0;
}

void Mix_CloseAudio(void) {
    if (!opened) return;
    thsdl_platform_audio_stop();
    opened = false;
}

int Mix_QuerySpec(int *frequency, Uint16 *format, int *nchannels) {
    if (frequency) *frequency = out_rate;
    if (format) *format = AUDIO_S16SYS;
    if (nchannels) *nchannels = 2;
    return opened ? 1 : 0;
}

int Mix_AllocateChannels(int numchans) {
    if (numchans < 0) return channel_count;
    if (numchans > MAX_CHANNELS) numchans = MAX_CHANNELS;
    thsdl_platform_audio_lock();
    for (int i = numchans; i < channel_count; i++) channels[i].chunk = NULL;
    channel_count = numchans;
    thsdl_platform_audio_unlock();
    return channel_count;
}

void Mix_ChannelFinished(void (*cb)(int channel)) { finished_cb = cb; }

static Uint32 le32(const Uint8 *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((Uint32)p[3] << 24); }
static Uint16 le16(const Uint8 *p) { return (Uint16)(p[0] | (p[1] << 8)); }

static chunk_t *new_chunk(const Uint8 *pcm, Uint32 bytes, int rate, int nch, int bits) {
    chunk_t *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->pub.abuf = malloc(bytes ? bytes : 1);
    if (!c->pub.abuf) {
        free(c);
        return NULL;
    }
    memcpy(c->pub.abuf, pcm, bytes);
    c->pub.alen      = bytes;
    c->pub.allocated = 1;
    c->pub.volume    = MIX_MAX_VOLUME;
    c->rate          = rate;
    c->channels      = nch;
    c->bits          = bits;
    c->frames        = bytes / (nch * bits / 8);
    return c;
}

Mix_Chunk *Mix_LoadWAV_RW(SDL_RWops *src, int freesrc) {
    Mix_Chunk *result = NULL;
    Sint64     size   = SDL_RWsize(src);
    Uint8     *data   = size > 12 ? malloc((size_t)size) : NULL;
    if (!data || SDL_RWread(src, data, 1, (size_t)size) != (size_t)size || memcmp(data, "RIFF", 4) ||
        memcmp(data + 8, "WAVE", 4)) {
        mix_error = "Not a WAV file";
        goto out;
    }
    int    rate = 0, nch = 0, bits = 0, fmt = 0;
    size_t at   = 12;
    while (at + 8 <= (size_t)size) {
        Uint32 len = le32(data + at + 4);
        const Uint8 *body = data + at + 8;
        if (at + 8 + len > (size_t)size) len = (Uint32)(size - at - 8);
        if (!memcmp(data + at, "fmt ", 4) && len >= 16) {
            fmt  = le16(body);
            nch  = le16(body + 2);
            rate = (int)le32(body + 4);
            bits = le16(body + 14);
        } else if (!memcmp(data + at, "data", 4)) {
            if (fmt != 1 || (nch != 1 && nch != 2) || (bits != 8 && bits != 16) || rate <= 0) {
                mix_error = "Unsupported WAV format";
                goto out;
            }
            result = (Mix_Chunk *)new_chunk(body, len, rate, nch, bits);
            goto out;
        }
        at += 8 + len + (len & 1);
    }
    mix_error = "WAV without data";
out:
    free(data);
    if (freesrc) SDL_RWclose(src);
    return result;
}

Mix_Chunk *Mix_QuickLoad_RAW(Uint8 *mem, Uint32 len) {
    return (Mix_Chunk *)new_chunk(mem, len, out_rate ? out_rate : MIX_DEFAULT_FREQUENCY, 2, 16);
}

void Mix_FreeChunk(Mix_Chunk *chunk) {
    if (!chunk) return;
    thsdl_platform_audio_lock();
    for (int i = 0; i < MAX_CHANNELS; i++) {
        if (channels[i].chunk == (chunk_t *)chunk) {
            channels[i].chunk = NULL;
            atomic_fetch_or(&finished_mask, (uint64_t)1 << i);
        }
    }
    thsdl_platform_audio_unlock();
    free(chunk->abuf);
    free(chunk);
}

int Mix_VolumeChunk(Mix_Chunk *chunk, int volume) {
    if (!chunk) return -1;
    int prev = chunk->volume;
    if (volume >= 0) chunk->volume = (Uint8)(volume > MIX_MAX_VOLUME ? MIX_MAX_VOLUME : volume);
    return prev;
}

int Mix_Volume(int channel, int volume) {
    if (volume > MIX_MAX_VOLUME) volume = MIX_MAX_VOLUME;
    if (channel < 0) {
        int sum = 0;
        for (int i = 0; i < channel_count; i++) {
            sum += channels[i].volume;
            if (volume >= 0) channels[i].volume = volume;
        }
        return channel_count ? sum / channel_count : 0;
    }
    if (channel >= channel_count) return 0;
    int prev = channels[channel].volume;
    if (volume >= 0) channels[channel].volume = volume;
    return prev;
}

static int plays_since, peak_since;  // for thsdl_mixer_stats()

int Mix_PlayChannel(int channel, Mix_Chunk *chunk, int loops) {
    if (!chunk || !opened) return -1;
    chunk_t *c = (chunk_t *)chunk;
    thsdl_platform_audio_lock();
    if (channel < 0) {
        for (int i = 0; i < channel_count; i++) {
            if (!channels[i].chunk) {
                channel = i;
                break;
            }
        }
    }
    if (channel >= 0 && channel < channel_count) {
        channel_t *ch = &channels[channel];
        ch->chunk  = c;
        ch->pos    = 0;
        ch->step   = (Uint32)(((uint64_t)c->rate << 16) / (Uint32)out_rate);
        ch->loops  = loops;
        ch->paused = false;
        plays_since++;
    } else {
        channel = -1;
    }
    thsdl_platform_audio_unlock();
    if (channel < 0) mix_error = "No free channels available";
    return channel;
}

int Mix_HaltChannel(int channel) {
    thsdl_platform_audio_lock();
    for (int i = 0; i < channel_count; i++) {
        if ((channel < 0 || i == channel) && channels[i].chunk) {
            channels[i].chunk = NULL;
            atomic_fetch_or(&finished_mask, (uint64_t)1 << i);
        }
    }
    thsdl_platform_audio_unlock();
    return 0;
}

void Mix_Pause(int channel) {
    for (int i = 0; i < channel_count; i++)
        if (channel < 0 || i == channel) channels[i].paused = true;
}

void Mix_Resume(int channel) {
    for (int i = 0; i < channel_count; i++)
        if (channel < 0 || i == channel) channels[i].paused = false;
}

int Mix_Paused(int channel) {
    if (channel < 0) {
        int n = 0;
        for (int i = 0; i < channel_count; i++) n += channels[i].paused;
        return n;
    }
    return channel < channel_count && channels[channel].paused;
}

int Mix_RegisterEffect(int chan, Mix_EffectFunc_t f, Mix_EffectDone_t d, void *arg) {
    (void)chan;
    (void)f;
    (void)d;
    (void)arg;
    return 0;
}

int Mix_UnregisterAllEffects(int channel) {
    (void)channel;
    return 1;
}

void thsdl_mixer_poll(void) {
    if (atomic_exchange(&music_ended, false) && music_finished_cb) music_finished_cb();
    uint64_t done = atomic_exchange(&finished_mask, 0);
    for (int i = 0; done && i < MAX_CHANNELS; i++) {
        if (done & ((uint64_t)1 << i)) {
            done &= ~((uint64_t)1 << i);
            if (finished_cb) finished_cb(i);
        }
    }
}

static inline int sample_at(const chunk_t *c, Uint32 frame, int side) {
    if (c->channels == 1) side = 0;
    size_t i = (size_t)frame * c->channels + side;
    if (c->bits == 8) return ((int)c->pub.abuf[i] - 128) << 8;
    return (int16_t)le16(c->pub.abuf + i * 2);
}

// Mix every playing channel into `frames` stereo frames (called by the platform's audio output).
// For the platform's log: sounds started, and the loudest sample mixed, since the last call.
void       thsdl_mixer_stats(int *plays, int *peak) {
    *plays      = plays_since;
    *peak       = peak_since;
    plays_since = peak_since = 0;
}

static void music_mix(int32_t *acc, int frames);

void thsdl_mix(int16_t *out, int frames) {
    static int32_t acc[2 * 512];
    while (frames > 0) {
        int n = frames > 512 ? 512 : frames;
        memset(acc, 0, sizeof(int32_t) * 2 * n);
        for (int i = 0; i < channel_count; i++) {
            channel_t *ch = &channels[i];
            chunk_t   *c  = ch->chunk;
            if (!c || ch->paused) continue;
            int vol = c->pub.volume * ch->volume;  // 0..16384
            for (int f = 0; f < n; f++) {
                Uint32 frame = ch->pos >> 16;
                if (frame >= c->frames) {
                    if (ch->loops != 0) {
                        if (ch->loops > 0) ch->loops--;
                        ch->pos = 0;
                        frame   = 0;
                        if (c->frames == 0) break;
                    } else {
                        ch->chunk = NULL;
                        atomic_fetch_or(&finished_mask, (uint64_t)1 << i);
                        break;
                    }
                }
                acc[2 * f] += (sample_at(c, frame, 0) * vol) >> 14;
                acc[2 * f + 1] += (sample_at(c, frame, 1) * vol) >> 14;
                ch->pos += ch->step;
            }
        }
        music_mix(acc, n);
        for (int f = 0; f < 2 * n; f++) {
            int32_t v = acc[f];
            out[f]    = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            int a     = v < 0 ? -v : v;
            if (a > peak_since) peak_since = a;
        }
        out += 2 * n;
        frames -= n;
    }
}

// ---- music: Standard MIDI files on the OPL3 (components/opl)

bool thsdl_music_load_bank(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    static Uint8 bank[8192];
    size_t       n  = fread(bank, 1, sizeof(bank), f);
    fclose(f);
    return opl_midi_load_bank(bank, n);
}

int Mix_SetSoundFonts(const char *paths) {
    (void)paths;
    return 1;
}

Mix_Music *Mix_LoadMUS_RW(SDL_RWops *src, int freesrc) {
    Mix_Music *m    = NULL;
    Sint64     size = SDL_RWsize(src);
    Uint8     *data = size > 14 ? malloc((size_t)size) : NULL;
    if (!opl_midi_has_bank()) {
        mix_error = "No AdLib instrument bank (SOUND/SAMPLE.AD)";
    } else if (!data || SDL_RWread(src, data, 1, (size_t)size) != (size_t)size) {
        mix_error = "Could not read the music";
    } else if (!(m = calloc(1, sizeof(*m)))) {
        mix_error = "Out of memory";
    } else if (!(m->file = midi_file_open(data, (size_t)size))) {
        mix_error = "Not a MIDI file";
        free(m);
        m = NULL;
    } else {
        m->data = data;
        data    = NULL;
    }
    free(data);
    if (freesrc) SDL_RWclose(src);
    return m;
}

void Mix_FreeMusic(Mix_Music *music) {
    if (!music) return;
    thsdl_platform_audio_lock();
    if (music_now == music) {
        music_now = NULL;
        opl_midi_all_off();
    }
    thsdl_platform_audio_unlock();
    midi_file_close(music->file);
    free(music->data);
    free(music);
}

int Mix_PlayMusic(Mix_Music *music, int loops) {
    if (!music || !opened) {
        mix_error = "No music";
        return -1;
    }
    thsdl_platform_audio_lock();
    opl_midi_reset(out_rate);
    midi_file_rewind(music->file);
    music_now    = music;
    music_loops  = loops < 0 ? -1 : loops > 1 ? loops - 1 : 0;
    music_paused = false;
    thsdl_platform_audio_unlock();
    return 0;
}

int Mix_VolumeMusic(int volume) {
    int old = music_volume;
    if (volume >= 0) music_volume = volume > MIX_MAX_VOLUME ? MIX_MAX_VOLUME : volume;
    return old;
}

void Mix_PauseMusic(void) {
    thsdl_platform_audio_lock();
    music_paused = true;
    opl_midi_all_off();
    thsdl_platform_audio_unlock();
}

void Mix_ResumeMusic(void) { music_paused = false; }
int  Mix_PausedMusic(void) { return music_paused; }

int Mix_HaltMusic(void) {
    thsdl_platform_audio_lock();
    if (music_now) opl_midi_all_off();
    music_now = NULL;
    thsdl_platform_audio_unlock();
    return 0;
}

void Mix_HookMusicFinished(void (*music_finished)(void)) { music_finished_cb = music_finished; }

// In the audio task, with the audio lock held.
static void music_mix(int32_t *acc, int frames) {
    if (!music_now || music_paused || music_volume == 0) return;
    if (!midi_file_render(music_now->file, acc, frames, out_rate, music_volume)) {
        if (music_loops != 0) {
            if (music_loops > 0) music_loops--;
            opl_midi_all_off();
            midi_file_rewind(music_now->file);
        } else {
            music_now = NULL;
            atomic_store(&music_ended, true);
        }
    }
}
