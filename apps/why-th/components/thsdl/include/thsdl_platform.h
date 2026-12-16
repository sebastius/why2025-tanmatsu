// What a platform (the badge, or the host test build) gives thsdl. SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "SDL.h"

#ifdef __cplusplus
extern "C" {
#endif

// Milliseconds since start.
uint32_t thsdl_platform_ticks(void);
// Sleep (the event loop waits with this).
void thsdl_platform_sleep(uint32_t ms);
// Put the platform's input into the queue with thsdl_push_* (called from SDL_PollEvent / SDL_WaitEvent).
void thsdl_platform_poll(void);
// Start the audio output; it calls thsdl_mix() for blocks of signed 16 bit stereo samples.
bool thsdl_platform_audio_start(int rate);
void thsdl_platform_audio_stop(void);
// Keep the audio output out of thsdl_mix() while the mixer state changes.
void thsdl_platform_audio_lock(void);
void thsdl_platform_audio_unlock(void);

// For the platform:
int  thsdl_push_event(const SDL_Event *e);
void thsdl_push_key(SDL_Scancode scancode, bool down);
void thsdl_push_text(const char *utf8);
void thsdl_push_mouse_motion(int x, int y, int xrel, int yrel);
void thsdl_push_mouse_button(int button, bool down, int x, int y);
void thsdl_push_mouse_wheel(int x, int y);
void thsdl_mix(int16_t *stereo, int frames);
// Called from the event loop: reports finished channels to the game (thsdl_mixer.c).
void thsdl_mixer_poll(void);
// The AdLib instrument bank for the music (the game's SOUND/SAMPLE.AD). False: no music.
bool thsdl_music_load_bank(const char *path);
// Around the event queue: the platform may push events from its own task.
void thsdl_platform_event_lock(void);
void thsdl_platform_event_unlock(void);
// SDL_ShowCursor's state.
bool thsdl_cursor_shown(void);
// Sounds started and the loudest sample mixed since the last call (for a log).
void thsdl_mixer_stats(int *plays, int *peak);
// Whether the game wants typed text (a text box has the focus).
bool thsdl_text_input_active(void);
// The game's mouse position (game pixels), as the last motion event set it.
void thsdl_mouse_position(int *x, int *y);

#ifdef __cplusplus
}
#endif
