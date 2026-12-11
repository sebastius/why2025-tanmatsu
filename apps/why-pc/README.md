# PC (tiny386)

A 486 PC on the WHY2025 badge, running FreeDOS and DOS games. The emulator is tiny386 (Chunhui He, BSD-3-Clause) as
built by [tab5-pc](https://github.com/yejun/tab5-pc) (MIT) for the ESP32-P4 of the M5Stack Tab5, with its JIT to
RISC-V. This app is the platform around it: `main/main.c` (MIT) on the badge-bsp, with the picture and the sound from
[tanmatsu-port-kit](https://github.com/annejan/tanmatsu-port-kit).

The machine: 16 MB RAM, VGA with 2 MB, Sound Blaster 16 and AdLib, PS/2 keyboard and mouse, IDE disks.

## The SD card

Everything lives in `/pc` on the card:

- `tiny386.ini`: the machine (`sdcard/tiny386.ini` in this folder).
- `C.IMG`: the boot disk, for example FreeDOS 1.4 made with tab5-pc's `tools/make_sdcard.py`.
- `D.IMG` (optional): a second disk, made and filled with tab5-pc's `tools/dosdisk.py`.

Disk images are too big for BadgeLink. Use the SD Fetch app (`apps/why-fetch`) with `tools/serve_files.py`:
32 MB takes about 30 s over WiFi.

## Input

- The badge's keyboard is the PC's keyboard.
- USB keyboards and mice on the bottom USB-C port work too, also through a hub. The badge gives that port no 5 V,
  so a hub needs its own power supply.
- The power button goes back to the launcher.

## Building

`tab5-pc` and `../tanmatsu-port-kit` are submodules. tab5-pc needs its vendor sources first (SeaBIOS and the VGA
BIOS are built from source, which needs `gcc -m32`):

```
git submodule update --init apps/why-pc/tab5-pc apps/tanmatsu-port-kit
cd apps/why-pc/tab5-pc && BIOS_FROM_SOURCE=1 tools/fetch_vendor.sh && cd ..
make build DEVICE=why2025
```
