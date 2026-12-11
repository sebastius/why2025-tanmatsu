#!/usr/bin/env python3
"""Rename the .bss/.sbss sections of FFmpeg's static libraries to .ext_ram.bss.*, which ESP-IDF places in PSRAM
(CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY). FFmpeg's tables (MP3/AAC dequantisation, VLCs) are over 500 KB of
.bss, more than the internal RAM has. Usage: bss_to_psram.py <objdump> <objcopy> lib.a..."""
import re, subprocess, sys, tempfile

objdump, objcopy, libs = sys.argv[1], sys.argv[2], sys.argv[3:]
for lib in libs:
    out = subprocess.run([objdump, "-h", lib], capture_output=True, text=True, check=True).stdout
    names = sorted(set(re.findall(r"^\s*\d+\s+(\.s?bss(?:\.\S+)?)\s", out, re.M)))
    with tempfile.NamedTemporaryFile("w", suffix=".args", delete=False) as f:
        for n in names:
            f.write(f"--rename-section {n}={'.ext_ram.bss' + n[n.index('bss') + 3:]}\n")
    subprocess.run([objcopy, "@" + f.name, lib], check=True)
    print(f"{lib}: {len(names)} sections to PSRAM")
