# MOD Player

Tracker music on the WHY2025 badge: MOD, S3M, XM and IT files from `/sd/mods` on the SD card (also in folders, two
deep), played with [libxmp](https://github.com/libxmp/libxmp) (MIT, the "lite" player with those four loaders) at
44.1 kHz on the badge's speaker.

The screen shows the song (format, channels, position, pattern, row, tempo, time) and one of four views:

| View | What it shows |
|---|---|
| TRACKER | The pattern as it plays, as in a tracker: notes, instruments and effects per channel |
| SPECTRUM | A spectrum analyser (FFT of the output) with falling peaks |
| SAMPLES | The sample names, where trackers left their messages; the ones that play light up |
| RAIN | Matrix rain that falls faster when the music is louder, with the title through it |

Below them: a level meter per channel and an oscilloscope. Six themes: MATRIX, AMBER, C64, AMIGA, SYNTHWAVE and
PHOSPHOR, with or without CRT scanlines.

| Key | Action |
|---|---|
| Space or P | Pause, play |
| Left, right | Previous (or the start of this track), next track |
| Up, down | Previous, next pattern in the song |
| Tab or L | The playlist; up/down/PgUp/PgDn choose, Enter plays, Esc or Tab closes it |
| S | Shuffle on/off |
| R | Repeat: off, all, one |
| X | A random track |
| V | The next view |
| T | The next theme |
| C | CRT scanlines on/off |
| O | Rotate with the badge on/off (this app; Fn + R for all apps) |
| Esc | Back to the launcher |
| Fn + - and Fn + = | Volume (the badge's master volume) |

The theme, view, shuffle, repeat, scanlines and the last track are kept in NVS (namespace `modplayer`).

## Music

The app brings no music. The 22 tracks put on the developer's card are CC0 tracks from OpenGameArt.org; the list
with their authors and pages is in [music-credits.txt](music-credits.txt), which goes to `/sd/mods/CREDITS.txt`
with them. More free music: [OpenGameArt](https://opengameart.org/) (search for xm, it, tracker) and
[The Mod Archive](https://modarchive.org/) (check the licence of each module).

## Drawing

The canvas (720 × 720, RGB565) is in PSRAM, and the PSRAM's bandwidth limits the picture rate: with the CPU, clearing
the canvas alone took 24 ms. So the backgrounds are filled by the PPA (`gfx_hw_fill`), and the CRT scanlines are a
PPA blend of an A8 mask over the canvas in `gfx_present`. Measured: drawing 20 ms, PPA blend, rotation and the
panel flip 43 ms, about 16 pictures a second (about 20 without scanlines). The audio runs in its own task on core 1.

Build: `git submodule update --init apps/why-modplayer/components/libxmp/libxmp`, then `./build.sh`
(output `build/why2025/application.bin`). The UI files are copies from the other why-* apps; `gfx.c` here has the
PPA fill and blend.
