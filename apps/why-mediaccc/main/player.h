#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum { PS_IDLE, PS_OPENING, PS_PLAYING, PS_ENDED, PS_ERROR } pstate_t;

// What the H.264 decoder may skip (the values are kept in NVS):
//   Q_ADAPTIVE: the B-frames nothing refers to, and when behind all B-frames (about 8 fps, now and then a dropped frame)
//   Q_STEADY:   all B-frames, always: only the P-frames (6.25 fps for 25 fps streams, steady)
//   Q_FULL:     nothing (does not keep up with the SD streams)
typedef enum { Q_ADAPTIVE, Q_STEADY, Q_FULL } quality_t;

// Play a file on the SD card or a URL, from start seconds. video: decode the picture (false: audio only).
bool        player_start(const char* src, bool is_url, bool video, double start);
void        player_stop(void);
void        player_pause(bool on);
bool        player_paused(void);
void        player_seek(double seconds);
double      player_time(void);      // the playing position
double      player_duration(void);
pstate_t    player_state(void);
const char* player_error(void);
bool        player_buffering(void);  // waiting for data
bool        player_has_video(void);
int         player_audio_tracks(void);
int         player_audio_track(void);
void        player_next_audio_track(void);
void        player_set_quality(quality_t q);
void        player_stats(float* fps, int* dropped, int* kbps, double* buffered_s);
