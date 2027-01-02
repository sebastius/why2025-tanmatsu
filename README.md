# Tanmatsu launcher for the WHY2025 badge

The [Tanmatsu launcher](https://github.com/Nicolai-Electronics/tanmatsu-launcher) and Tanmatsu apps, ported to the
[WHY2025](https://why2025.org) camp badge (ESP32-P4 + ESP32-C6, 720×720 display, keyboard).

**Web flasher: <https://sebastius.github.io/why2025-tanmatsu/>** (Chrome/Edge, badge on the side USB-C port)

What works: display, keyboard (all keys, Fn layer, the six symbol keys), sound, WiFi through the C6, SD card,
internal storage, the AppFS app installer, BadgeLink over the serial port (also screenshots and key presses from the
computer: `tools/badgelink-why.sh screenshot shot.png`, `tools/badgelink-why.sh input key down`).

**Volume:** Fn + `-` and Fn + `=`, in the launcher and in every app. The setting is kept (NVS) for all apps; when
nothing plays, a short beep plays at the new volume.

**Rotation:** the launcher and the apps in this repository turn their picture with the badge (the BMI270
accelerometer), in steps of a quarter turn; the keys stay as they are. Switch it off for everything under
*Settings → Rotation* or with Fn + `R` in any app (a beep confirms), or for one app in that app's settings. Apps opt
in with `bsp_display_set_auto_rotation()` and draw with `bsp_display_get_rotation()`; a change arrives as input
event `BSP_INPUT_ACTION_TYPE_ROTATION`. While the badge lies flat the picture stays as it is.

## Contents

| Path | What |
| --- | --- |
| `components/badge-bsp/` | badge-bsp 2.0.2 with a `why2025` target: display (ST7703 over MIPI DSI, RGB565), TCA8418 keyboard, MAX98357A sound with a system volume, SD card, power. Used by the launcher and every app through `override_path`. |
| `tanmatsu-launcher/` | submodule: [sebastius/tanmatsu-launcher](https://github.com/sebastius/tanmatsu-launcher/tree/why2025), branch `why2025` |
| `apps/why-sshterm/` | **SSH Terminal**: libssh client with an Ed25519 key generator (keys in internal flash, optional passphrase), public key as QR code, address book, themes, fonts, scrollback, and [Tailscale](apps/why-sshterm/components/microlink/README.WHY2025) via MicroLink |
| `apps/why-comicchat/` | **Comic Chat**: IRC as a comic strip with the characters and backdrops of Microsoft Comic Chat (MIT), or as plain IRC. Several channels and queries at once, The Lounge for a persistent connection. Builds for the WHY2025 badge and the Tanmatsu. See [its README](apps/why-comicchat/README.md). |
| `apps/why-fahrplan/` | **Fahrplan**: the 40C3 schedule. Star talks, walk through your own list, filter by day, room, language, time and track; checks for a new Fahrplan at start. |
| `apps/why-weather/` | **Weather station**: temperature, humidity, air pressure and an air quality estimate from the BME690, with graphs of the last 10 minutes, hour and 24 hours, and a temperature calibration. The launcher's status bar shows the same four values. |
| `apps/why-badgeflasher/` | **Badge Flasher**: flash another WHY2025 badge from this one (launcher update, apps, full install), at 1.5 Mbaud with compression, firmware from the web flasher kept on the SD card. Bottom port here → side port there. See [its README](apps/why-badgeflasher/README.md). |
| `apps/why-fetch/` | **SD Fetch**: downloads files over WiFi to the SD card from a list in `/sd/fetch/fetch.txt` (`<URL> <path>` per line), for game data that is too big for BadgeLink. Never overwrites a file. |
| `apps/why-teletekst/` | **Teletekst**: NOS Teletekst over WiFi, with its colours and block graphics. Digits choose a page, left/right browse, up/down the subpages, Tab and Enter follow a link, the symbol keys are the four fastext keys; all pages are cached (also on the SD card) and fetched ahead in the background, so pages show at once; it remembers the last page. |
| `apps/why-modplayer/` | **MOD Player**: tracker music (MOD, S3M, XM, IT) from `/sd/mods` with libxmp: a pattern view, spectrum, scope, sample names and matrix rain, six themes, CRT scanlines, playlist, shuffle and repeat. See [its README](apps/why-modplayer/README.md). |
| `apps/why-mediaccc/` | **media.ccc.de**: the talks of media.ccc.de over WiFi or from the SD card: recent, popular, conferences, search. Skip 10 s / 1 min / 5 min (Shift: five times), jump with 0-9, subtitles, audio tracks, resume, downloads to the SD card, audio with slides. FFmpeg in software, about 8 fps at 720x576 (see its `docs/performance-research.md`). |
| `apps/why-logbook/` | **Logbook**: notes and a journal in Markdown, with the source and the page on one screen; follows the launcher's theme. Over WiFi: edit in a browser, or sync with a WebDAV folder. See [its README](apps/why-logbook/README.md). |
| `apps/tanmatsu-supaplex/` | submodule: [sebastius/tanmatsu-supaplex](https://github.com/sebastius/tanmatsu-supaplex/tree/why2025), Supaplex. The game data is not included: put it on the SD card in `/sd/supaplex`. |
| `c6-hosted/fork/` | ESP-Hosted 2.12.3 slave firmware for the C6 (SDIO). Changed: the C6 drives the display and keyboard backlights (C6 GPIO15 / GPIO10) like BadgeVMS does; without it the display stays dark. |
| `tools/` | install and BadgeLink helpers (`park_apps_why2025.py` puts apps on the SD card, see below), the C6 UART bridge, a display test, `make_webflasher.py` |
| `docs/` | the web flasher (GitHub Pages) with the current binaries |

## Building

You need ESP-IDF **v6.0.2** in `esp-idf/` (or point `IDF_PATH` at it):

    git clone --recursive https://github.com/sebastius/why2025-tanmatsu.git
    cd why2025-tanmatsu
    git clone -b v6.0.2 --recursive https://github.com/espressif/esp-idf.git
    ./esp-idf/install.sh esp32p4,esp32c6
    tools/patch_esp_idf.sh

`tools/patch_esp_idf.sh` adds a 150 MHz PSRAM option to ESP-IDF (`patches/esp-idf/`); the WHY2025 builds use it,
and the BSP stops a build that would run the PSRAM faster.

Launcher:

    cd tanmatsu-launcher
    make build DEVICE=why2025 FAT=1 IDF_PATH=$PWD/../esp-idf IDF_SOURCE=$PWD/../esp-idf/export.sh

Apps: `apps/why-sshterm/build.sh`, `apps/why-comicchat/build.sh why2025` (or `tanmatsu`), and
`make build DEVICE=why2025 ...` in `apps/tanmatsu-supaplex`. Then `tools/make_webflasher.py` collects everything
in `docs/firmware/` for the web flasher. Its *First install* writes only the base (C6 WiFi firmware, launcher, empty
internal storage and empty AppFS); the apps, also AnneJan's game ports (`apps/tanmatsu-*`, built with
`tools/port_app_to_why2025.py`), are installed afterwards one by one under *Apps*. The page also says per game where
its data goes on the SD card.

Apps that live in their author's own repository are not copied in here as sources or builds. Instead
`tools/external_apps.json` names the folder where the author publishes the app (`metadata.json`, icons, licence
and the binary named in it) and pins each file with its SHA-256. `tools/make_webflasher.py` and
`tools/park_apps_why2025.py` download such an app into `build/external/` and leave it out when a file differs
from its pin, so a new upload changes nothing here until it is reviewed and pinned:

    tools/external_apps.py pin <slug>    # download the current files, check the binary, write the hashes

To add an app, add an entry (slug, title, category, `repository_url`, `source` ending in `/`) and pin it. The
binary must be an ESP32-P4 AppFS image built against this repository's BSP (`components/badge-bsp`, PSRAM at
120 MHz), or it misses the badge's fixes.

## Flashing from the command line

The side USB-C port is a CH340 on the P4's console UART, with the usual auto-reset.

    # launcher only (keeps /int, WiFi and apps); ota_data_initial makes it boot from ota_0 again
    # after an update over WiFi has put the launcher in ota_1
    esptool --chip esp32p4 -p /dev/ttyUSB0 -b 921600 write-flash 0x1d000 tanmatsu-launcher/build/why2025/ota_data_initial.bin \
        0x20000 tanmatsu-launcher/build/why2025/launcher.bin
    # apps into AppFS, keeping the other installed apps (only changed sectors are written)
    tools/install_apps_why2025.py com.github.sebastius.sshterm=apps/why-sshterm/build/why2025/application.bin:"SSH Terminal"

The C6 is not on USB. To flash it, run `tools/c6-uart-bridge` on the P4: it holds the C6 in download mode and
passes the UART through at 115200 baud. Then flash `c6-hosted/fork/slave/build` with
`--before no-reset --after no-reset`, and put the launcher back. The web flasher's *First install* does exactly
these three steps. More notes (in Dutch): [tools/README-why2025-launcher.md](tools/README-why2025-launcher.md).

Updates over WiFi: *Settings → Update firmware* (or *Tools (F2) → Start firmware update*) downloads
`firmware/ota/why2025-stable.bin` from the web flasher's site (`tools/make_webflasher.py` puts the launcher
there) into the other launcher slot (ota_0/ota_1, 2 MB each) and starts it; the running launcher stays until the
download is complete and checked. It updates when the version differs from the running one (`git describe` of
`tanmatsu-launcher`), so publish clean builds. The new launcher starts on trial: if the badge restarts before its
startup is done (a crash, or the power goes off), the bootloader goes back to the previous launcher. This needs the
bootloader from the web flasher of 2026-12-10 or later; an update over WiFi does not replace the bootloader.

Back to the original firmware: the official [BadgeVMS web flasher](https://why-prog.heplaphon.com/).

## Apps on the SD card

AppFS (8 MB) holds only a few apps. The launcher also lists apps in `/sd/apps/<slug>/` (metadata, icons and the
binary) and copies one into AppFS when it starts; with "Auto-cleanup AppFS" on (the default) it first removes the
least recently used apps that also have their binary on the card. `tools/park_apps_why2025.py` puts every app with
a build there, over BadgeLink. AnneJan's game ports (Quake, Descent, Red Alert, ScummVM; `apps/tanmatsu-*`, not
in this repository) build with `tools/port_app_to_why2025.py` and `make build DEVICE=why2025 RELEASE=1`; the BSP
shows their double-buffered picture without changes to the games.

`apps/tanmatsu-tiberiandawn` (submodule, [sebastius/tanmatsu-tiberiandawn](https://github.com/sebastius/tanmatsu-tiberiandawn))
is Command & Conquer: Tiberian Dawn on the same Vanilla Conquer port layer as Red Alert. Its `tools/cnc_data.py` makes
`/sd/cnc` from the freeware C&C Gold CDs; `tools/wifi_apps_why2025.py <address> --data <folder>` sends game data
like that over WiFi with SD Fetch.

`apps/tanmatsu-settlers2` (submodule, [sebastius/tanmatsu-settlers2](https://github.com/sebastius/tanmatsu-settlers2))
is AnneJan's The Settlers II on Return to the Roots, built with `DEVICE=why2025`: the engine draws the whole 720x720
panel (800x480 on the Tanmatsu), with the hub, keyboard, mouse and USB audio of the BSP. It needs your own game data
(GOG Gold) in `/sd/settlers2`; its README says how to make the three archives.

`apps/why-xwing` (submodule, [sebastius/why2025-xwing](https://github.com/sebastius/why2025-xwing), GPL-3.0) is X-Wing
(1994) on [OpenXW](https://github.com/elyosh/OpenXW). It needs your own copy of the game in `/sd/xwing/xw94`.

## Hardware notes

- **PSRAM supply (design error on the M.2 card).** The P4's VDD_PSRAM_0/1 (pins 59 and 67, 1.65-1.95 V) are on
  +3.3 V instead of VDDO_PSRAM (pin 72, the PSRAM LDO), which feeds only a capacitor. This causes the PSRAM
  bit errors at higher clocks. The repair (two vias drilled out, a wire to VDDO_PSRAM) is tested on three cards and
  makes 200 MHz error-free. Repair guide with a printable PDF: [docs/hardware/psram-voeding](https://sebastius.github.io/why2025-tanmatsu/hardware/psram-voeding/).
- LoRa: the badge has an RA-01SH (SX1262), not the Ra-01H (SX1276) of the schematic, and its DIO1 and BUSY pads are
  not connected. Two wires to C6 GPIO5 and GPIO11 fix that: [docs/hardware/lora-mod](https://sebastius.github.io/why2025-tanmatsu/hardware/lora-mod/).
- The bottom (main) USB-C port goes through a USB switch (FSUSB42): P4 GPIO2 = 0 connects the P4's high-speed USB
  (device or host), 1 (the pull-up default) the C6's USB-Serial/JTAG. Set it before starting USB. The BSP does it in
  `bsp_power_set_usb_host_boost_enabled()`, which games call for a USB mouse or keyboard. The port's VBUS is the
  charger input (with 5.1 kΩ CC pull-downs): the badge does not power a device there. VBUS only carries 5 V while the
  side port is plugged into USB power; otherwise use a powered hub.
- P4 GPIO12 = C6 CHIP_PU, GPIO13 = C6 BOOT, GPIO15 = P4 RX ← C6 TX, GPIO16 = P4 TX → C6 RX.
- The display must run RGB565 end to end (DPI output and panel COLMOD); RGB888 from a 565 framebuffer shows garbage.
- PSRAM runs at 120 MHz (the Tanmatsu: 200 MHz). On the one badge we measured with `tools/psram-test`, writes at
  higher clocks flip bit 23 (one data line, always at offset 0x6C0 of a 2 KB page). Writes by the CPU fail from
  160 MHz; writes by DMA on the AHB bus, such as files read from the SD card, already at 150 MHz (2730 errors in
  309 MB, all in PSRAM 3-4 MB) and 140 MHz (13 in 1104 MB). 130 and 120 MHz: none in 1 GB. 120 MHz leaves a margin
  and costs Quake about 11% of its frame rate compared with 150 MHz.
  **To do:** run the test on more badges and Tanmatsus, and get back to 200 MHz (write timing, supply).
- Sound: a MAX98357A class D amplifier on I2S, one channel, no volume control of its own. The M.2 card's I2S net
  names do not match the carrier's; what counts is the amplifier side: P4 GPIO24 = SD_MODE (amplifier on, 10 kΩ
  pull-down), GPIO25 = LRCLK, GPIO26 = BCLK, GPIO27 = DIN. The BSP mixes left and right and applies the volume to
  everything an app writes to its I2S channel (a link-time wrap of `i2s_channel_write`), so Tanmatsu apps play sound
  unchanged; it switches the amplifier off a second after the last sound.
- The space bar has three switches: key codes 65 (left), 66 (middle), 67 (right), matrix columns 4–6. The BSP
  reports each as the Tanmatsu's split space bar (`SPACE_L` / `_M` / `_R`; games use the ends as mouse buttons) and
  the whole bar as one space for text and the space scancode.
- Symbol keys, left to right as printed: red square, orange triangle, yellow cross, green circle, cyan cloud, purple
  diamond. In Tanmatsu terms the cross is F1, the triangle F2 and the square F3.

## Licences

Each part keeps its own licence: the launcher and badge-bsp are MIT (Nicolai Electronics), ESP-Hosted and esptool-js
Apache-2.0, libssh LGPL-2.1, MicroLink MIT with BSD-3-Clause WireGuard, libvterm MIT, Supaplex GPL-3, the Comic Chat
art MIT (Microsoft, see `apps/why-comicchat/THIRD_PARTY_NOTICES.md`). The changes
and new code in this repository are MIT unless a file says otherwise.
