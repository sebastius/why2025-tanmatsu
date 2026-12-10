#!/usr/bin/env python3
"""Collect the current builds into docs/firmware/ for the web flasher (GitHub Pages).

Usage: tools/make_webflasher.py

Takes the builds from:
  tanmatsu-launcher/build/why2025        (make build DEVICE=why2025 FAT=1)
  c6-hosted/fork/slave/build             (ESP-Hosted slave for the C6)
  tools/c6-uart-bridge/build             (P4 program that lets the host flash the C6)
  APPS below                             (each app's build/why2025/application.bin)
and writes the binaries, an AppFS image with the apps, the internal FAT image (/int) with the
launcher's files plus a folder per app (metadata.json, icons and data files, so the launcher shows
the icons) and manifest.json.
"""
import datetime
import hashlib
import importlib.util
import json
import pathlib
import shutil
import subprocess
import sys
import tempfile
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[1]
OUT = ROOT / "docs/firmware"

APPFS_SIZE = 8192 * 1024
FAT_SIZE = 3968 * 1024  # locfd partition
APPS = [  # (slug, title, binary, metadata folder, extra files for /int/apps/<slug>/)
    ("com.github.sebastius.sshterm", "SSH Terminal", "apps/why-sshterm/build/why2025/application.bin",
     "apps/why-sshterm/metadata", []),
    ("com.annejan.supaplex", "Supaplex", "apps/tanmatsu-supaplex/build/why2025/application.bin",
     "apps/tanmatsu-supaplex/metadata", []),
    ("com.github.sebastius.comicchat", "Comic Chat", "apps/why-comicchat/build/why2025/application.bin",
     "apps/why-comicchat/metadata", ["apps/why-comicchat/build/why2025/art.bin"]),
    ("com.github.sebastius.fahrplan", "Fahrplan", "apps/why-fahrplan/build/why2025/application.bin",
     "apps/why-fahrplan/metadata", []),
    ("com.github.sebastius.weather", "Weather station", "apps/why-weather/build/why2025/application.bin",
     "apps/why-weather/metadata", []),
]

