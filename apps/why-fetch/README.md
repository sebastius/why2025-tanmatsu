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
- When the connection breaks, the app tries again (up to 10 times) and goes on from the `.part` file, also in a
  later run.
- Esc or the cross stops. When all files are done, the diamond key opens the settings (rotate with the badge).

To serve files from a computer on the same network: `tools/serve_files.py <folder>` (with Range requests, so a
broken download goes on where it stopped). It prints a `fetch.txt` for every file in the folder.

The UI files (`gfx.c`, `ui.c`, `theme.c`, `net.c`, fonts) are copies from Badge Flasher.
