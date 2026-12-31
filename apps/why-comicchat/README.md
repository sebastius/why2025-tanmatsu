# Comic Chat for the WHY2025 badge and the Tanmatsu

IRC as a comic strip, like Microsoft Comic Chat (1996): every line becomes a speech balloon, the characters pick a
pose and expression from what they say (smileys, "hi", "lol", shouting...), and the panels follow the conversation.
Or switch to a plain IRC view. A port of [cyd-comicchat](https://github.com/sebastius/cyd-comicchat), with the
characters and backdrops of [Microsoft's Comic Chat release](https://github.com/microsoft/comic-chat) (MIT).

- **IRC**: TLS, several channels at once, queries as tabs, nick/topic/kick/part events, `/me`, `/msg`, `/query`,
  `/join`, `/part`, `/nick`, `/topic`, `/quote`. `# Appears as <character>` from other Comic Chat clients is honoured.
- **The Lounge**: log in to your [The Lounge](https://thelounge.chat) account (v4) instead of an IRC server: all your
  networks, channels and queries with their history and unread counts, and the connection stays up when the badge
  is off. After the first login only a session token is kept, never the password.
- **Views**: the comic (two panels on the WHY2025 badge, three on the Tanmatsu) or plain IRC with a choice of 15
  fonts and the themes, with a live preview. The input line has a cursor (arrows, Fn+arrows for begin/end).
- **Keys**: type to talk; Tab completes a nick (again: the next one), `/topic` + Tab puts the topic in the line;
  in an empty line Tab / Shift+Tab or Alt+1..9 switch tabs; Fn+Esc goes back to the launcher; arrows browse back through the strip when the
  input is empty; Fn+up/down page. Symbol keys: leave, menu, channels, text/comic view, people, back to live.
  The menu also switches *Rotate with the badge* for this app (Fn + R for all apps).

## Building

ESP-IDF v6.0.2 (see the top-level README), then:

    ./build.sh why2025      # build/why2025/application.bin + build/why2025/art.bin
    ./build.sh tanmatsu     # build/tanmatsu/...
    tools/package.sh        # build/package/com.github.sebastius.comicchat/: the app folder for the SD card

The drawings are too big for the AppFS bootloader (it maps 3.2 MB of an app), so they are not compiled in:
`tools/split_art.py` moves them out of `main/comic/art_data.cpp` into `art.bin`, which the app loads at start from
its folder (`/sd/apps/com.github.sebastius.comicchat/` or `/int/apps/...`). Without it, the app offers to download this
version's `art.bin` from the web flasher's site (`docs/firmware/comicchat/`).

Install on a WHY2025 badge: copy `build/package/com.github.sebastius.comicchat` to `apps/` on the SD card, or use the
[web flasher](https://sebastius.github.io/why2025-tanmatsu/).

## Generated files

- `main/comic/art_data.cpp`: the art, made by `tools/import_art.py` (from the Comic Chat `.avb`/`.bgb` files);
  `main/comic/art_index.cpp` by `tools/split_art.py`.
- `main/comic/font_data_*.cpp`: the balloon lettering (Comic Relief, SIL OFL) per screen scale, `tools/make_font.py`.
- `main/fonts_extra.c`: the text view fonts (X11 misc-fixed, DejaVu Sans Mono), `tools/mkfonts.py`.
- `main/comic/hyph_data.cpp`: Dutch and English hyphenation, `tools/make_hyph.py`.

Licences: the code is MIT (`LICENSE`); the art, fonts and patterns keep theirs, see `THIRD_PARTY_NOTICES.md`.
"Microsoft" and "Comic Chat" are trademarks of Microsoft Corporation; this is an independent fan project.
