# Immich

A client for your own [Immich](https://immich.app) photo server on the WHY2025 badge.

- **Photos**: the timeline, newest first, as a grid of thumbnails.
- **Albums** and **People**: a grid of covers or faces with their names; Enter shows their photos.
- **Favourites**, **On this day** (Immich's memories) and **Search** (Immich's smart search: type what is in the
  photo, e.g. "dog on the beach").
- **Full screen**: Immich's preview of the photo, scaled to the screen. `I` or Enter shows the details (date, file,
  place, camera and settings, people), `S` or Space starts a slide show (a photo every 6 seconds). Videos show
  their picture; they don't play.

| Key | Grid | Full screen |
|---|---|---|
| Arrows | Move | Left/up: previous, right/down: next |
| Page up, page down, Home, End | A screen, the start, the end | |
| Enter | Open | Details on or off |
| I | | Details on or off |
| S, Space | | Slide show on or off |
| Esc | Back | Back to the grid |

## Logging in

At the first start the app asks for the server's address (e.g. `192.168.1.10:2283` or `https://photos.example.org`)
and how to log in:

- **API key**: make one in Immich under *Account settings > API keys*. A key with only these permissions is
  enough: `user.read`, `asset.read`, `asset.view`, `album.read`, `person.read`, `memory.read`.
- **E-mail and password**: the app logs in and keeps only the session (the access token), not the password.

A long API key is easier to paste on a PC: put a file `/immich/account.txt` on the SD card with

```
server=192.168.1.10:2283
key=<the API key>
```

and start the app; it takes the account from there (and again whenever the file changes). The file stays on the
card: delete it if others can read your card.

The account is kept in NVS (namespace `immich`). *Settings* changes it, logs out, and turns the rotation with the
badge on or off for this app.

HTTPS works with certificates from a public authority (e.g. Let's Encrypt); a self-signed certificate does not.

## How it works

- Thumbnails come as WebP (Immich's default) or JPEG; the full-screen picture is the preview (JPEG, 1440 pixels).
  JPEGs whose sizes divide by 8 go to the P4's JPEG engine, the rest (e.g. the 250 x 250 faces) to tjpgd, WebP to
  libwebp (`components/libwebp`, the decoder only).
- One kept-alive connection to the server, so a page of thumbnails needs no new TLS handshakes.
- Measured with a test server on the local network: a thumbnail in about 100 ms (fetch 40, decode and scale 50),
  so a page of 20 in about 2 s; a preview in about 0.3 s (fetch 0.1, decode 0.09, the PPA scales it in 0.08).

## Build

`./build.sh` (output `build/why2025/application.bin`). `IMMICH_AUTOTEST=1 ./build.sh` builds a version that walks
through all screens by itself (keys into the input queue) and logs the times.

The UI files (`gfx`, `ui`, `theme`, the Spleen fonts) and `jpg.c` are copies from the other apps in this
repository. libwebp 1.5.0 is BSD-3-Clause (`components/libwebp/COPYING`).
