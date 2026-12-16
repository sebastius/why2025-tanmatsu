// Host test of the music path: XMI (CorsixTH's xmi2mid) -> MIDI -> OPL3 (components/opl) -> WAV, timed.
//   opl_render <SAMPLE.AD> <song.XMI> <out.wav> [rate] [gain: 128 full, 64 as the game's default music volume]
// SPDX-FileCopyrightText: 2026 Anne Jan Brouwer
// SPDX-License-Identifier: MIT
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "opl_chip.h"
#include "opl_midi.h"
#include "xmi2mid.h"

static std::vector<uint8_t> slurp(const char* path) {
  std::vector<uint8_t> v;
  FILE* f = std::fopen(path, "rb");
  if (!f) { std::perror(path); std::exit(1); }
  int c;
  while ((c = std::fgetc(f)) != EOF) v.push_back((uint8_t)c);
  std::fclose(f);
  return v;
}

static void put32(FILE* f, uint32_t v) { std::fwrite(&v, 4, 1, f); }
static void put16(FILE* f, uint16_t v) { std::fwrite(&v, 2, 1, f); }

int main(int argc, char** argv) {
  if (argc < 4) { std::fprintf(stderr, "opl_render SAMPLE.AD song.XMI out.wav [rate] [gain]\n"); return 2; }
  int rate = argc > 4 ? std::atoi(argv[4]) : 22050;
  int gain = argc > 5 ? std::atoi(argv[5]) : 128;
  auto bank = slurp(argv[1]);
  if (!opl_midi_load_bank(bank.data(), bank.size())) { std::fprintf(stderr, "bad bank\n"); return 1; }
  auto xmi = slurp(argv[2]);
  size_t mlen = 0;
  uint8_t* mid;
  if (xmi.size() > 4 && !std::memcmp(xmi.data(), "MThd", 4)) {  // a MIDI file as it is
    mid = new uint8_t[xmi.size()];
    std::memcpy(mid, xmi.data(), xmi.size());
    mlen = xmi.size();
  } else {
    mid = transcode_xmi_to_midi(xmi.data(), xmi.size(), &mlen);
  }
  if (!mid) { std::fprintf(stderr, "xmi2mid failed\n"); return 1; }
  if (getenv("MIDI_OUT")) {  // also write the MIDI file (for the badge's benchmark)
    FILE* mo = std::fopen(getenv("MIDI_OUT"), "wb");
    std::fwrite(mid, 1, mlen, mo);
    std::fclose(mo);
  }
  midi_file_t* mf = midi_file_open(mid, mlen);
  if (!mf) { std::fprintf(stderr, "not a MIDI file\n"); return 1; }
  opl_midi_reset(rate);
  std::vector<int16_t> pcm;
  int32_t acc[2 * 256];
  auto t0 = std::chrono::steady_clock::now();
  bool more = true;
  int tail = rate * 2;  // two seconds after the end
  while ((more || tail > 0) && pcm.size() < (size_t)rate * 2 * 600) {
    std::memset(acc, 0, sizeof(acc));
    more = midi_file_render(mf, acc, 256, rate, gain) && more;
    if (!more) tail -= 256;
    for (int i = 0; i < 512; i++) pcm.push_back((int16_t)(acc[i] > 32767 ? 32767 : acc[i] < -32768 ? -32768 : acc[i]));
  }
  double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  double audio = pcm.size() / 2.0 / rate;
  int peak = 0;
  for (auto s : pcm) peak = std::max(peak, std::abs((int)s));
  std::printf("peak voices %d of %d; ", opl_midi_peak_voices(), opl_chip_voices());
  std::printf("%s: %.1f s of music in %.3f s (%.1f%% of real time), peak %d\n", argv[2], audio, secs, 100 * secs / audio, peak);
  FILE* f = std::fopen(argv[3], "wb");
  std::fwrite("RIFF", 1, 4, f); put32(f, 36 + pcm.size() * 2); std::fwrite("WAVEfmt ", 1, 8, f);
  put32(f, 16); put16(f, 1); put16(f, 2); put32(f, rate); put32(f, rate * 4); put16(f, 4); put16(f, 16);
  std::fwrite("data", 1, 4, f); put32(f, pcm.size() * 2); std::fwrite(pcm.data(), 2, pcm.size(), f);
  std::fclose(f);
  midi_file_close(mf);
  delete[] mid;
}
