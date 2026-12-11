# media.ccc.de

A player for the talks on [media.ccc.de](https://media.ccc.de) on the WHY2025 badge. It uses the public API
(`https://api.media.ccc.de/public/`) and plays the H.264 SD recordings (720 × 576) over WiFi, or from the SD card.

- **Browse**: recent talks, popular talks, conferences, search, and the downloads on the SD card.
- **Play**: video and audio, with subtitles (WebVTT) and a choice of audio track (for example the original
  language or a translation). The app remembers where you stopped and continues there (unless that was in the
  last 30 seconds).
- **Audio + slides**: plays the audio and shows the timeline thumbnails of the talk instead of the video, for slow
  WiFi.
- **Download**: puts a talk on the SD card (`/sd/mediaccc/<guid>/`) to watch without WiFi. Downloads continue in
  the background and resume after an interruption.

| Key | Player |
|---|---|
| Space, P, Enter | Pause, play |
| Left, right (or `,` and `.`) | Back, forward 10 seconds |
| Down, up | Back, forward 1 minute |
| Page down, page up (or `[` and `]`) | Back, forward 5 minutes |
| Shift with an arrow or page key | Five times the step |
| Home, End | Start, end |
| 0 to 9 | Jump to 0 % to 90 % |
| S | Next subtitle language (or off) |
| A | Next audio track |
| Q | Video mode (see below) |
| D | Download to the SD card |
| Esc | Back to the talk |

In the talk screen: Enter plays, V plays audio with slides, D downloads, X deletes the download, up and down
scroll the description.

## Settings

- **Video mode**
  - *adaptive* (default): the decoder skips the B-frames nothing refers to, and all B-frames when it falls
    behind. About 8 frames per second, with now and then a dropped frame.
  - *steady*: only the P-frames: 6.25 frames per second for a 25 fps talk, without dropped frames.
  - *full*: every frame. The badge cannot keep up with that; for short clips or a look at the quality.
- **Subtitles by default**: off, English, German, or the language of the talk.
- **Display refresh**: 60 Hz or 40 Hz, from the next start of the app. The display has no frame memory of its own,
  so the badge sends it the whole picture from PSRAM at every refresh. At 40 Hz that leaves the video decoder a
  bit more of the memory bandwidth (about 5 % faster). Only this app uses the setting.
- **Rotate with the badge**: on (default) or off for this app. Fn + R switches it for all apps.

The settings are kept in NVS (namespace `mediaccc`), the position in each talk too.

## How it works

The ESP32-P4 has no hardware H.264 decoder that the badge can use, so the app decodes in software with FFmpeg
(H.264 and AAC, see `ffmpeg/README.md`). The decoder runs alone on core 1; the network, the demuxer, the audio
decoder and the drawing run on core 0. The decoder spends most of its time waiting for PSRAM, not computing: see
`docs/performance-research.md` for what was measured and tried, and why the badge stops at about 8 frames per
second.

Each decoded picture is repacked into the YUV order the PPA reads (in bands of 16 rows, as soon as the decoder
finishes them) and the PPA converts it to RGB565, scales and rotates it into the framebuffer.

## Build

`./build.sh` (output `build/why2025/application.bin`). The script downloads the WiFi driver (esp-hosted) and
applies two changes to it (`patches/`): receive buffers may come from PSRAM when the internal RAM is full, and its
tasks run on core 0. `components/ffmpeg` holds the FFmpeg libraries; `ffmpeg/` how to build them again.

The UI files (`gfx`, `ui`, `theme`, the Spleen fonts) are copies from the other apps in this repository.
