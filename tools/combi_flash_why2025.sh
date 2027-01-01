#!/bin/bash
# Full flash of a WHY2025 badge on the side USB-C port: the C6 (ESP-Hosted, via the P4 UART bridge)
# and the P4 (web flasher set in docs/firmware/p4), keeping the P4's NVS (0x19000-0x1D000: WiFi and
# settings) and the PSRAM speed marker (0x1F000). The bridge overwrites both: it sits at 0x10000-0x3E8A0.
# Usage: tools/combi_flash_why2025.sh <last MAC bytes, e.g. 7d:b6> [port]
# The MAC check stops it when another badge is connected. Backups go to backups/ (never commit them).
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
E=$ROOT/.venv/bin/esptool; WANT=${1:?give the last MAC bytes, e.g. 7d:b6}; P=${2:-/dev/ttyUSB0}
M=$($E --chip esp32p4 -p "$P" chip-id 2>&1 | grep MAC | head -1)
case "$M" in *"$WANT"*) ;; *) echo "other badge: $M"; exit 1;; esac
T=$(date +%Y%m%d-%H%M); TAG=${WANT//:/}
NV=backups/why-$TAG-nvs-$T.bin; PS=backups/why-$TAG-psram-marker-$T.bin
$E --chip esp32p4 -p "$P" -b 921600 read-flash 0x19000 0x4000 "$NV" >/dev/null 2>&1 || { echo "reading the NVS failed"; exit 1; }
$E --chip esp32p4 -p "$P" -b 921600 read-flash 0x1F000 0x1000 "$PS" >/dev/null 2>&1 || { echo "reading the PSRAM marker failed"; exit 1; }
echo "NVS: $NV; PSRAM marker: $(head -c 8 "$PS" | grep -q WHYPSRAM && echo 200 MHz || echo none, 120 MHz)"
echo "bridge: $(cd docs/firmware/bridge && $E --chip esp32p4 -p "$P" -b 921600 write-flash --flash-mode dio --flash-freq 40m --flash-size 16MB 0x2000 bootloader.bin 0x8000 partition-table.bin 0x10000 c6_uart_bridge.bin 2>&1 | grep -c verified)/3"
sleep 3
echo "C6: $(cd docs/firmware/c6 && $E --chip esp32c6 -p "$P" -b 115200 --before no-reset --after no-reset write-flash 0x0 bootloader.bin 0x8000 partition-table.bin 0xd000 ota_data_initial.bin 0x10000 network_adapter.bin 2>&1 | grep -c 'Hash of data verified')/4"
printf 'WHY2025-C6-BRIDGE-EXIT-TO-P4-ROM' > "$P"; sleep 2
echo "P4: $(cd docs/firmware/p4 && $E --chip esp32p4 -p "$P" -b 921600 write-flash --flash-mode dio --flash-freq 40m --flash-size 16MB 0x2000 bootloader.bin 0x8000 partition-table.bin 0x19000 "$ROOT/$NV" 0x1d000 ota_data_initial.bin 0x1f000 "$ROOT/$PS" 0x20000 launcher.bin 0x420000 appfs.bin 0xc20000 locfd.bin 2>&1 | grep -c 'Hash of data verified')/8"
timeout 40 "$ROOT/.venv/bin/python" -c "
import serial,time
s=serial.Serial('$P',115200,timeout=1); s.dtr=False; s.rts=True; time.sleep(0.1); s.rts=False
t=time.time()
try:
    while time.time()-t<30:
        l=s.readline().decode(errors='replace').rstrip()
        if any(k in l for k in ('App version','Speed:','memory test','Identified slave','ensure_slave','abort','Guru')): print(l[:160])
except Exception as e: print('port gone:', e.__class__.__name__)
"
