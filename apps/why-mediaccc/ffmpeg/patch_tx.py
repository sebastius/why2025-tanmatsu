#!/usr/bin/env python3
"""FFmpeg's transform code (libavutil/tx_template.c) has split-radix tables up to 2^21 points in .bss: 8 MB for each
of float, double and int32, far more than the badge's internal RAM. AAC and MP3 need at most 1024 points: keep the
tables and codelets up to 8192. Usage: patch_tx.py <ffmpeg source dir> (does nothing when already patched)."""
import pathlib, re, sys

path = pathlib.Path(sys.argv[1]) / "libavutil/tx_template.c"
src = path.read_text()
big = ("16384", "32768", "65536", "131072", "262144", "524288", "1048576", "2097152")
out = []
for line in src.splitlines(keepends=True):
    s = line.strip()
    if re.match(r"SR_TABLE\((\d+)\)", s) and s.split("(")[1].split(")")[0] in big:
        continue
    if s.startswith("DECL_SR_CODELET(") and s[len("DECL_SR_CODELET("):].split(",")[0] in big:
        continue
    m = re.match(r"&TX_NAME\(ff_tx_fft(\d+)_ns_def\),", s)
    if m and m.group(1) in big:
        continue
    out.append(line)
new = "".join(out)
if new != src:
    path.write_text(new)
    print(f"patched {path}: {len(src.splitlines()) - len(new.splitlines())} lines removed")
else:
    print(f"{path}: already patched")