# (group, name in docs/firmware/<group>/, source, flash address)
PARTS = [
    ("p4", "bootloader.bin", "tanmatsu-launcher/build/why2025/bootloader/bootloader.bin", 0x2000),
    ("p4", "partition-table.bin", "tanmatsu-launcher/build/why2025/partition_table/partition-table.bin", 0x8000),
    ("p4", "ota_data_initial.bin", "tanmatsu-launcher/build/why2025/ota_data_initial.bin", 0x1D000),
    ("p4", "launcher.bin", "tanmatsu-launcher/build/why2025/launcher.bin", 0x20000),
    ("p4", "appfs.bin", None, 0x420000),  # generated below
    ("p4", "locfd.bin", None, 0xC20000),  # generated below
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
    for slug, title, path, meta_dir, _ in APPS:
        data = (ROOT / path).read_bytes()
        meta = json.loads((ROOT / meta_dir / "metadata.json").read_text())
        version = meta["application"][0].get("revision", 1)
        fs.create_file(slug, title, version, data)
        # also on its own, for installing one app (docs/js/appfs.js)
        dst = OUT / "apps" / f"{slug}.bin"
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
        apps.append({"slug": slug, "title": title, "version": meta.get("version", ""), "revision": version,
                     "description": meta.get("description", ""), "file": f"apps/{slug}.bin", "size": len(data),
                     "md5": hashlib.md5(data).hexdigest()})
    data = bytes(fs.get_data())
    # Only up to the last used 4 KB: the rest is free (0xFF) in the metadata anyway.
    end = len(data.rstrip(b"\xff"))
    end = (end + 4095) // 4096 * 4096
    return data[:end], apps


def fat_image():
    """The /int FAT image: the launcher's own files plus /apps/<slug>/ for each app."""
    with tempfile.TemporaryDirectory() as tmp:
        base = pathlib.Path(tmp) / "fat"
        shutil.copytree(ROOT / "tanmatsu-launcher/fat/why2025", base)
        for slug, title, binary, meta_dir, extra in APPS:
            d = base / "apps" / slug
            d.mkdir(parents=True)
            meta = json.loads((ROOT / meta_dir / "metadata.json").read_text())
            # The binary is in AppFS already: this folder gives the launcher the name and icons.
            entries = meta["application"]
            app = dict(next((e for e in entries if "why2025" in [t.lower() for t in e.get("targets", [])]), entries[0]))
            app["targets"] = ["WHY2025"]
            for k in ("assets", "external_only"):
                app.pop(k, None)
            meta["application"] = [app]
            (d / "metadata.json").write_text(json.dumps(meta, indent=2) + "\n")
            for icon in meta.get("icon", {}).values():
                shutil.copy(ROOT / meta_dir / icon, d / icon)
            for f in extra:
                shutil.copy(ROOT / f, d / pathlib.Path(f).name)
        out = pathlib.Path(tmp) / "locfd.bin"
        subprocess.run([str(idf_python()), str(ROOT / "esp-idf/components/fatfs/wl_fatfsgen.py"), str(base),
                        "--long_name_support", "--use_default_datetime", "--partition_size", str(FAT_SIZE),
                        "--output_file", str(out), "--sector_size", "4096"], check=True)
        return out.read_bytes()


def idf_python():
    """wl_fatfsgen.py needs the ESP-IDF Python environment (construct)."""
    envs = sorted(pathlib.Path.home().glob(".espressif/python_env/idf6*/bin/python"))
    if not envs:
        raise SystemExit("ESP-IDF Python environment not found (~/.espressif/python_env/idf6*)")
    return envs[-1]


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
        "appfs": {"address": 0x420000, "size": APPFS_SIZE},
        "apps": [],
    }
    for group, name, src, addr in PARTS:
        dst = OUT / group / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        if src is None and name == "appfs.bin":
            data, manifest["apps"] = appfs_image()
        elif src is None:
            data = fat_image()
        else:
            data = (ROOT / src).read_bytes()
        dst.write_bytes(data)
        manifest["parts"].setdefault(group, []).append({
            "file": f"{group}/{name}", "address": addr, "size": len(data), "md5": hashlib.md5(data).hexdigest()})
        print(f"{group}/{name:24} 0x{addr:07x} {len(data) // 1024:6} KB")
    # Comic Chat downloads its drawings from here when art.bin is not on the device (comic/art_blob.h)
    art = (ROOT / "apps/why-comicchat/build/why2025/art.bin").read_bytes()
    dst = OUT / "comicchat" / f"art-{zlib.crc32(art) & 0xFFFFFFFF:08x}.bin"
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(art)
    print("wrote", dst)
    # The launcher's OTA channel (tanmatsu-launcher/main/menu/firmware_update.c): it updates when the
    # version in the image's app description differs from the running one, so that must be a clean one.
    launcher = (ROOT / "tanmatsu-launcher/build/why2025/launcher.bin").read_bytes()
    desc = launcher.find(bytes.fromhex("3254cdab"))  # ESP_APP_DESC_MAGIC_WORD
    version = launcher[desc + 16:desc + 48].split(b"\0")[0].decode() if desc >= 0 else "?"
    if "dirty" in version or manifest["launcher"] not in version:
        print(f"WARNING: launcher.bin says version {version}, the launcher checkout is {manifest['launcher']}: "
              "rebuild it (idf.py reconfigure) before publishing an OTA update", file=sys.stderr)
    dst = OUT / "ota" / "why2025-stable.bin"
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(launcher)
    manifest["ota"] = {"file": "ota/why2025-stable.bin", "version": version}
    print("wrote", dst, version)
    (OUT / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print("wrote", OUT / "manifest.json")


if __name__ == "__main__":
    main()
