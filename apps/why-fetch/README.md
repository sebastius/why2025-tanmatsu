# SD Fetch

Downloads files over WiFi to the SD card of a WHY2025 badge, for game data that is too big for BadgeLink.

Put a list in `/sd/fetch/fetch.txt`, one file per line:

```
# <URL> <path on the SD card>
http://192.168.1.10:8000/MAIN.MIX /redalert/allied/MAIN.MIX
```

Start the app: it connects to a WiFi network saved in the launcher and downloads the files one after another.

- A file that exists with the size the server reports is skipped; one with another size is kept and shown in red.
  The app never overwrites a file.
- A download goes to `<path>.part` first and gets its name when it is complete. Missing folders are made.
- Esc or the cross stops.

To serve files from a computer on the same network: `python3 -m http.server 8000` in their folder.

The UI files (`gfx.c`, `ui.c`, `theme.c`, `net.c`, fonts) are copies from Badge Flasher.
