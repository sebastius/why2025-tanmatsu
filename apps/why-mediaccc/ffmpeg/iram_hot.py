#!/usr/bin/env python3
"""Move the H.264 decoder's hottest functions to internal RAM: rename their .text.<function> sections in the static
library to <prefix>.text.<function>. Code in internal RAM does not compete with the decoded pictures for the L2 cache
(from which flash code and PSRAM data are both read).

  --to=.iram1  ESP-IDF's IRAM, below the 2nd stage bootloader: small on the ESP32-P4 before v3
  --to=.dram1  (default) the upper internal RAM (0x4ff40000-), which ESP-IDF loads as initialised data; executing
               it needs CONFIG_ESP_SYSTEM_MEMPROT=n (no PMP split between code and data)

Usage: iram_hot.py <objdump> <objcopy> libavcodec.a [--to=prefix] member.o[:exclude-regex[:include-regex]]..."""
import re, subprocess, sys, tempfile

objdump, objcopy, lib, specs = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
prefix = ".dram1"
if specs and specs[0].startswith("--to="):
    prefix = specs.pop(0)[5:]
out = subprocess.run([objdump, "-h", lib], capture_output=True, text=True, check=True).stdout
members, cur = {}, None
for line in out.splitlines():
    m = re.match(r"^(\S+\.o):\s+file format", line)
    if m:
        cur = members.setdefault(m.group(1), [])
        continue
    m = re.match(r"^\s*\d+\s+((?:\.iram1|\.dram1)?\.text\.\S+)\s+([0-9a-f]+)\s", line)
    if m and cur is not None:
        cur.append((m.group(1), int(m.group(2), 16)))
renames, total = [], 0
for spec in specs:
    member, _, rest = spec.partition(":")
    exclude, _, include = rest.partition(":")
    if member not in members:
        sys.exit(f"{member} not in {lib}")
    for name, size in members[member]:
        if exclude and re.search(exclude, name):
            continue
        if include and not re.search(include, name):
            continue
        renames.append(name)
        total += size
with tempfile.NamedTemporaryFile("w", suffix=".args", delete=False) as f:
    for n in sorted(set(renames)):
        base = re.sub(r"^\.(iram1|dram1)", "", n)
        if prefix + base != n:
            f.write(f"--rename-section {n}={prefix}{base}\n")
subprocess.run([objcopy, "@" + f.name, lib], check=True)
print(f"{lib}: {len(set(renames))} functions, {total} bytes to {prefix}")
