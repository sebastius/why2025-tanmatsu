# Matter light

The WHY2025 badge screen as a Matter light over Wi-Fi (esp-matter's light example with the screen as the lamp).

- Wi-Fi: the network saved in the launcher. BLE runs on the C6 over ESP-Hosted.
- Pairing code `3497-011-2332` (setup PIN 20202021, discriminator 3840). Test certificates: not for real products.
- Enter: on/off. Esc: back to the launcher. `SHOT` on the serial console sends a screenshot.
- Test from a PC: `chip-tool pairing onnetwork 1 20202021`, then `chip-tool onoff toggle 1 1`.

Build: `tools/matter/setup.sh` once (esp-matter, several GB), then `./build.sh`.
