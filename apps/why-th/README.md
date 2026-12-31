# Theme Hospital

Bullfrog's 1997 hospital game on the WHY2025 badge: [CorsixTH](https://github.com/CorsixTH/CorsixTH) 0.70.3 (MIT),
the open source engine for Theme Hospital, in our fork
[sebastius/CorsixTH](https://github.com/sebastius/CorsixTH/tree/why2025) (branch `why2025`). The fork adds a
software renderer (RGB565, no SDL renderer or OpenGL), sounds read from the card on demand instead of all in
memory, and a cursor the platform draws. The rest of SDL 2 and SDL_mixer comes from `components/thsdl`.

Status: prototype. Graphics, sound effects, speech, keyboard and USB mouse work; about 12 frames per second in a
running hospital (9 with a dialog open), 11 in the main menu. Music: the game's MIDI songs on an emulated OPL3
(`components/opl`). Speed and memory plans:
[docs/performance-research.md](docs/performance-research.md).

## Game data

You need the original game (for example the GOG version; extract the installer with `innoextract`). Nothing of it
is in this repository or in the web flasher.

| On the card | What |
|---|---|
| `/sd/th/hospital/` | The original game: `DATA`, `DATAM`, `LEVELS`, `QDATA`, `QDATAM`, `SOUND/DATA/SOUND-0.DAT`, `SOUND/MIDI`, `SOUND/SAMPLE.AD` (the instruments for the music) (`ANIMS` and `INTRO` are the films: not used) |
| `/sd/th/CorsixTH/` | CorsixTH's own files from the fork: `CorsixTH.lua`, `Lua`, `Bitmap`, `Campaigns`, `Levels`, `Graphics` |
| `/sd/th/config/CorsixTH/` | Written by the game: `config.txt` (made on the first start for 640x480), `Saves/` |

`tools/wifi_apps_why2025.py <this computer> com.github.sebastius.themehospital --data <folder>` copies a folder
holding `th/...` over WiFi with SD Fetch.

Savegames of CorsixTH 0.70 on a PC can be copied to `/sd/th/config/CorsixTH/Saves/`.

## Controls

| | |
|---|---|
| USB mouse (bottom USB-C port, a hub needs its own power) | as on a PC |
| Arrow keys | move the pointer (faster while held) |
| Enter / Backspace | left / right mouse button |
| Space bar, left / right part (Tanmatsu) | left / right mouse button |
| Fn + arrow keys | scroll the hospital |
| Fn + Esc | back to the launcher |

A USB keyboard works too. In a text box (a save name) Enter, Backspace and the whole space bar type.

## Building

```
git submodule update --init apps/why-th/corsixth apps/why-th/components/lua/lua \
    apps/why-th/components/lpeg/lpeg apps/why-th/components/lfs/luafilesystem apps/tanmatsu-port-kit
./build.sh                          # output build/why2025/application.bin
TH_AUTOTEST=1 ./build.sh            # testing: clicks into the first level by itself
TH_PROFILE=1 TH_AUTOTEST=1 ./build.sh   # also profiles 30 s of it (local only: links a GPL profiler)
```

`host/` builds the same code as a PC program (`cmake -S host -B host/build -DCORSIXTH_DIR=$PWD/corsixth`), which
writes frames as PPM files and the sound as a WAV file, driven by a script of clicks: for tests without the badge.

## Music

`components/opl` plays the game's songs. CorsixTH turns each XMI file into a MIDI file, as before, and
`Mix_PlayMusic` gives it to this component. The component reads the instrument bank `SOUND/SAMPLE.AD` (Miles
AIL format: two-operator OPL instruments, bank 127 for drums) and plays the notes on an emulated YMF262 (OPL3):
[ymfm](https://github.com/aaronsgiles/ymfm) (BSD-3-Clause, a submodule, unchanged). The songs use up to 18 voices,
so an OPL2 (9 voices) is too small.

At the chip's own rate (49716 Hz), ymfm takes 62% of a core on the ESP32-P4. With its code in IRAM, the cost is the
same. So the emulated chip runs at half its clock (24858 Hz), and `opl_chip.cpp` changes the register writes for
this: it doubles each frequency number and makes the attack, decay and release rates one step faster. The pitch is
the same as at the full rate. The loudness envelope also follows the full rate closely (correlation 0.973 on a
20 ms grid). Only the tremolo and vibrato are slower. On the Tanmatsu the music takes 37-38% of core 1.

`tools/opl-test/opl_render.cpp` renders a song to a WAV file on a PC, for listening and for timing.
