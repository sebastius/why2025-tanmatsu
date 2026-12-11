#!/usr/bin/env bash
# Copy FFmpeg's static libraries from its build folder into components/ffmpeg/lib and prepare them for the badge:
#   1. bss_to_psram.py: their .bss to PSRAM (too big for the internal RAM)
#   2. iram_hot.py: the H.264 decoder's hottest functions to internal RAM (see that script)
# Usage: ffmpeg/install_libs.sh <ffmpeg build folder>
set -e
cd "$(dirname "$0")/.."
B=${1:?ffmpeg build folder}
T=${TOOLCHAIN_PREFIX:-$HOME/.espressif/tools/riscv32-esp-elf/esp-15.2.0_20251204/riscv32-esp-elf/bin/riscv32-esp-elf-}
L=components/ffmpeg/lib
cp "$B/libavcodec/libavcodec.a" "$B/libavformat/libavformat.a" "$B/libavutil/libavutil.a" $L/
python3 ffmpeg/bss_to_psram.py ${T}objdump ${T}objcopy $L/*.a
python3 ffmpeg/iram_hot.py ${T}objdump ${T}objcopy $L/libavcodec.a --to=.dram1 \
  "h264_cabac.o:422|init" "h264_mb.o:444|422|await" "h264chroma.o:_16_" "videodsp.o" "cabac.o"
  # "h264dsp.o::_8_c|_8\b" "h264idct.o::_8_c" "h264pred.o::_8\b|_8_c|_8\." "h264_slice.o::^\.text\.decode_slice$"
