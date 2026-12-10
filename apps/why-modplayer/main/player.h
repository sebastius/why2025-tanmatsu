// The module player: libxmp in a task on core 1 that writes 44.1 kHz stereo to the speaker.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "xmp.h"

#define PLAYER_RATE  44100
#define SCOPE_FRAMES 1024  // the last mixed frames (mono), for the oscilloscope and the spectrum

bool player_init(void);
// Stop the current module and start this one. false (with a reason in err) when it does not load.
bool player_load(const char* path, char* err, size_t err_len);
void player_restart(void);
void player_set_paused(bool paused);
bool player_paused(void);
bool player_loaded(void);
// True once, when the module has played to its end.
bool player_take_finished(void);
// Jump to the next (+1) or previous (-1) position in the order list.
void player_seek_position(int dir);

// A copy of the current frame (position, row, tempo, channels), taken after the last mixed block.
void player_frame(struct xmp_frame_info* out);
// The loaded module. Its patterns and instruments stay valid until the next player_load; hold player_lock()
// while reading them, so that a load does not free them underneath.
struct xmp_module* player_module(void);
void               player_lock(void);
void               player_unlock(void);

// The last SCOPE_FRAMES mono samples, oldest first.
void player_scope(int16_t* out);
// Peak level of the last block, 0..1, and per channel 0..1 from the channel volumes.
float player_level(void);
