#!/usr/bin/env python3
"""Install app binaries into the AppFS partition of a WHY2025 badge running the Tanmatsu launcher.

Usage: install_apps_why2025.py <slug>=<binary>[:<title>] [-<slug>] [...]
       (-<slug> removes that app)

Keeps a local copy of the AppFS partition (tools/.appfs_cache.bin). The badge checks that copy
with an on-chip MD5 (seconds); only when it no longer matches is the whole 8 MB partition read
again. Then the given apps are added/replaced and only the changed 4 KB sectors are written.
The launcher lists AppFS entries even without metadata.
"""
import importlib.util
import pathlib
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
ESPTOOL = str(ROOT / ".venv/bin/esptool")
PORT = "/dev/ttyUSB0"
APPFS_OFFSET = 0x420000  # partition_tables/esp32p4-16mb.csv of the launcher
APPFS_SIZE = 8192 * 1024
SECTOR = 4096
CACHE = ROOT / "tools/.appfs_cache.bin"

spec = importlib.util.spec_from_file_location(
    "appfs", ROOT / "tanmatsu-launcher/managed_components/badgeteam__appfs/tools/appfs.py")
appfs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(appfs)


def delete_file(fs, name):
    """Free all pages of AppFS file `name` (appfs.py has no delete). Returns True if it existed."""
    meta = fs.get_metadata()
    for start in range(appfs.APPFS_PAGES):
        page = meta.pageInfo[start]
        if page.get_used() == appfs.APPFS_USE_DATA and page.get_name() == name:
            index, first = start, True
            while first or index != 0:
                first = False
                nxt = meta.pageInfo[index].get_next_page()
                meta.set_page(index, appfs.AppFSPageInfo())  # all 0xFF = free
                index = nxt
            fs.set_metadata(meta)
            return True
    return False


def esptool(*args, check=True, after="hard-reset"):
    return subprocess.run([ESPTOOL, "--chip", "esp32p4", "-p", PORT, "-b", "921600", "--after", after, *args],
                          check=check, capture_output=not check)


def read_partition(tmp):
    """The current AppFS image: the cache if the badge confirms it (MD5 on chip), else read it."""
    if CACHE.exists() and CACHE.stat().st_size == APPFS_SIZE:
        print("Checking cached AppFS copy against the badge...")
        r = esptool("verify-flash", hex(APPFS_OFFSET), str(CACHE), check=False, after="no-reset")
        if r.returncode == 0:
            return CACHE.read_bytes()
        print("cache is out of date")
    img = pathlib.Path(tmp) / "appfs.bin"
    print("Reading AppFS partition from badge (8 MB, takes a while)...")
    esptool("read-flash", hex(APPFS_OFFSET), hex(APPFS_SIZE), str(img), after="no-reset")
    return img.read_bytes()


def changed_regions(old, new):
    """(offset, bytes) for each run of 4 KB sectors that differ."""
    regions, start = [], None
    for off in range(0, len(new) + SECTOR, SECTOR):
        differs = off < len(new) and old[off:off + SECTOR] != new[off:off + SECTOR]
        if differs and start is None:
            start = off
        elif not differs and start is not None:
            regions.append((start, new[start:off]))
            start = None
    return regions


def main(entries):
    t0 = time.time()
    with tempfile.TemporaryDirectory() as tmp:
        old = read_partition(tmp)
        fs = appfs.AppFS(old)
        for entry in entries:
            if entry.startswith("-"):
                print(("removed " if delete_file(fs, entry[1:]) else "not installed: ") + entry[1:])
                continue
            slug, rest = entry.split("=", 1)
            binary, _, title = rest.partition(":")
            data = pathlib.Path(binary).read_bytes()
            if delete_file(fs, slug):
                print(f"replacing existing {slug}")
            fs.create_file(slug, title or slug, 1, data)
            print(f"added {slug} ({len(data) // 1024} KB)")
        meta = fs.get_metadata()
        print("AppFS:", meta.get_free() // 1024, "KB free of", meta.get_size() // 1024, "KB")
        new = bytes(fs.get_data())
        regions = changed_regions(old, new)
        args = []
        for i, (off, chunk) in enumerate(regions):
            f = pathlib.Path(tmp) / f"part{i}.bin"
            f.write_bytes(chunk)
            args += [hex(APPFS_OFFSET + off), str(f)]
        total = sum(len(c) for _, c in regions)
        if args:
            print(f"Writing {total // 1024} KB in {len(regions)} region(s) to badge...")
            esptool("write-flash", *args)
        else:
            print("Nothing changed; restarting badge.")
            esptool("chip-id")
        CACHE.write_bytes(new)
    print(f"Done in {time.time() - t0:.0f} s.")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    main(sys.argv[1:])
