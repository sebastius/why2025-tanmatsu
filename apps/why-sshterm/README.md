# SSH Terminal for the WHY2025 badge

An SSH client app for the Tanmatsu launcher on the WHY2025 badge.

- **Keys**: generate Ed25519 keys on the badge (stored in internal flash, `/int/sshterm/keys`, optional
  passphrase), show the public key as text and QR code, install it on a host (`authorized_keys`), back it up to SD.
- **Address book** with per-host user, port, key and route (auto / direct / Tailscale / WireGuard), an optional
  **jump host** (another entry of the address book, like `ssh -J`; chains of up to 3), quick connect, host key
  check with fingerprint on first connect.
- **Terminal**: libvterm (xterm-256color), 9 themes, Spleen fonts 6×12 to 16×32, scrollback, Fn+1…= for F1–F12,
  Fn+arrows for PgUp/PgDn/Home/End, symbol keys for menu, theme, font, scrollback, special keys and quit.
- **Rotation**: the screen turns with the badge; *Settings → Rotate with the badge* switches that off for this app,
  Fn + R for all apps.
- **Tailscale**: the badge joins your tailnet as its own node (log in with a QR code) using
  [MicroLink](components/microlink/README.WHY2025); hosts on the tailnet are reached over it.
- **WireGuard**: a plain WireGuard tunnel to one server, next to Tailscale (*Settings → WireGuard*). Import a
  client config (wg-quick `.conf`) from `/sd/sshterm/` on the SD card, or make a key pair on the badge and add the
  shown `[Peer]` section (also as QR code) to the server. The config is kept in `/int/sshterm/wireguard.conf`.
  Hosts whose address lies in the tunnel's AllowedIPs go through it (route *auto*; with *WireGuard* also for
  `0.0.0.0/0`); the tunnel is never the default route. IPv4 only, one peer, no DNS from the config.
- **Sessions**: up to 4 at once (SSH and serial); open ones are at the top of the host list and keep reading in
  the background; the session menu switches between them. Status bar: `[+N]` = other sessions with new output.
- **Keepalive and reconnect**: SSH keepalives (*Settings*, default 30 s) and TCP keepalive; a dropped connection
  reconnects by itself (2 s … 60 s, 10 tries), with the cached password/passphrase.
- **Startup command** per host: run instead of the shell (`ssh host cmd`), or typed into the shell (e.g. `tmux
  new -A -s main`).
- **Snippets**: a list of texts to send (`\n` Enter, `\t`, `\e`, `\xNN`), edited under *Settings*, sent from the
  session (triangle key or menu). Stored in `/int/sshterm/snippets.txt`.
- **Bell**: flash the screen, beep, blink the keyboard light (any combination).
- **Wake-on-LAN**: a MAC per host; when the host does not answer it is woken and the connection waits for it.
- **Files (SFTP)**: browse the server, download to `/sd/sshterm/downloads`, upload from the SD card, view the start
  of a file, new folder, rename, delete. From the session menu or the host editor.
- **Logging**: per host, the session text goes to `/sd/sshterm/logs/<name>-<date>.log` (or switch it on in the
  session menu).
- **Import**: private keys (OpenSSH, PEM; ed25519, ECDSA, RSA) and `~/.ssh/config` (Host, HostName, User, Port,
  IdentityFile, ProxyJump, RemoteCommand) from `/sd/sshterm/`.
- **Serial terminal**: a serial entry in the address book, with baud rate, data bits, parity, stop bits, flow
  control (RTS/CTS, XON/XOFF), what Enter and Backspace send, incoming line ends, local echo, hex view, a delay
  between characters, break. Ports:
  - a **USB serial adapter** on the bottom USB-C port (CDC-ACM, CH34x, CP210x, FTDI; DTR/RTS choosable);
  - a **UART on the addon connector** at the top (default TX = addon GPIO0 = P4 GPIO7, RX = addon GPIO1 = P4
    GPIO5; also GPIO2 = P4 GPIO3, GPIO3 = P4 GPIO8, GPIO4 = P4 GPIO10 for RTS/CTS; inverting; 3.3 V only);
  - the **built-in CH340** on the USB-C side port (UART0): the badge as a terminal for the computer at the other
    end. The badge's log output stops during the session. Open the port on the computer with DTR and RTS off:
    they reset the badge.

Build: `./build.sh` (ESP-IDF 6.0.2, see the top-level README), install with
`tools/install_apps_why2025.py com.github.sebastius.sshterm=apps/why-sshterm/build/why2025/application.bin:"SSH Terminal"`.

Third-party code, each under its own licence: libssh 0.12 (LGPL-2.1, via the ESP-IDF port of david-cermak, see
`components/libssh/README.WHY2025`), libvterm (MIT), qrcodegen by Project Nayuki (MIT), the Espressif USB host CDC-ACM/CH34x/CP210x/FTDI drivers (Apache-2.0), MicroLink (MIT, WireGuard
BSD-3-Clause), Spleen fonts by Frederic Cambus (BSD-2-Clause, `main/LICENSE.spleen`; `fonts-src/fonts_data.c` is
generated from them by `tools/bdf2c.py` and packed into `main/fonts_packed.c` by `tools/packfonts.py`).
