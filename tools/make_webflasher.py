#!/usr/bin/env python3
"""Collect the current builds into docs/firmware/ for the web flasher (GitHub Pages).

Usage: tools/make_webflasher.py                    everything below
       tools/make_webflasher.py --only <slug> ...  only these apps; the launcher and the other apps stay as published

Takes the builds from:
  tanmatsu-launcher/build/why2025        (make build DEVICE=why2025 FAT=1)
  c6-hosted/fork/slave/build-idf61-thread (ESP-Hosted slave for the C6, IDF 6.1, sdkconfig.why2025-idf61)
  tools/c6-uart-bridge/build             (P4 program that lets the host flash the C6)
  APPS below                             (each app's build/why2025/application.bin)
  tools/external_apps.json               (apps published in their author's own repository)
and writes the binaries, an empty AppFS image and the internal FAT image (/int) with the launcher's
files for the first install, each app on its own for "Apps", the ScummVM engines of this build, and
manifest.json.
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
# The apps that the web flasher offers under "Apps" (one by one into AppFS). The first install writes none of them.
APPS = [  # (slug, title, binary, metadata folder)
    ("com.github.sebastius.sshterm", "SSH Terminal", "apps/why-sshterm/build/why2025/application.bin",
     "apps/why-sshterm/metadata"),
    ("com.github.sebastius.comicchat", "Comic Chat", "apps/why-comicchat/build/why2025/application.bin",
     "apps/why-comicchat/metadata"),
    ("com.github.sebastius.fahrplan", "40C3 Fahrplan", "apps/why-fahrplan/build/why2025/application.bin",
     "apps/why-fahrplan/metadata"),
    ("com.github.sebastius.weather", "Weather station", "apps/why-weather/build/why2025/application.bin",
     "apps/why-weather/metadata"),
    ("com.github.sebastius.badgeflasher", "Badge Flasher", "apps/why-badgeflasher/build/why2025/application.bin",
     "apps/why-badgeflasher/metadata"),
    ("com.github.sebastius.fetch", "SD Fetch", "apps/why-fetch/build/why2025/application.bin",
     "apps/why-fetch/metadata"),
    ("com.github.sebastius.teletekst", "Teletekst", "apps/why-teletekst/build/why2025/application.bin",
     "apps/why-teletekst/metadata"),
    ("com.github.sebastius.modplayer", "MOD Player", "apps/why-modplayer/build/why2025/application.bin",
     "apps/why-modplayer/metadata"),
    ("com.github.sebastius.mediaccc", "media.ccc.de", "apps/why-mediaccc/build/why2025/application.bin",
     "apps/why-mediaccc/metadata"),
    ("com.github.sebastius.immich", "Immich", "apps/why-immich/build/why2025/application.bin",
     "apps/why-immich/metadata"),
    ("com.github.sebastius.mmbasic", "MMBasic", "apps/why-mmbasic/build/why2025/application.bin",
     "apps/why-mmbasic/metadata"),
    ("com.github.sebastius.pc", "DOS", "apps/why-pc/build/why2025/application.bin", "apps/why-pc/metadata"),
    ("com.github.sebastius.logbook", "Logbook", "apps/why-logbook/build/why2025/application.bin",
     "apps/why-logbook/metadata"),
    ("com.github.sebastius.pcap", "Wi-Fi pcap", "apps/why-pcap/build/why2025/application.bin",
     "apps/why-pcap/metadata"),
    ("com.github.sebastius.sdr", "SDR", "apps/why-sdr/build/why2025/application.bin", "apps/why-sdr/metadata"),
    ("com.github.sebastius.matter", "Matter light", "apps/why-matter/build/why2025/application.bin", "apps/why-matter/metadata"),
    ("com.github.sebastius.tiberiandawn", "Tiberian Dawn", "apps/tanmatsu-tiberiandawn/build/why2025-release/application.bin",
     "apps/tanmatsu-tiberiandawn/metadata"),
    ("com.github.sebastius.settlers2", "The Settlers II", "apps/tanmatsu-settlers2/build/why2025-release/application.bin",
     "apps/tanmatsu-settlers2/metadata"),
    ("com.github.sebastius.omf", "One Must Fall 2097", "apps/why-omf/build/why2025/application.bin",
     "apps/why-omf/metadata"),
    ("com.github.sebastius.xwing", "X-Wing (OpenXW)", "apps/why-xwing/build/why2025/application.bin",
     "apps/why-xwing/metadata"),
    ("com.annejan.supaplex", "Supaplex", "apps/tanmatsu-supaplex/build/why2025/application.bin",
     "apps/tanmatsu-supaplex/metadata"),
    # AnneJan's game ports (apps/tanmatsu-*, clones that are not part of this repository)
    ("com.annejan.quake", "Quake", "apps/tanmatsu-quake/build/why2025-release/application.bin", "apps/tanmatsu-quake/metadata"),
    ("com.annejan.descent", "Descent", "apps/tanmatsu-descent/build/why2025-release/application.bin", "apps/tanmatsu-descent/metadata"),
    ("com.annejan.redalert", "Red Alert", "apps/tanmatsu-redalert/build/why2025-release/application.bin", "apps/tanmatsu-redalert/metadata"),
    ("com.annejan.scummvm", "ScummVM", "apps/tanmatsu-scummvm/build/why2025-release/application.bin", "apps/tanmatsu-scummvm/metadata"),
    ("com.annejan.frotz", "Frotz", "apps/tanmatsu-frotz/build/why2025-release/application.bin", "apps/tanmatsu-frotz/metadata"),
    ("com.annejan.snes", "Super Nintendo", "apps/tanmatsu-snes/build/why2025-release/application.bin", "apps/tanmatsu-snes/metadata"),
    ("com.annejan.duke3d", "Duke Nukem 3D", "apps/tanmatsu-duke3d/build/why2025-release/application.bin", "apps/tanmatsu-duke3d/metadata"),
    ("com.annejan.shadowwarrior", "Shadow Warrior", "apps/tanmatsu-shadowwarrior/build/why2025-release/application.bin", "apps/tanmatsu-shadowwarrior/metadata"),
    ("com.annejan.openlara", "Tomb Raider (OpenLara)", "apps/tanmatsu-lara/build/why2025/application.bin", "apps/tanmatsu-lara/metadata"),
    ("com.annejan.systemshock", "System Shock", "apps/tanmatsu-shockolate/build/why2025-release/application.bin", "apps/tanmatsu-shockolate/metadata"),
    ("com.annejan.amiga", "Amiga", "apps/tanmatsu-amiga/build/why2025-release/application.bin", "apps/tanmatsu-amiga/metadata"),
    ("com.annejan.devilutionx", "Diablo (DevilutionX)", "apps/tanmatsu-devilutionx/build/why2025-release/application.bin", "apps/tanmatsu-devilutionx/metadata"),
    ("com.annejan.fallout-ce", "Fallout", "apps/tanmatsu-fallout/build/why2025-release/application.bin", "apps/tanmatsu-fallout/metadata"),
    ("com.annejan.openxcom", "X-COM (OpenXcom)", "apps/tanmatsu-xcom/build/why2025-release/application.bin", "apps/tanmatsu-xcom/metadata"),
    ("com.annejan.keen", "Commander Keen", "apps/tanmatsu-keen/build/why2025-release/application.bin", "apps/tanmatsu-keen/metadata"),
    ("com.annejan.dethrace", "Carmageddon", "apps/tanmatsu-dethrace/build/why2025-release/application.bin", "apps/tanmatsu-dethrace/metadata"),
    ("com.annejan.tic80", "TIC-80", "apps/tanmatsu-tic80/src/system/tanmatsu/project/build/why2025/tic80.bin",
     "apps/tanmatsu-tic80/src/system/tanmatsu/appfs"),
    ("team.badge.nofrendo", "Nofrendo (NES)", "apps/tanmatsu-nofrendo/build/why2025/nofrendo.bin", "apps/tanmatsu-nofrendo/metadata"),
    ("at.cavac.ayb", "All Your Base", "apps/tanmatsu-ayb/build/why2025/application.bin", "apps/tanmatsu-ayb/metadata"),
    ("com.github.siviqt.tanradio", "TanRadio", "apps/TanRadio/build/why2025/application.bin", "apps/TanRadio/metadata"),
    ("at.cavac.tadoom", "TaDOOM", "apps/tanmatsu-tadoom/build/why2025/tanmatsu-tadoom.bin", "apps/tanmatsu-tadoom/metadata"),
    ("com.github.siviqt.chronos", "CHRONOS", "apps/Chronos/build/why2025/chronos.bin", "apps/Chronos/metadata"),
    ("com.github.psychic-nl.tanmatsu-serial-terminal", "Serial terminal", "apps/tanmatsu-serial-terminal/source/build/why2025/application.bin", "apps/tanmatsu-serial-terminal/source/metadata"),
    ("com.annejan.atari5200", "Atari 5200", "apps/tanmatsu-atari5200/build/why2025-release/application.bin", "apps/tanmatsu-atari5200/metadata"),
    ("com.annejan.atari7800", "Atari 7800", "apps/tanmatsu-atari7800/build/why2025-release/application.bin", "apps/tanmatsu-atari7800/metadata"),
    ("com.annejan.wipeout", "wipEout", "apps/tanmatsu-wipeout-rewrite/build/why2025-release/application.bin", "apps/tanmatsu-wipeout-rewrite/metadata"),
    ("com.annejan.prehistorik2", "Prehistorik 2", "apps/tanmatsu-prehistorik2/build/why2025-release/application.bin", "apps/tanmatsu-prehistorik2/metadata"),
    ("com.annejan.hocus", "Hocus Pocus", "apps/tanmatsu-hocus/build/why2025-release/application.bin", "apps/tanmatsu-hocus/metadata"),
    ("com.annejan.atari8", "Atari 8-bit", "apps/tanmatsu-atari8/build/why2025-release/application.bin", "apps/tanmatsu-atari8/metadata"),
    ("com.annejan.flashback", "Flashback", "apps/tanmatsu-flashback/build/why2025-release/application.bin", "apps/tanmatsu-flashback/metadata"),
    ("com.annejan.moo", "Master of Orion", "apps/tanmatsu-moo/build/why2025-release/application.bin", "apps/tanmatsu-moo/metadata"),
    ("com.annejan.uqm", "The Ur-Quan Masters", "apps/tanmatsu-sc2/build/why2025-release/application.bin", "apps/tanmatsu-sc2/metadata"),
    ("com.annejan.titus", "Titus the Fox", "apps/tanmatsu-titus/build/why2025-release/application.bin", "apps/tanmatsu-titus/metadata"),
    ("com.annejan.tyrian", "Tyrian 2000", "apps/tanmatsu-tyrian/build/why2025-release/application.bin", "apps/tanmatsu-tyrian/metadata"),
    ("com.annejan.fodder", "Cannon Fodder", "apps/tanmatsu-fodder/build/why2025-release/application.bin", "apps/tanmatsu-fodder/metadata"),
    ("com.annejan.julius", "Caesar III", "apps/tanmatsu-julius/build/why2025-release/application.bin", "apps/tanmatsu-julius/metadata"),
    ("com.annejan.duke2", "Duke Nukem II", "apps/tanmatsu-duke2/build/why2025-release/application.bin", "apps/tanmatsu-duke2/metadata"),
    ("com.annejan.blakestone", "Blake Stone", "apps/tanmatsu-blakestone/build/why2025-release/application.bin", "apps/tanmatsu-blakestone/metadata"),
    ("com.annejan.lynx", "Atari Lynx", "apps/tanmatsu-lynx/build/why2025-release/application.bin", "apps/tanmatsu-lynx/metadata"),
    ("com.annejan.pop", "Prince of Persia", "apps/tanmatsu-pop/build/why2025-release/application.bin", "apps/tanmatsu-pop/metadata"),
    ("com.annejan.wc1", "Wing Commander", "apps/tanmatsu-wc1/build/why2025-release/application.bin", "apps/tanmatsu-wc1/metadata"),
    ("com.annejan.atarist", "Atari ST", "apps/tanmatsu-atarist/build/why2025-release/application.bin", "apps/tanmatsu-atarist/metadata"),
    ("com.annejan.ultima7", "Ultima VII", "apps/tanmatsu-ultima7/build/why2025-release/application.bin", "apps/tanmatsu-ultima7/metadata"),
    ("com.annejan.darkforces", "Dark Forces", "apps/tanmatsu-darkforces/build/why2025-release/application.bin", "apps/tanmatsu-darkforces/metadata"),
    ("com.annejan.dune2000", "Dune 2000", "apps/tanmatsu-dune2000/build/why2025-release/application.bin", "apps/tanmatsu-dune2000/metadata"),
    ("com.annejan.blood", "Blood", "apps/tanmatsu-blood/build/why2025/application.bin", "apps/tanmatsu-blood/metadata"),
    ("com.annejan.quake3", "Quake III Arena", "apps/tanmatsu-quake3/build/why2025-release/application.bin", "apps/tanmatsu-quake3/metadata"),
    ("com.annejan.quake2", "Quake II", "apps/tanmatsu-quake2/build/why2025-release/application.bin", "apps/tanmatsu-quake2/metadata"),
    ("com.annejan.openttd", "OpenTTD", "apps/tanmatsu-openttd/build/why2025-release/application.bin", "apps/tanmatsu-openttd/metadata"),
    ("com.annejan.masagin", "Masagin", "apps/tanmatsu-masagin/build/why2025/application.bin", "apps/tanmatsu-masagin/metadata"),
    ("com.annejan.doom", "Doom", "apps/tanmatsu-doom/build/why2025-release/application.bin", "apps/tanmatsu-doom/metadata"),
    ("com.annejan.descent2", "Descent II", "apps/tanmatsu-descent2/build/why2025-release/application.bin", "apps/tanmatsu-descent2/metadata"),
    ("com.annejan.opendune", "OpenDUNE", "apps/tanmatsu-OpenDUNE/build/why2025-release/application.bin", "apps/tanmatsu-OpenDUNE/metadata"),
    ("com.annejan.rct", "RollerCoaster Tycoon 2", "apps/tanmatsu-rct/build/why2025-release/application.bin", "apps/tanmatsu-rct/metadata"),
    ("com.annejan.jediknight", "Jedi Knight - Dark Forces II", "apps/tanmatsu-jediknight/build/why2025-release/application.bin", "apps/tanmatsu-jediknight/metadata"),
    ("com.annejan.pinball", "Pinball Fantasies - Dreams - Illusions - Epic", "apps/tanmatsu-pinball/build/why2025-release/application.bin", "apps/tanmatsu-pinball/metadata"),
    ("com.annejan.ink", "Ink", "apps/tanmatsu-ink/build/why2025-release/application.bin", "apps/tanmatsu-ink/metadata"),
    ("com.annejan.freesynd", "Syndicate", "apps/tanmatsu-syndicate/build/why2025/application.bin", "apps/tanmatsu-syndicate/metadata"),
    ("com.annejan.abuse", "Abuse", "apps/tanmatsu-abuse/build/why2025/application.bin", "apps/tanmatsu-abuse/metadata"),
    ("com.annejan.lba2", "Little Big Adventure 2", "apps/tanmatsu-lba2/build/why2025/application.bin", "apps/tanmatsu-lba2/metadata"),
    ("com.annejan.jazz2", "Jazz Jackrabbit 2", "apps/tanmatsu-jazz2/build/why2025/application.bin", "apps/tanmatsu-jazz2/metadata"),
    ("at.cavac.zoetrope", "Zotoropu", "apps/tanmatsu-videoplayer/build/why2025/application.bin", "apps/tanmatsu-videoplayer/metadata"),
    ("com.annejan.heartofdarkness", "Heart of Darkness", "apps/tanmatsu-heartofdarkness/build/why2025/application.bin", "apps/tanmatsu-heartofdarkness/metadata"),
    ("com.github.siviqt.gadget", "Gadget", "apps/Gadget/build/why2025/gadget.bin", "apps/Gadget/metadata"),
    ("com.annejan.glest", "Glest", "apps/tanmatsu-glest/build/why2025-release/application.bin", "apps/tanmatsu-glest/metadata"),
]

# Apps built and published in their author's own repository: tools/external_apps.json, fetched and checked
# against their pinned hashes into build/external/ (tools/external_apps.py)
sys.path.insert(0, str(ROOT / "tools"))
import external_apps  # noqa: E402

EXTERNAL = external_apps.entries()
APPS += [(e["slug"], e["title"], f"{external_apps.folder(e)}/{external_apps.binary(e)}",
          f"{external_apps.folder(e)}/metadata") for e in EXTERNAL]

# (group, name in docs/firmware/<group>/, source, flash address)
PARTS = [
    ("p4", "bootloader.bin", "tanmatsu-launcher/build/why2025/bootloader/bootloader.bin", 0x2000),
    ("p4", "partition-table.bin", "tanmatsu-launcher/build/why2025/partition_table/partition-table.bin", 0x8000),
    ("p4", "ota_data_initial.bin", "tanmatsu-launcher/build/why2025/ota_data_initial.bin", 0x1D000),
    ("p4", "launcher.bin", "tanmatsu-launcher/build/why2025/launcher.bin", 0x20000),
    ("p4", "appfs.bin", None, 0x420000),  # generated below
    ("p4", "locfd.bin", None, 0xC20000),  # generated below
    ("c6", "bootloader.bin", "c6-hosted/fork/slave/build-idf61-thread/bootloader/bootloader.bin", 0x0),
    ("c6", "partition-table.bin", "c6-hosted/fork/slave/build-idf61-thread/partition_table/partition-table.bin", 0x8000),
    ("c6", "ota_data_initial.bin", "c6-hosted/fork/slave/build-idf61-thread/ota_data_initial.bin", 0xD000),
    ("c6", "network_adapter.bin", "c6-hosted/fork/slave/build-idf61-thread/network_adapter.bin", 0x10000),
    # ESPARGOS esp-sdr (GPLv3) in the C6's ota_1, started once by the SDR app: tools/c6-sdr
    ("c6", "esp_sdr.bin", "tools/c6-sdr/build/esp-sdr/build-c6/esp_sdr.bin", 0x1F0000),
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


# Groups in the web flasher's app list.
CATEGORIES = {
    "com.github.sebastius.sshterm": "Internet", "com.github.sebastius.comicchat": "Internet",
    "com.github.sebastius.fahrplan": "Events", "com.github.sebastius.weather": "Tools",
    "com.github.sebastius.badgeflasher": "Tools", "com.github.sebastius.fetch": "Tools",
    "com.github.sebastius.teletekst": "Internet", "com.github.sebastius.modplayer": "Media",
    "com.github.sebastius.mediaccc": "Media", "com.github.sebastius.immich": "Media",
    "com.github.sebastius.mmbasic": "Programming", "com.annejan.tic80": "Programming",
    "com.annejan.snes": "Emulators", "com.annejan.amiga": "Emulators", "com.annejan.scummvm": "Emulators",
    "com.annejan.frotz": "Emulators", "com.github.sebastius.pc": "Emulators",
    "com.github.sebastius.tiberiandawn": "Games", "com.github.sebastius.settlers2": "Games", "com.github.sebastius.omf": "Games",
    "com.github.sebastius.xwing": "Games", "com.github.sebastius.sdr": "Tools", "com.github.sebastius.matter": "Tools",
}
CATEGORIES.update({e["slug"]: e["category"] for e in EXTERNAL if e.get("category")})
CATEGORY_ORDER = ["Games", "Emulators", "Programming", "Media", "Internet", "Events", "Tools"]

# Extra files from this site that an app wants on the SD card: (zip in docs/firmware, unpacked into this folder)
SD_EXTRAS = {"com.annejan.scummvm": [("scummvm/engines-why2025.zip", "scummvm/engines/")],
             "com.github.sebastius.xwing": [("xwing/resources.zip", "xwing/resources/")]}
# Those of SD_EXTRAS that an app's build makes: zip in docs/firmware -> source
EXTRA_FILES = {"xwing/resources.zip": "apps/why-xwing/build/why2025/resources.zip"}  # its sd_resources.py


def load_park():
    spec = importlib.util.spec_from_file_location("park", ROOT / "tools/park_apps_why2025.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def load_gamedata():
    """The game data packages of tools/make_gamedata.py (on a GitHub release), by app."""
    path = ROOT / "gamedata/out/gamedata.json"
    if not path.exists():
        print("WARNING: no gamedata/out/gamedata.json (tools/make_gamedata.py): no game data offered", file=sys.stderr)
        return {}
    by_app = {}
    for p in json.loads(path.read_text()):
        by_app.setdefault(p["app"], []).append({k: p[k] for k in ("id", "title", "licence", "folder", "url",
                                                                  "file", "size", "unpacked", "files",
                                                                  "required") if k in p})
    return by_app


def sd_files(park, slug):
    """/sd/apps/<slug>/ as the launcher wants it (metadata.json, icons), next to the binary: written to
    docs/firmware/sd/<slug>/. Returns (the files, the binary's name there) or None."""
    if slug not in park.APPS:
        return None
    folder, binary, extra = park.APPS[slug]
    with tempfile.TemporaryDirectory() as tmp:
        names = park.stage(slug, folder, binary, extra, pathlib.Path(tmp))
        meta = json.loads((pathlib.Path(tmp) / "metadata.json").read_text())
        exe = meta["application"][0]["executable"]
        dst = OUT / "sd" / slug
        dst.mkdir(parents=True, exist_ok=True)
        files = []
        for n in names:
            if n != exe:
                shutil.copy(pathlib.Path(tmp) / n, dst / n)
                files.append(n)
    return {"files": files, "exe": exe}


def collect_apps(only=None):
    """Each app on its own for "Apps" (docs/js/appfs.js): its manifest entry; the files go to docs/firmware/sd/."""
    park, gamedata = load_park(), load_gamedata()
    external_apps.fetch_all()
    apps = []
    for slug, title, path, meta_dir in APPS:
        if only and slug not in only:
            continue
        if not (ROOT / path).exists():
            print(f"WARNING: {path} is missing, {title} is left out", file=sys.stderr)
            continue
        data = (ROOT / path).read_bytes()
        meta = json.loads((ROOT / meta_dir / "metadata.json").read_text())
        entries = meta["application"]
        app = next((e for e in entries if "why2025" in [t.lower() for t in e.get("targets", [])]), entries[0])
        version = app.get("revision", 1)
        sd = sd_files(park, slug)
        # The binary sits in the app's SD folder (docs/firmware/sd/<slug>/), which is also the data of the
        # repository below: one copy serves the flasher, the SD install and the launcher's repository client.
        rel = f"sd/{slug}/{sd['exe']}" if sd else f"apps/{slug}.bin"
        dst = OUT / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
        entry = {"slug": slug, "title": title, "version": meta.get("version", ""), "revision": version,
                 "description": meta.get("description", ""), "file": rel, "size": len(data),
                 "md5": hashlib.md5(data).hexdigest(),
                 "category": CATEGORIES.get(slug, "Games" if slug.startswith("com.annejan.") else "Tools")}
        if sd:
            sd["extras"] = [{"file": f, "folder": d} for f, d in SD_EXTRAS.get(slug, [])]
            for x in sd["extras"]:
                if x["file"] in EXTRA_FILES:
                    (OUT / x["file"]).parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy(ROOT / EXTRA_FILES[x["file"]], OUT / x["file"])
            entry["sd"] = sd
        if gamedata.get(slug):
            entry["data"] = gamedata[slug]
        apps.append(entry)
    return apps


def appfs_image():
    """An empty AppFS: the first install writes no apps."""
    data = bytes(load_appfs().AppFS(APPFS_SIZE).get_data())
    # Only up to the last used 4 KB: the rest is free (0xFF) in the metadata anyway.
    end = len(data.rstrip(b"\xff"))
    end = (end + 4095) // 4096 * 4096
    return data[:end]


# The launcher's repository client (main/repository_client.c) as static files on GitHub Pages. The WHY2025
# launcher's default server is SITE, base URI REPO_URI. Pages ignores the query strings the client adds, so
# /projects?category=... answers every project and the launcher filters by category itself.
SITE = "https://sebastius.github.io"
PAGES_ROOT = "/why2025-tanmatsu/firmware"
REPO_URI = PAGES_ROOT + "/repo/v1"


def repository(apps):
    v1 = OUT / "repo" / "v1"
    (v1 / "projects").mkdir(parents=True, exist_ok=True)
    (v1 / "information").write_text(json.dumps({"data_path": PAGES_ROOT + "/sd",
                                                 "version": int(datetime.datetime.now().timestamp())}))
    cats = [c for c in CATEGORY_ORDER if any(a["category"] == c for a in apps)]
    (v1 / "categories").write_text(json.dumps([c.lower() for c in cats]))
    listing = []
    for a in apps:
        if "sd" not in a:
            continue
        meta = json.loads((OUT / "sd" / a["slug"] / "metadata.json").read_text())
        meta["categories"] = [a["category"].lower()]
        data = []
        for x in a["sd"].get("extras", []):  # files from this site, e.g. ScummVM's engines
            size = (OUT / x["file"]).stat().st_size
            data.append({"id": pathlib.Path(x["file"]).stem, "title": "Engines for this badge (needed)" if "scummvm" in x["file"] else "Needed: " + pathlib.Path(x["file"]).name,
                         "url": SITE + PAGES_ROOT + "/" + x["file"], "size": size, "unpack_to": x["folder"],
                         "required": True})
        for d in a.get("data", []):
            data.append({"id": d["id"], "title": d["title"], "url": d["url"], "size": d["size"], "unpack_to": "",
                         "folder": d["folder"], "licence": d["licence"], **({"required": True} if d.get("required") else {})})
        if data:
            meta["gamedata"] = data  # read by the WHY2025 launcher's project page; other clients ignore it
        (v1 / "projects" / a["slug"]).write_text(json.dumps(meta))
        listing.append({"slug": a["slug"], "project": meta})
    # /projects?... is answered by GitHub Pages' redirect to projects/ and its index.html
    (v1 / "projects" / "index.html").write_text(json.dumps(listing))
    print("wrote", v1, len(listing), "projects")


def fat_image():
    """The /int FAT image: the launcher's own files (no apps: they go in later, under "Apps")."""
    with tempfile.TemporaryDirectory() as tmp:
        base = pathlib.Path(tmp) / "fat"
        shutil.copytree(ROOT / "tanmatsu-launcher/fat/why2025", base)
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


def update_apps(slugs):
    """Publish only these apps: replace or add their entries in the published manifest and repository."""
    known = [a[0] for a in APPS]
    for s in slugs:
        if s not in known:
            raise SystemExit(f"unknown app: {s}")
    manifest = json.loads((OUT / "manifest.json").read_text())
    new = {a["slug"]: a for a in collect_apps(slugs)}
    if set(new) != set(slugs):
        raise SystemExit("not every app has a build: nothing changed in the manifest")
    apps = {a["slug"]: a for a in manifest["apps"]} | new
    manifest["apps"] = sorted(apps.values(), key=lambda a: known.index(a["slug"]))
    manifest["date"] = datetime.date.today().isoformat()
    repository(manifest["apps"])
    (OUT / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print("updated", ", ".join(slugs))


def main():
    if sys.argv[1:2] == ["--only"] and sys.argv[2:]:
        return update_apps(sys.argv[2:])
    if sys.argv[1:]:
        raise SystemExit(__doc__)
    if OUT.exists():
        shutil.rmtree(OUT)
    manifest = {
        "date": datetime.date.today().isoformat(),
        "launcher": git_rev("tanmatsu-launcher"),
        "repo": git_rev("."),
        "parts": {},
        "appfs": {"address": 0x420000, "size": APPFS_SIZE},
        "apps": [],
        "categories": CATEGORY_ORDER,
    }
    for group, name, src, addr in PARTS:
        dst = OUT / group / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        if src is None and name == "appfs.bin":
            data, manifest["apps"] = appfs_image(), collect_apps()
        elif src is None:
            data = fat_image()
        else:
            data = (ROOT / src).read_bytes()
        dst.write_bytes(data)
        manifest["parts"].setdefault(group, []).append({
            "file": f"{group}/{name}", "address": addr, "size": len(data), "md5": hashlib.md5(data).hexdigest()})
        print(f"{group}/{name:24} 0x{addr:07x} {len(data) // 1024:6} KB")
    # ScummVM's engines belong to one build of the app (the plugin holds the SHA-256 of its ELF): this build's
    plugins = sorted((ROOT / "apps/tanmatsu-scummvm/build/why2025-release/plugins").glob("*.plg"))
    if plugins:
        import zipfile
        dst = OUT / "scummvm" / "engines-why2025.zip"
        dst.parent.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED) as z:
            for f in plugins:
                z.write(f, f.name)
        print("wrote", dst, len(plugins), "engines")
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
    repository(manifest["apps"])
    print("wrote", dst, version)
    (OUT / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print("wrote", OUT / "manifest.json")


if __name__ == "__main__":
    main()
