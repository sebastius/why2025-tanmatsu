#!/usr/bin/env python3
"""Add a DEVICE=why2025 build to a Tanmatsu app that uses badgeteam/badge-bsp.

Usage: port_app_to_why2025.py <app dir>

- sdkconfigs/why2025 is derived from sdkconfigs/tanmatsu with WHY2025 hardware settings
- Makefile gets a `why2025` device (esp32p4)
- badge-bsp is redirected to the patched local copy in /home/bas/why2025badge/components/badge-bsp
"""
import pathlib
import re
import sys

BSP_PATH = str(pathlib.Path(__file__).resolve().parents[1] / "components/badge-bsp")

# Tanmatsu-only settings that must not end up in the WHY2025 config
DROP = re.compile(
    r"^(CONFIG_BSP_TARGET_TANMATSU|CONFIG_ESPTOOLPY_FLASHMODE_|CONFIG_SPIRAM_SPEED_|"
    r"CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_|CONFIG_ESP_HOSTED_SDIO_RESET_SLAVE_USING_CALLBACK|"
    r"CONFIG_ESP_HOSTED_SLAVE_RESET_ONLY_IF_NECESSARY|CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG|"
    r"CONFIG_ESP32P4_REV_MIN_|CONFIG_ESP_REV_MIN_FULL|CONFIG_ESP32P4_SELECTS_REV_LESS_V3)"
)

WHY2025 = """
# --- WHY2025 badge hardware (added by port_app_to_why2025.py) ---
CONFIG_BSP_TARGET_WHY2025=y
CONFIG_ESPTOOLPY_FLASHMODE_DIO=y
# PSRAM: 120 MHz, or 200 MHz on modules with the PSRAM supply mod: picked at boot from a marker in flash at 0x1F000
# (patches/esp-idf, tools/patch_esp_idf.sh). Without the mod, DMA writes (the SD card) flip bits from 140 MHz.
CONFIG_SPIRAM_SPEED_WHY_SELECT=y
CONFIG_ESP_CONSOLE_UART_DEFAULT=y
CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_CMD_SLOT_1=33
CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_CLK_SLOT_1=32
CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D0_SLOT_1=28
CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D1_4BIT_BUS_SLOT_1=31
CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D2_4BIT_BUS_SLOT_1=30
CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D3_4BIT_BUS_SLOT_1=29
CONFIG_ESP_HOSTED_SDIO_GPIO_RESET_SLAVE=12
CONFIG_ESP_HOSTED_SLAVE_RESET_ON_EVERY_HOST_BOOTUP=y
CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y
CONFIG_ESP32P4_REV_MIN_0=y
"""


def main(app: pathlib.Path) -> None:
    src = app / "sdkconfigs" / "tanmatsu"
    if not src.exists():
        sys.exit(f"{src} not found")
    kept = [l for l in src.read_text().splitlines() if not DROP.match(l.strip())]
    (app / "sdkconfigs" / "why2025").write_text("\n".join(kept) + "\n" + WHY2025)

    mk = app / "Makefile"
    if mk.exists():
        s = mk.read_text()
        if "DEVICE), why2025)" not in s:
            new, n = re.subn(r"(ifeq \(\$\(DEVICE\), tanmatsu\)\n)", r"ifeq ($(DEVICE), why2025)\nIDF_TARGET ?= esp32p4\nelse \1", s, count=1)
            if n == 0:
                print("WARNING: no 'ifeq ($(DEVICE), tanmatsu)' in Makefile; add the why2025 device by hand")
            else:
                mk.write_text(new)

    for yml in app.rglob("idf_component.yml"):
        if "managed_components" in yml.parts or ".git" in yml.parts:
            continue
        s = yml.read_text()
        m = re.search(r'^(\s*)badgeteam/badge-bsp:\s*"?[^"\n]*"?\s*$', s, re.M)
        if m:
            ind = m.group(1)
            s = s[: m.start()] + f'{ind}badgeteam/badge-bsp:\n{ind}  version: "*"\n{ind}  override_path: "{BSP_PATH}"' + s[m.end():]
            yml.write_text(s)
            print("patched", yml)
    print("ported", app)


if __name__ == "__main__":
    main(pathlib.Path(sys.argv[1]).resolve())
