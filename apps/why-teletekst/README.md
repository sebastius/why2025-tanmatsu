# Teletekst

NOS Teletekst on the WHY2025 badge, over WiFi. The app reads the JSON feed that the NOS website uses
(`https://teletekst-data.nos.nl/json/<page>`, for example `100`, or `100-2` for a subpage) and draws the page as
on a TV: 40 × 25 cells of 18 × 24 pixels, with the teletext colours and block graphics (the mosaic characters, which
the feed sends as U+F020 to U+F07F).

| Key | Action |
|---|---|
| 1 to 8, then two more digits | Go to that page |
| Left, right | Previous, next page |
| Up, down | Previous, next subpage |
| Tab (Shift+Tab) | Highlight the next (previous) link on the page |
| Enter | Follow the highlighted link |
| The symbol keys, left to right | The four fastext keys: red, green, yellow, blue |
| R | Fetch the page again now |
| S | Settings: rotate with the badge (this app; Fn + R for all apps) |
| Backspace | Remove a typed digit |
| Esc | Back to the launcher |

The app keeps all pages in a cache, so a page shows at once. A background task fetches them over one kept-alive
HTTPS connection (a new TLS handshake costs the badge about a second; a page over a kept connection 30 to 300 ms):
first the pages around the one on screen (next, previous, subpages, links, fastext), then the rest, about 460 pages
and subpages in some six minutes. The page on screen and its neighbours are refreshed every minute, all pages every
fifteen minutes. The cache (about 3.8 MB) is saved to `/sd/teletekst/cache.bin` after the first round and then at
most every ten minutes, so the next start shows the pages at once, also before WiFi is up; they are then refreshed.
The top bar shows how many pages are in the cache.

The app remembers the last page (NVS, namespace `teletekst`) and starts there. WiFi is set up in the launcher.

Build: `./build.sh` (output `build/why2025/application.bin`). The UI files (`gfx`, `ui`, `theme`, `net`, the Spleen
fonts) are copies from SD Fetch and Badge Flasher.
