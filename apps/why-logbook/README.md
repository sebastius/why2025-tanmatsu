# Logbook

Notes and a journal in Markdown, for the WHY2025 badge and the Tanmatsu. It works without WiFi.

| WHY2025 badge | Tanmatsu |
| --- | --- |
| ![First screen on the WHY2025 badge](docs/why2025-home.png) | ![First screen on the Tanmatsu](docs/tanmatsu-home.png) |
| ![Source and page on the WHY2025 badge](docs/why2025-split.png) | ![Source and page on the Tanmatsu](docs/tanmatsu-split.png) |
| ![Page on the WHY2025 badge](docs/why2025-page.png) | ![Page on the Tanmatsu](docs/tanmatsu-page.png) |
| ![Sync on the WHY2025 badge](docs/why2025-sync.png) | ![Sync on the Tanmatsu](docs/tanmatsu-sync.png) |
| ![Settings on the WHY2025 badge](docs/why2025-settings.png) | ![Settings on the Tanmatsu](docs/tanmatsu-settings.png) |

(Made with the PC build in `host/`, which draws exactly what the devices do.)

- **Three views** (circle): the source, the page, or both. On the WHY2025 badge they are above each other, on the
  Tanmatsu side by side. In the page, Tab goes to the next task or link and Enter ticks or opens it.
- **Journal**: one note per day, with a calendar on the first screen.
- **Files**: plain `.md` files in `/sd/logbook` (`journal/`, `notes/`, `trash/`); without a card in `/int/logbook`.
  A note is saved by itself. Deleted notes go to `trash/`.
- **Settings** (diamond): language (English, Dutch), theme (the launcher's or another), accent colour, background, fonts,
  sizes, the split, and the brightness of the display and the keyboard. On the WHY2025 badge the brightness needs the C6
  firmware of 2 January 2027 or later. Your own `.ttf` files go in `/sd/logbook/fonts`.

Keys: Ctrl+B bold, Ctrl+I italic, Ctrl+K link, Ctrl+D task, Ctrl+T time, Ctrl+Z / Ctrl+Shift+Z undo and redo,
Ctrl+C / X / V, Ctrl+A, Ctrl+F find, Ctrl+P a screenshot in `/sd/logbook/screenshots`. Triangle lists what you can insert.

## WiFi (the cloud key)

- **In your browser**: the badge shows an address, a QR code and a six-digit code that is new every time. Read, edit,
  upload, or download everything as a zip, only while that screen is open. Without a known network the badge makes its
  own WiFi (triangle). The page is http, not https: on a shared network others could read along.
- **Your own server**: keeps the notes the same as a WebDAV folder, such as Nextcloud. Changed on both sides? Both are
  kept. Use an app password; it is stored in the badge, not on the card. Tested with WsgiDAV, not yet with Nextcloud.

WiFi networks are set up in the launcher.

## Building and testing

    ./build.sh why2025      # or tanmatsu; needs IDF_PATH (ESP-IDF 6.0.2)
    host/build.sh           # the same app on a PC, for host/test.py (needs wsgidav, cheroot and requests)

`LOGBOOK_TEST=1 ./build.sh <device>` makes a build that `tools/logbook_test.py` can drive over USB, with screenshots. It
keeps its notes in `logbook-test`.

Licences: MIT; the fonts are under the SIL Open Font License, see [LICENSE](LICENSE).
