// An OPL3 (YMF262) for the music: ymfm's emulation (BSD-3-Clause, submodule ymfm/, unchanged).
//
// The real chip makes 49716 samples a second (14.318 MHz / 288), and at that rate ymfm takes 62% of a
// core on the badge. So the emulated chip runs on a slower clock, OPL_CHIP_SLOW halvings slower, and
// this file corrects what the clock changes, on the way to the chip:
//   - pitch: each channel's frequency number is doubled per halving (or its block raised by one);
//   - envelopes: the OPL doubles a rate for each step of its 4 bit attack, decay and release rates,
//     so each of those rates is raised by one per halving (0, never, stays 0; 15 is the limit).
// What stays slower: the tremolo and vibrato LFOs, and the noise. The driver writes registers as for
// a real chip. The chip's samples are averaged or interpolated to the output rate.
//
// SPDX-FileCopyrightText: 2026 Anne Jan Brouwer
// SPDX-License-Identifier: MIT
#include "opl_chip.h"

#include <new>

#include "ymfm_opl.h"

#ifndef OPL_CHIP_SLOW
#define OPL_CHIP_SLOW 1  // 24858 Hz
#endif

namespace {

class quiet_interface : public ymfm::ymfm_interface {};

constexpr int      SLOW       = OPL_CHIP_SLOW;
constexpr uint32_t OPL3_CLOCK = 14318180u >> SLOW;
constexpr int      VOICES     = 18;

quiet_interface iface;
ymfm::ymf262*   chip;
alignas(ymfm::ymf262) unsigned char chip_store[sizeof(ymfm::ymf262)];

uint32_t native_rate;
uint32_t out_rate;
uint32_t acc;  // in units of 1/out_rate of a chip sample
int32_t  prev_l, prev_r, cur_l, cur_r;
uint8_t  shadow_a0[2][9], shadow_b0[2][9];  // frequency registers as the driver wrote them

void write_raw(int reg, int value) {
  if (reg & 0x100)
    chip->write_address_hi((uint8_t)reg);
  else
    chip->write_address((uint8_t)reg);
  chip->write_data((uint8_t)value);
}

int faster(int rate) {
  if (rate == 0) return 0;
  rate += SLOW;
  return rate > 15 ? 15 : rate;
}

void write_frequency(int bank, int ch) {
  int b0 = shadow_b0[bank][ch];
  int fnum = (shadow_a0[bank][ch] | (b0 & 3) << 8) << SLOW;
  int block = (b0 >> 2) & 7;
  while (fnum > 1023 && block < 7) {
    fnum >>= 1;
    block++;
  }
  if (fnum > 1023) fnum = 1023;
  int base = bank << 8;
  write_raw(base + 0xa0 + ch, fnum & 0xff);
  write_raw(base + 0xb0 + ch, (b0 & 0xe0) | block << 2 | fnum >> 8);
}

}  // namespace

extern "C" int opl_chip_voices(void) { return VOICES; }

extern "C" void opl_chip_init(int rate) {
  if (!chip) chip = new (chip_store) ymfm::ymf262(iface);
  chip->reset();
  native_rate = chip->sample_rate(OPL3_CLOCK);
  out_rate = rate > 0 ? (uint32_t)rate : 22050;
  acc = 0;
  prev_l = prev_r = cur_l = cur_r = 0;
  for (auto& b : shadow_a0)
    for (auto& r : b) r = 0;
  for (auto& b : shadow_b0)
    for (auto& r : b) r = 0;
  opl_chip_write(0x105, 0x01);  // OPL3 mode: 18 two-operator channels, stereo
  opl_chip_write(0x104, 0x00);  // no four-operator pairs
  opl_chip_write(0x001, 0x20);  // waveform select on
  opl_chip_write(0x0bd, 0x00);  // melodic mode, no rhythm section
}

extern "C" void opl_chip_write(int reg, int value) {
  if (!chip) return;
  int bank = reg >> 8 & 1, lo = reg & 0xff;
  if (SLOW) {
    if (lo >= 0x60 && lo <= 0x75) {  // attack rate, decay rate
      value = faster(value >> 4) << 4 | faster(value & 15);
    } else if (lo >= 0x80 && lo <= 0x95) {  // sustain level (unchanged), release rate
      value = (value & 0xf0) | faster(value & 15);
    } else if (lo >= 0xa0 && lo <= 0xa8) {
      shadow_a0[bank][lo - 0xa0] = (uint8_t)value;
      write_frequency(bank, lo - 0xa0);
      return;
    } else if (lo >= 0xb0 && lo <= 0xb8) {
      shadow_b0[bank][lo - 0xb0] = (uint8_t)value;
      write_frequency(bank, lo - 0xb0);
      return;
    }
  }
  write_raw(reg, value);
}

extern "C" void opl_chip_render(int32_t* stereo, int frames, int gain) {
  if (!chip) return;
  ymfm::ymf262::output_data out;
  for (int f = 0; f < frames; f++) {
    // The chip samples due by this output frame: averaged when there are several (a box filter), and
    // the output between the last two of them (linear interpolation) when the chip is slower.
    acc += native_rate;
    if (acc >= out_rate) {
      int32_t l = 0, r = 0, n = 0;
      while (acc >= out_rate) {
        acc -= out_rate;
        chip->generate(&out, 1);
        l += out.data[0];
        r += out.data[1];
        n++;
      }
      prev_l = cur_l;
      prev_r = cur_r;
      cur_l = n > 1 ? l / n : l;
      cur_r = n > 1 ? r / n : r;
    }
    // acc / out_rate: how far past the last chip sample this frame is (0..1); played one chip sample
    // late, between the last two.
    int32_t t = (int32_t)(((uint64_t)acc << 8) / out_rate);
    int32_t l = prev_l + (((cur_l - prev_l) * t) >> 8);
    int32_t r = prev_r + (((cur_r - prev_r) * t) >> 8);
    if (native_rate >= out_rate) {  // a sample per frame or more: no interpolation
      l = cur_l;
      r = cur_r;
    }
    // gain / 128, and 6 dB (x 2) for the headroom that opl_midi.c leaves in the chip.
    stereo[2 * f] += (l * gain) >> 6;
    stereo[2 * f + 1] += (r * gain) >> 6;
  }
}
