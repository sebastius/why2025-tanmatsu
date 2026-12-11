# FFmpeg for the badge

`components/ffmpeg/lib` holds FFmpeg 7.1.1 static libraries (H.264 + AAC decoders, MOV demuxer), built for the
ESP32-P4 (RISC-V) with the ESP-IDF toolchain. To rebuild them:

1. Unpack the FFmpeg 7.1.1 source and patch it:
   `patch_8bit.py <src>`, `patch_tx.py <src>`, `patch_chroma.py <src>`.
2. Configure in a separate build folder:
   ```
   <src>/configure --enable-cross-compile --cross-prefix=<toolchain>/riscv32-esp-elf- --arch=riscv --target-os=none \
     --disable-asm --disable-inline-asm --disable-runtime-cpudetect --enable-pthreads --disable-w32threads \
     --disable-os2threads --disable-programs --disable-doc --disable-network --disable-autodetect --disable-iconv \
     --disable-everything --enable-decoder='h264,aac' --enable-parser='h264,aac' --enable-demuxer=mov \
     --disable-avdevice --disable-swresample --disable-swscale --disable-avfilter --disable-debug --enable-small \
     --extra-cflags='--specs=picolibc.specs -march=rv32imafc_zicsr_zifencei_zaamo_zalrsc -mabi=ilp32f -ffunction-sections -fdata-sections -Wno-error=incompatible-pointer-types' \
     --extra-ldflags='--specs=picolibc.specs -march=rv32imafc_zicsr_zifencei_zaamo_zalrsc -mabi=ilp32f'
   ```
3. Unaligned access: the P4 reads unaligned words in hardware, but GCC's default RISC-V tuning turns every
   unaligned read into four byte loads (motion compensation became 3x slower). In the build folder:
   - `config.h`: `#define HAVE_FAST_UNALIGNED 1`
   - `ffbuild/config.mak`, the `CFLAGS` line: add `-mno-strict-align -mtune=esp-base` after `-Os`.
4. `make`, but build these objects at `-O3` (change `-Os` to `-O3` in config.mak, make them, change it back):
   libavcodec: h264_cabac h264_mb h264qpel h264dsp h264_loopfilter h264idct h264pred h264chroma h264_slice cabac
   videodsp h264_direct h264dec h264_picture h264_refs aacdec aacdec_float aacsbr sbrdsp aacps_float aacpsdsp_float;
   libavutil: tx_float float_dsp. Then `make` the rest at `-Os` (size: the app must fit its AppFS slot).
5. `install_libs.sh <build folder>` copies the libraries here, moves their `.bss` to PSRAM and the hottest decoder
   functions to internal RAM.

Measured on the badge (720x576 talk, ms per packet, decode only): 89.7 before step 3, 78.9 after, 61 with the L2
autoload (`main/cache_tune.c`) and the chroma patch.
