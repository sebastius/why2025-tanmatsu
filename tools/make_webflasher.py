#!/usr/bin/env python3
"""Collect the current builds into docs/firmware/ for the web flasher (GitHub Pages).

Usage: tools/make_webflasher.py

Takes the builds from:
  tanmatsu-launcher/build/why2025        (make build DEVICE=why2025 FAT=1)
  c6-hosted/fork/slave/build             (ESP-Hosted slave for the C6)
  tools/c6-uart-bridge/build             (P4 program that lets the host flash the C6)
  APPS below                             (each app's build/why2025/application.bin)
and writes the binaries, an AppFS image with the apps and manifest.json.
"""
import datetime
import hashlib
import importlib.util
import json
import pathlib
import shutil
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[1]
OUT = ROOT / "docs/firmware"

APPFS_SIZE = 8192 * 1024
APPS = [  # (slug, title, binary)
    ("nl.why2025.sshterm", "SSH Terminal", "apps/why-sshterm/build/why2025/application.bin"),
    ("com.annejan.supaplex", "Supaplex", "apps/tanmatsu-supaplex/build/why2025/application.bin"),
]

# (group, name in docs/firmware/<group>/, source, flash address)
PARTS = [
    ("p4", "bootloader.bin", "tanmatsu-launcher/build/why2025/bootloader/bootloader.bin", 0x2000),
    ("p4", "partition-table.bin", "tanmatsu-launcher/build/why2025/partition_table/partition-table.bin", 0x8000),
    ("p4", "ota_data_initial.bin", "tanmatsu-launcher/build/why2025/ota_data_initial.bin", 0x1D000),
    ("p4", "launcher.bin", "tanmatsu-launcher/build/why2025/launcher.bin", 0x20000),
    ("p4", "appfs.bin", None, 0x420000),  # generated below
    ("p4", "locfd.bin", "tanmatsu-launcher/build/why2025/locfd.bin", 0xC20000),
    ("c6", "bootloader.bin", "c6-hosted/fork/slave/build/bootloader/bootloader.bin", 0x0),
    ("c6", "partition-table.bin", "c6-hosted/fork/slave/build/partition_table/partition-table.bin", 0x8000),
    ("c6", "ota_data_initial.bin", "c6-hosted/fork/slave/build/ota_data_initial.bin", 0xD000),
    ("c6", "network_adapter.bin", "c6-hosted/fork/slave/build/network_adapter.bin", 0x10000),
    ("bridge", "bootloader.bin", "tools/c6-uart-bridge/build/bootloader/bootloader.bin", 0x2000),
    ("bridge", "partition-table.bin", "tools/c6-uart-bridge/build/partition_table/partition-table.bin", 0x8000),
    ("bridge", "c6_uart_bridge.bin", "tools/c6-uart-bridge/build/c6_uart_bridge.bin", 0x10000),
]


def load_appfs():
    spec = importlib.util.spec_from_file_location(
        "appfs", ROOT / "tanmatsu-launcher/managed_components/badgeteam__appfs/tools/appfs.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def appfs_image():
    appfs = load_appfs()
    fs = appfs.AppFS(APPFS_SIZE)
    apps = []
    for slug, title, path in APPS:
        data = (ROOT / path).read_bytes()
        fs.create_file(slug, title, 1, data)
        apps.append({"slug": slug, "title": title, "size": len(data)})
    data = bytes(fs.get_data())
    # Only up to the last used 4 KB: the rest is free (0xFF) in the metadata anyway.
    end = len(data.rstrip(b"\xff"))
    end = (end + 4095) // 4096 * 4096
    return data[:end], apps


def git_rev(path):
    try:
        return subprocess.run(["git", "-C", str(ROOT / path), "rev-parse", "--short", "HEAD"], capture_output=True,
                              text=True, check=True).stdout.strip()
    except Exception:
        return None


def main():
    if OUT.exists():
        shutil.rmtree(OUT)
    manifest = {
        "date": datetime.date.today().isoformat(),
        "launcher": git_rev("tanmatsu-launcher"),
        "repo": git_rev("."),
        "parts": {},
        "apps": [],
    }
    for group, name, src, addr in PARTS:
        dst = OUT / group / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        if src is None:
            data, manifest["apps"] = appfs_image()
        else:
            data = (ROOT / src).read_bytes()
        dst.write_bytes(data)
        manifest["parts"].setdefault(group, []).append({
            "file": f"{group}/{name}", "address": addr, "size": len(data), "md5": hashlib.md5(data).hexdigest()})
        print(f"{group}/{name:24} 0x{addr:07x} {len(data) // 1024:6} KB")
    (OUT / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print("wrote", OUT / "manifest.json")


if __name__ == "__main__":
    main()
