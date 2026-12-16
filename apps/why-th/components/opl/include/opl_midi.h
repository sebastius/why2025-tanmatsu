// MIDI on the OPL3 with a Miles (AIL) timbre bank: opl_midi.c. Standard MIDI files: midi_file.c.
// SPDX-FileCopyrightText: 2026 Anne Jan Brouwer
// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Read a Global Timbre Library (such as Theme Hospital's SOUND/SAMPLE.AD). The data may be freed after.
bool opl_midi_load_bank(const uint8_t *data, size_t size);
bool opl_midi_has_bank(void);
/// Reset the chip and every channel, for output at `rate` frames a second.
void opl_midi_reset(int rate);
/// Every note off, every controller back to its default.
void opl_midi_all_off(void);
/// The most voices sounding at once since the last call.
int opl_midi_peak_voices(void);
/// One channel message (status 0x80-0xef).
void opl_midi_event(uint8_t status, uint8_t a, uint8_t b);

/// A Standard MIDI File (format 0 or 1), played into opl_midi_event().
typedef struct midi_file midi_file_t;
/// Parse `data` (kept, not copied: keep it while the file lives). NULL: not a MIDI file.
midi_file_t *midi_file_open(const uint8_t *data, size_t size);
void         midi_file_close(midi_file_t *mf);
/// Back to the start.
void midi_file_rewind(midi_file_t *mf);
/// Play the events of the next `frames` output frames at `rate`, mixing the OPL into `stereo` (times
/// gain/128). Returns false when the file has ended (the rest of the frames stays silent).
bool midi_file_render(midi_file_t *mf, int32_t *stereo, int frames, int rate, int gain);

#ifdef __cplusplus
}
#endif
