# Badge Flasher: notes for Claude

The app flashes a second WHY2025 badge, badge to badge. It does the same steps as the web flasher in
`docs/js/flasher.js` and `docs/js/appfs.js`. Read `README.md` first. This file holds the facts and pitfalls that
the code does not show.

## Files

- **`main/main.c`**
  - UI: the main menu, the screen that waits for the cable, the progress screen with one bar per step;
  - the jobs: update, apps, full install, single steps.
  - The order of a full install is bridge → C6 (after 3 s for the helper to start) → launcher full, as in the web
    flasher.
- **`main/fw.c`**
  - Fetches `FW_BASE manifest.json` (GitHub Pages of sebastius/why2025-tanmatsu).
  - Keeps the files in `/sd/badgeflasher/files/<md5>.bin`. The name is the content, so a file that exists with the
    right size has been checked.
  - `fw_read()` checks the MD5 again and deletes a file that is damaged.
- **`main/flash.c`**
  - Starts USB: GPIO2 = 0 **before** `usb_host_install`, then `cdc_acm_host_install`.
  - Runs a session with esp-serial-flasher's `esp32_usb_cdc_acm_port`; it opens the CH340 through
    `ch34x_vcp_open`.
  - Per item: verify the MD5 → skip it, or compress it with ROM `tdefl` (zlib header) and write it with
    `flash_deflate_*`, then verify the MD5 again.
  - Baud fallback 1.5M → 921600 → 115200. The C6 always runs at 115200, and its session cannot retry, because
    there is no reset.
- **`main/appfs.c`**: a C port of `docs/js/appfs.js`. The CRC is `esp_rom_crc32_le(0, …)` over the whole 32 KB
  copy, the same as the launcher's appfs.c.
- **Shared with Fahrplan:** `gfx.c`, `ui.c`, `theme.c`, `fonts_data.c`, `net.c` and `selfreg.c` are copies from
  `apps/why-fahrplan`. `store.h` is only a stub for `settings.theme`.

## Hardware facts (verified on the badge)

- **USB switch:**
  - The main/bottom USB-C port (carrier J8, "USB C POWER") goes through an FSUSB42 (U11, sold as TPSGM7227) USB
    switch.
  - SEL = `USB_CS` = M.2 pin 22 = **P4 GPIO2**, with a 10k pull-up to 3V3. Its pins:
    - **0 = P4 USB2 HS PHY**, HSD1 = `USB2HS` on the module;
    - **1 = the C6's USB-Serial/JTAG**.
  - ~OE is tied to GND, so the switch is always on.
  - Set GPIO2 before the USB stack starts. Changing it afterwards gave no enumeration.
- **Power:** the bottom port's VBUS is the IP5306 charger input (CC: 5.1k pull-downs), fed from the side port's VBUS
  through diode D1; there is no 5 V boost to the port. So the port has 5 V only while the side port is on USB power
  (as when an unpowered hub lit up during the tests, with the side port on the laptop).
- **Hubs:** the ESP-IDF USB host (esp-usb 1.6) has no transaction translator, so LS/FS devices behind an HS hub are
  refused. The CH340 is FS, so it has to be connected directly.
- **Side port:**
  - The side port (carrier J1) goes to a CH340K on the M.2 module, then to P4 UART0, with DTR/RTS auto-reset.
  - J2 on the module (a USB-C straight to the CH340) is DNP.
- **CH340 baud rates:** measured from a laptop with esptool read-flash:
  - 115200: 88 kbit/s;
  - 921600: 578 kbit/s;
  - 1.152M: 692 kbit/s;
  - 1.5M: 850 kbit/s, OK;
  - 2M and 3M: fail.
- **Other pins:** P4 GPIO12 = C6 CHIP_PU, GPIO13 = C6 BOOT. The helper bridges the C6 UART at a fixed 115200 baud.

## Pitfalls

- **esp-serial-flasher 2.1.0 with a CH340** (all found on a second badge, handled in `flash.c`):
  - It does not set a baud rate when it opens the port, and its own rate change asks for the line coding first, which
    a CH340 does not answer. `set_baud()` replaces it.
  - `esp_loader_flash_verify_known_md5()` wants 32 hex characters, not 16 bytes. "MD5 mismatch" lines from `esf-usb`
    before a write are normal: that is the check whether the region can be skipped.
  - It waits only 1 s per compressed block; `locfd.bin` unpacks to megabytes per block. See `min_timeout_ms`.
  - Its receive buffer is 1024 bytes and drops the rest: read in small pieces (`READ_CHUNK`).

- **Exiting:** `fl_usb_stop()` must run before `bsp_device_restart_to_launcher()`.
  - A USB device-mode test app that restarted with TinyUSB still running once left garbage in the RTC-retained
    bootsel (0x50108000).
  - The AppFS bootloader then crashed in `appfsBlMmap`, and the screen stayed black.
  - Recovery: write zeros to 0x118 bytes at 0x50108000 with esptool's `write_reg`, then do a hard reset.
- **Internal RAM is short.** With 32 KB main stack, 78 KB of static buffers in internal RAM made
  `esp_startup_start_app` assert (`res == pdTRUE`: the main task could not be created). The app then crashed at
  every start, and the retained bootsel sent every reset back into it, leaving a black screen. Recovery is the same
  as for a garbage bootsel (see the next item). Big static buffers therefore go to PSRAM with `EXT_RAM_BSS_ATTR`, as
  in `fw.c` and `appfs.c`. Keep `.dram0.bss` near Fahrplan's 16 KB; check it with
  `riscv32-esp-elf-objdump -h build/why2025/application.elf`.
- **AppFS is 8 MB.** Check that the app fits beside the others: `appfs list`.
- **Size limit:** the AppFS bootloader maps at most 50 × 64 KB of an app. `build.sh` checks this.
- **Connecting resets the target:** `esp_loader_connect*()` always calls `enter_bootloader` (DTR/RTS). For the C6
  behind the helper that would reset the P4 and stop the helper. `open_port(false)` therefore uses a copy of the
  ops with `enter_bootloader` as a no-op.
- **SD card:** never format it, and never touch files outside `/sd/badgeflasher` and
  `/sd/apps/com.github.sebastius.badgeflasher`. The user's card holds other data.
- **Raw flash writes:** check that start + size stays inside the partition. P4 layout:
  - nvs 0x9000;
  - ota_0 0x20000–0x420000;
  - appfs 0x420000–0xC20000;
  - locfd 0xC20000–0x1000000.

## Not yet tested (needs a second badge)

- Opening the CH340 with `ch34x_vcp_open` and DTR/RTS reset through it.
- The CH34x driver accepting a line coding of 1.5 Mbaud.
- The ROM tdefl together with the stub's inflate. In theory this works, because the zlib header flag matches what
  esptool sends.
- The C6 session through the helper with the no-reset ops.
- An AppFS commit written by the badge, then read by the launcher.
- Whether the other badge runs on the 5 V from the cable, or needs its own battery.
