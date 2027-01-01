# Tanmatsu launcher op de WHY2025 badge

Alles hier is lokaal gebouwd op 2026-12-08.

## Onderdelen
- `tanmatsu-launcher/` (branch `why2025`, niet gecommit): launcher met `DEVICE=why2025`
  - `sdkconfigs/why2025`: board-config (DIO flash, PSRAM 80 MHz, esp-hosted SDIO pinnen 28-33, C6 reset GPIO12)
  - `fat/why2025/`: iconen voor de interne FAT-partitie
  - `components/badge-bsp/`: lokale kopie van badgeteam/badge-bsp 2.0.2 + WHY2025 SD-kaart-driver
  - kleine `#if`-aanpassingen in `main/common/device.c`, `main/common/display.c`, `main/menu/firmware_update.c`, plus `Makefile`
- `c6-hosted/fork/slave/`: ESP-Hosted 2.12.3 slave-firmware voor de C6 (SDIO), passend bij de launcher.
  Aangepast: de C6 stuurt de schermverlichting (C6 GPIO15) en toetsenbordverlichting (C6 GPIO10) aan met PWM,
  net als BadgeVMS (25 kHz, 10%, max 80/255). Zonder dit blijft het scherm zwart.
- `tools/c6-uart-bridge/`: P4-programma dat de C6 in downloadmodus zet en UART doorgeeft (C6 flashen via de zijpoort)
- `tools/c6-probe/`: diagnose van C6 UART/reset-pinnen

## Pinnen (geverifieerd)
P4 GPIO12 = C6 CHIP_PU, GPIO13 = C6 BOOT, GPIO15 = P4 RX <- C6 TX, GPIO16 = P4 TX -> C6 RX.

## Bouwen
    cd tanmatsu-launcher
    make build DEVICE=why2025 FAT=1 IDF_PATH=$PWD/../esp-idf IDF_SOURCE=$PWD/../esp-idf/export.sh IDF_TOOLS_PATH=$HOME/.espressif

## Flashen
P4 (zijpoort, /dev/ttyUSB0):
    cd tanmatsu-launcher/build/why2025 && ../../../.venv/bin/esptool --chip esp32p4 -p /dev/ttyUSB0 -b 921600 write-flash @flash_args

C6 en P4 samen (nodig na BadgeVMS: een P4-module met BadgeVMS zet bij het opstarten zijn eigen firmware op de C6):
    tools/combi_flash_why2025.sh <laatste MAC-bytes, bv. 7d:b6>
Dat doet de stappen hieronder en bewaart de NVS (0x19000-0x1D000) en het PSRAM-snelheidskenmerk (0x1F000):
de bridge op 0x10000-0x3E8A0 overschrijft beide.
    1. flash de bridge (docs/firmware/bridge) naar de P4
    2. flash de C6 (docs/firmware/c6) via de bridge: esptool --chip esp32c6 -p /dev/ttyUSB0 -b 115200 --before no-reset --after no-reset write-flash ...
    3. flash de P4-set (docs/firmware/p4) met de NVS en het kenmerk terug

## PSRAM-snelheid
Elke build kiest bij het opstarten 120 of 200 MHz (CONFIG_SPIRAM_SPEED_WHY_SELECT, patches/esp-idf-6.1). 200 MHz alleen
als op 0x1F000 (partitie phy_init, door de P4 niet gebruikt) het kenmerk staat: "WHYPSRAM", dan 200 en ~200 (32 bit,
little endian). Alleen voor M.2-modules met de PSRAM-voedingsmod (docs/hardware/psram-voeding): zonder die mod geven
DMA-schrijfacties vanaf 140 MHz bitfouten. Zetten: Settings > PSRAM speed op de badge, of de webflasher.

## Terug naar BadgeVMS
    esptool --chip esp32p4 -p /dev/ttyUSB0 write-flash 0 firmware/badgevms-v12/build/firmware_badgevms-v12.bin
(BadgeVMS zet zelf zijn C6-firmware terug.) Volledige backups van vóór alles: backups/.

## Toetsenbord (TCA8418)
- De INT-lijn van de TCA8418 is niet met de P4 verbonden: de BSP pollt nu elke 20 ms (`targets/why2025/badge_bsp_input.c`).
- De TCA8418 verliest zijn configuratie wanneer de C6 gereset wordt (ESP-Hosted doet dat bij het opstarten van de radio).
  De poll-taak controleert elke 500 ms `KE_IEN` en configureert opnieuw als die weg is.

## Tanmatsu-apps opnieuw bouwen voor de WHY2025
- Gedeelde, gepatchte BSP: `components/badge-bsp` (launcher en apps gebruiken deze via `override_path`).
- `tools/port_app_to_why2025.py <app-map>`: voegt `DEVICE=why2025` toe aan een Tanmatsu-app.
  Daarna: `make build DEVICE=why2025 IDF_PATH=... IDF_SOURCE=... IDF_TOOLS_PATH=...`
- `tools/install_apps_why2025.py <slug>=<bin>[:<titel>]`: zet apps in AppFS (bestaande apps blijven staan).

## BadgeLink via de zijpoort
De launcher tunnelt BadgeLink over UART0 (CH340). `tools/badgelink-why.sh` schakelt de badge om
(logs uit, 921600 baud) en roept daarna `badgelink.py` aan, bijv. `tools/badgelink-why.sh fs list /sd`
of `tools/badgelink-why.sh start <slug>`. Terug naar normale console: badge resetten.
`tools/upload_dir_why.sh <lokale map> <nieuwe map op /sd>` uploadt een map; schrijft nooit in een
bestaande map (behalve met RESUME=1 voor een eerder afgebroken upload).
