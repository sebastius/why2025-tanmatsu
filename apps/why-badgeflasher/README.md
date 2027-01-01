# Badge Flasher for the WHY2025 badge

Flash another WHY2025 badge from this one, like the [web flasher](../../docs/) does from a computer: update the
launcher, add apps, or do a full install (from BadgeVMS or a broken badge). No computer needed, only a cable.

> **Status (0.1.7):** tested on a second badge on 2026-12-31: launcher update (5 s), two apps (25 s) and a full
> install (63 s, with the C6 firmware already up to date), all at 1.5 Mbaud. The same from a
> Tanmatsu on 2027-01-01 (4, 19 and 59 s), and a full install over BadgeVMS v12 with new C6 firmware (149 s).
> Versions up to 0.1.5 cannot flash.

## Connecting

    this badge: BOTTOM USB-C port  ── USB-C to USB-C data cable ──  other badge: SIDE USB-C port
    Tanmatsu:   USB host port      ── data cable ─────────────────  other badge: SIDE USB-C port

If the other badge is not found, try another cable first.

- **This badge, bottom port.** The USB switch on the carrier routes this port to the P4's high-speed USB. The app
  drives the switch and runs it as a USB host. The port has 5 V only while this badge's side port is plugged into
  USB power: its VBUS is the charger input, fed from the side port through a diode.
- **Other badge, side port.** This is its CH340, which sits on its P4's UART0 with the usual DTR/RTS auto-reset. It
  is the same port the web flasher uses, so the app resets the other badge into its ROM loader by itself.
- **Connect directly; no USB hub.** The ESP-IDF USB host has no transaction translator, so a full-speed device such
  as the CH340 is refused behind a high-speed hub.
- **The bottom port of the other badge does not work.** That port goes to its C6, not to its P4.

## Using it

At start the app fetches `manifest.json` of the web flasher over WiFi. It downloads any missing files to the SD card
in **`/sd/badgeflasher/`**, after asking you; the first time that is about 15 MB. The files are stored by MD5
(`files/<md5>.bin`) and checked when downloaded and again when read. Files from older firmware are removed.

Menu:

| Item | What it writes on the other badge |
| --- | --- |
| Update the launcher | bootloader, partition table, OTA data, launcher. Apps, `/int` and WiFi settings stay. |
| Install apps | the chosen apps into AppFS; the apps already installed there stay. |
| Full install | helper on the P4, then the C6 WiFi firmware through it, then the launcher with `/int`, AppFS and empty NVS/coredump. Erases everything in the flash of the other badge (not its SD card). |
| Single steps | the three steps of a full install one by one, to recover. |
| Firmware | check for new firmware now. |
| Settings | rotate with the badge, on or off (this app; Fn + R for all apps). Writes nothing on the other badge. |

## Speed

The web flasher runs at 115200 baud: the browser could not go faster. Here:

- **1.5 Mbaud** through the CH340. Measured from a laptop over the same CH340: reading 1 MB took 95 s at 115200
  baud and 9.9 s at 1.5 Mbaud, with identical data; 2 Mbaud fails. After a timeout or an MD5 error the session
  starts over at 921600 baud, then at 115200.
- **Skipping:** each region is compared first with an MD5 calculated on the other badge, and is skipped when it
  already matches.
- **Compression:** the data is deflated on this badge with miniz's `tdefl` from the P4's ROM, and written with the
  stub's compressed write. `appfs.bin` and `locfd.bin` are mostly empty, so this saves a lot.
- **The C6 stays at 115200 baud:** the helper (`tools/c6-uart-bridge`) has a fixed baud rate.

## Building

ESP-IDF v6.0.2 (see the top-level README), then:

    ./build.sh why2025      # build/why2025/application.bin
    ./build.sh tanmatsu     # build/tanmatsu/application.bin

Install it as `com.github.sebastius.badgeflasher`, for example with BadgeLink. Put `metadata/*` and the binary, renamed to
`badgeflasher-why2025.bin`, into `/sd/apps/com.github.sebastius.badgeflasher/`.

## How it was tested

- **USB switch:** a test app showed that P4 GPIO2 drives SEL of the FSUSB42 USB switch.
  - GPIO2 = 0: a laptop on the bottom port sees the P4 as a TinyUSB device (303a:4001).
  - GPIO2 = 1: the laptop sees the C6, held in download mode, as 303a:1001.
  - GPIO2 has to be set before the USB stack starts.
- **USB host and 5 V:** with the P4 as USB host on the bottom port, an unpowered hub enumerated (1a40:0101) and its
  light came on. A low-speed mouse behind it was refused ("TT not supported").
- **Baud rates:** measured from a laptop with esptool `read-flash` through the CH340 of a badge.

- **Second badge (2026-12-31, and from a Tanmatsu on 2027-01-01):** all menu items that write, with MD5 checks.
  The full install from a Tanmatsu also over BadgeVMS v12, with the whole WiFi firmware of the C6.

## Licence

MIT. Fonts: Spleen (BSD-2-Clause, `main/LICENSE.spleen`). Uses
[esp-serial-flasher](https://github.com/espressif/esp-serial-flasher) (Apache-2.0) and the esp-usb host drivers
(Apache-2.0).
