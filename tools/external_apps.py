#!/usr/bin/env python3
"""Apps that are built and published in their author's own repository, offered by our web flasher and the badge's
app store without their sources or builds in this repository.

tools/external_apps.json names each app's published folder (metadata.json, its icons, its licence and the binary
named in metadata.json) and pins every file with its SHA-256. tools/make_webflasher.py and
tools/park_apps_why2025.py fetch them into build/external/<slug>/ (not committed) and refuse a file whose hash
differs, so a new upload by the author changes nothing here until someone pins it.

Usage: external_apps.py pin <slug>    download the app's folder as it is now, check it and write its hashes
                                      (and version) into external_apps.json; review the diff before committing
       external_apps.py fetch         fetch and check every pinned app (the publishing scripts do this too)
"""
import hashlib
import json
import os
import pathlib
import sys
import urllib.error
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[1]
LIST = pathlib.Path(os.environ.get("EXTERNAL_APPS", ROOT / "tools/external_apps.json"))
CACHE = ROOT / "build/external"
MAX_APP = 8 * 1024 * 1024  # AppFS
ESP32P4_CHIP_ID = 18


def entries():
    return json.loads(LIST.read_text()) if LIST.exists() else []


def folder(e):
    """Where the app is fetched to, relative to ROOT: <folder>/metadata/ and the binary next to it."""
    return f"build/external/{e['slug']}"


def binary(e):
    return e.get("executable", "application.bin")


def _get(url):
    req = urllib.request.Request(url, headers={"User-Agent": "why2025-tanmatsu-publisher"})
    with urllib.request.urlopen(req, timeout=60) as r:
        return r.read()


def _files(meta):
    """The files of a published folder that the app needs: metadata.json, icons, licence and the binary."""
    app = next((a for a in meta["application"] if "why2025" in [t.lower() for t in a.get("targets", [])]), None)
    if app is None:
        raise ValueError("metadata.json has no application for the why2025 target")
    if app.get("type", "appfs") != "appfs" or not app.get("executable"):
        raise ValueError("the why2025 application is not an AppFS binary")
    names = ["metadata.json", *meta.get("icon", {}).values()]
    if meta.get("license_file"):
        names.append(meta["license_file"])
    names.append(app["executable"])
    for n in names:
        if "/" in n or "\\" in n or n.startswith("."):
            raise ValueError(f"unexpected file name in metadata.json: {n!r}")
    return names, app["executable"]


def _check_binary(data):
    """An ESP-IDF application image for the ESP32-P4 that fits in AppFS."""
    if len(data) > MAX_APP:
        raise ValueError(f"binary is {len(data)} bytes, more than AppFS holds")
    if len(data) < 24 or data[0] != 0xE9:
        raise ValueError("binary is not an ESP application image")
    chip = int.from_bytes(data[12:14], "little")
    if chip != ESP32P4_CHIP_ID:
        raise ValueError(f"binary is for chip id {chip}, not the ESP32-P4 ({ESP32P4_CHIP_ID})")


def _store(e, files):
    out = CACHE / e["slug"]
    (out / "metadata").mkdir(parents=True, exist_ok=True)
    exe = binary(e)
    for name, data in files.items():
        (out / (name if name == exe else f"metadata/{name}")).write_bytes(data)


def park_entry(e):
    """The app as tools/park_apps_why2025.py lists its own: (folder, binary, extra files)."""
    return folder(e), binary(e), [f"metadata/{e['license_file']}"] if e.get("license_file") else []


def fetch(e):
    """Fetch one pinned app into build/external/<slug>/; True when every file is there and matches its pin."""
    pins = e.get("sha256") or {}
    if not pins:
        print(f"WARNING: {e['slug']} is not pinned yet (tools/external_apps.py pin {e['slug']}): left out",
              file=sys.stderr)
        return False
    out, exe = CACHE / e["slug"], binary(e)
    files = {}
    for name, want in pins.items():
        local = out / (name if name == exe else f"metadata/{name}")
        data = local.read_bytes() if local.exists() else None
        if data is None or hashlib.sha256(data).hexdigest() != want:
            try:
                data = _get(e["source"] + name)
            except Exception as err:
                print(f"WARNING: {e['slug']}: {name} could not be fetched ({err}): left out", file=sys.stderr)
                return False
        if hashlib.sha256(data).hexdigest() != want:
            print(f"WARNING: {e['slug']}: {name} differs from its pin (a new upload? pin it after a review): "
                  "left out", file=sys.stderr)
            return False
        files[name] = data
    _check_binary(files[exe])
    meta = json.loads(files["metadata.json"])
    meta.setdefault("repository_url", e["repository_url"])
    files["metadata.json"] = (json.dumps(meta, indent=2) + "\n").encode()
    _store(e, files)
    return True


def fetch_all():
    """Fetch every pinned app; returns the slugs that are ready."""
    return [e["slug"] for e in entries() if fetch(e)]


def pin(slug):
    apps = entries()
    e = next((a for a in apps if a["slug"] == slug), None)
    if e is None:
        raise SystemExit(f"{slug} is not in {LIST}")
    try:
        meta = json.loads(_get(e["source"] + "metadata.json"))
        names, exe = _files(meta)
        files = {}
        for n in names:
            url = e["source"] + n
            files[n] = _get(url)
    except urllib.error.HTTPError as err:
        raise SystemExit(f"{err.url if hasattr(err, 'url') else e['source']}: {err.code} {err.reason}; nothing pinned")
    except ValueError as err:
        raise SystemExit(f"{slug}: {err}; nothing pinned")
    _check_binary(files[exe])
    e["executable"] = exe
    e["version"] = meta.get("version", "")
    if meta.get("license_file"):
        e["license_file"] = meta["license_file"]
    e["sha256"] = {n: hashlib.sha256(d).hexdigest() for n, d in files.items()}
    LIST.write_text(json.dumps(apps, indent=2) + "\n")
    print(f"pinned {slug} {e['version']}: {', '.join(f'{n} ({len(d) // 1024} KB)' for n, d in files.items())}")


if __name__ == "__main__":
    if sys.argv[1:2] == ["pin"] and len(sys.argv) == 3:
        pin(sys.argv[2])
    elif sys.argv[1:] == ["fetch"]:
        print("ready:", ", ".join(fetch_all()) or "none")
    else:
        raise SystemExit(__doc__)
