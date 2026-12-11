# SSH Terminal for the WHY2025 badge

An SSH client app for the Tanmatsu launcher on the WHY2025 badge.

- **Keys**: generate Ed25519 keys on the badge (stored in internal flash, `/int/sshterm/keys`, optional
  passphrase), show the public key as text and QR code, install it on a host (`authorized_keys`), back it up to SD.
- **Address book** with per-host user, port, key and route (auto / direct / Tailscale), quick connect, host key
  check with fingerprint on first connect.
- **Terminal**: libvterm (xterm-256color), 9 themes, Spleen fonts 6×12 to 16×32, scrollback, Fn+1…= for F1–F12,
  Fn+arrows for PgUp/PgDn/Home/End, symbol keys for menu, theme, font, scrollback, special keys and quit.
- **Rotation**: the screen turns with the badge; *Settings → Rotate with the badge* switches that off for this app,
  Fn + R for all apps.
- **Tailscale**: the badge joins your tailnet as its own node (log in with a QR code) using
  [MicroLink](components/microlink/README.WHY2025); hosts on the tailnet are reached over it.

Build: `./build.sh` (ESP-IDF 6.0.2, see the top-level README), install with
`tools/install_apps_why2025.py com.github.sebastius.sshterm=apps/why-sshterm/build/why2025/application.bin:"SSH Terminal"`.

Third-party code, each under its own licence: libssh 0.12 (LGPL-2.1, via the ESP-IDF port of david-cermak, see
`components/libssh/README.WHY2025`), libvterm (MIT), qrcodegen by Project Nayuki (MIT), MicroLink (MIT, WireGuard
BSD-3-Clause), Spleen fonts by Frederic Cambus (BSD-2-Clause, `main/LICENSE.spleen`; `fonts-src/fonts_data.c` is
generated from them by `tools/bdf2c.py` and packed into `main/fonts_packed.c` by `tools/packfonts.py`).
