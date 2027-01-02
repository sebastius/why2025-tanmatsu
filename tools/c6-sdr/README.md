# esp-sdr on the WHY2025 badge's C6

[ESPARGOS esp-sdr](https://github.com/ESPARGOS/esp-sdr) (GPLv3) turns the C6's Wi-Fi receiver into a
receive-only SDR around 2.4 GHz. On the badge it sits in the C6's second app partition (ota_1, 0x1F0000), next
to ESP-Hosted in ota_0. The P4 app apps/why-sdr asks our C6 firmware (c6-hosted/fork/slave/main/why2025_sdr.c)
to start it once, and then talks to it over the C6's UART0 at 1 Mbaud: a spectrum and waterfall on the badge, or
in PC mode passed on to the side USB-C port for the ESPARGOS browser viewer and tools. esp-sdr itself sets ota_0 as the next boot, so any reset brings ESP-Hosted
back.

`./build.sh` fetches esp-sdr at a fixed commit, applies why2025.patch and builds it with ESP-IDF 6.1.
