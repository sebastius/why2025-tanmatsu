// An OPL3 (YMF262) for the music: opl_chip.cpp.
// SPDX-FileCopyrightText: 2026 Anne Jan Brouwer
// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Reset the chip, in OPL3 mode, for output at `rate` frames a second.
void opl_chip_init(int rate);
/// Two-operator voices: 18 (OPL3) or 9 (OPL2).
int opl_chip_voices(void);
/// Write register `reg`: 0x000-0x0ff the first bank, 0x100-0x1ff the second.
void opl_chip_write(int reg, int value);
/// Add `frames` stereo frames to `stereo`, times gain/128.
void opl_chip_render(int32_t *stereo, int frames, int gain);

#ifdef __cplusplus
}
#endif
