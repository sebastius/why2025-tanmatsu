#!/usr/bin/env python3
"""Park apps on the SD card of a WHY2025 badge: /sd/apps/<slug>/ gets metadata.json, the icons, the binary and the
app's extra files. The launcher lists such an app and copies it into AppFS when it starts; with "Auto-cleanup
AppFS" on (the default) it first removes the least recently used apps that also have their binary on a card or
/int. So AppFS works as a cache and there is room for more apps than fit in it.

Usage: park_apps_why2025.py [slug ...]        (default: every app below that has a build)
Writes only into /sd/apps/<slug>/ of the apps named, over BadgeLink, and for ScummVM the engines of the same build
into /sd/scummvm/engines (others do not load). Does not touch AppFS. Prints the progress after every app.
"""
import json
import pathlib
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
BL = str(ROOT / "tools/badgelink-why.sh")

# slug: (app folder, binary, extra files)
APPS = {
    "com.github.sebastius.sshterm": ("apps/why-sshterm", "build/why2025/application.bin", []),
    "com.github.sebastius.comicchat": ("apps/why-comicchat", "build/why2025/application.bin",
                                       ["build/why2025/art.bin"]),
    "com.github.sebastius.fahrplan": ("apps/why-fahrplan", "build/why2025/application.bin", []),
    "com.github.sebastius.weather": ("apps/why-weather", "build/why2025/application.bin", []),
    "com.github.sebastius.badgeflasher": ("apps/why-badgeflasher", "build/why2025/application.bin", []),
    "com.github.sebastius.fetch": ("apps/why-fetch", "build/why2025/application.bin", []),
    "com.github.sebastius.teletekst": ("apps/why-teletekst", "build/why2025/application.bin", []),
    "com.github.sebastius.modplayer": ("apps/why-modplayer", "build/why2025/application.bin", []),
    "com.github.sebastius.mediaccc": ("apps/why-mediaccc", "build/why2025/application.bin", []),
    "com.github.sebastius.immich": ("apps/why-immich", "build/why2025/application.bin", []),
    "com.github.sebastius.mmbasic": ("apps/why-mmbasic", "build/why2025/application.bin", []),
    "com.github.sebastius.logbook": ("apps/why-logbook", "build/why2025/application.bin", []),
    "com.github.sebastius.pcap": ("apps/why-pcap", "build/why2025/application.bin", []),
    "com.github.sebastius.sdr": ("apps/why-sdr", "build/why2025/application.bin", []),
    "com.github.sebastius.matter": ("apps/why-matter", "build/why2025/application.bin", []),
    "com.github.sebastius.omf": ("apps/why-omf", "build/why2025/application.bin", []),
    "com.github.sebastius.xwing": ("apps/why-xwing", "build/why2025/application.bin", []),
    "com.github.sebastius.themehospital": ("apps/why-th", "build/why2025/application.bin", []),
    "com.annejan.supaplex": ("apps/tanmatsu-supaplex", "build/why2025/application.bin", []),
    "com.annejan.quake": ("apps/tanmatsu-quake", "build/why2025-release/application.bin", []),
    "com.annejan.redalert": ("apps/tanmatsu-redalert", "build/why2025-release/application.bin", []),
    "com.github.sebastius.tiberiandawn": ("apps/tanmatsu-tiberiandawn", "build/why2025-release/application.bin", []),
    "com.github.sebastius.settlers2": ("apps/tanmatsu-settlers2", "build/why2025-release/application.bin", []),
    "com.annejan.descent": ("apps/tanmatsu-descent", "build/why2025-release/application.bin", []),
    "com.annejan.scummvm": ("apps/tanmatsu-scummvm", "build/why2025-release/application.bin", []),
    "com.annejan.frotz": ("apps/tanmatsu-frotz", "build/why2025-release/application.bin", []),
    "com.annejan.snes": ("apps/tanmatsu-snes", "build/why2025-release/application.bin", []),
    "com.annejan.duke3d": ("apps/tanmatsu-duke3d", "build/why2025-release/application.bin", []),
    "com.annejan.shadowwarrior": ("apps/tanmatsu-shadowwarrior", "build/why2025-release/application.bin", []),
    "com.annejan.openlara": ("apps/tanmatsu-lara", "build/why2025/application.bin", []),
    "com.annejan.systemshock": ("apps/tanmatsu-shockolate", "build/why2025-release/application.bin", []),
    "com.annejan.amiga": ("apps/tanmatsu-amiga", "build/why2025-release/application.bin", []),
    "com.annejan.devilutionx": ("apps/tanmatsu-devilutionx", "build/why2025-release/application.bin", []),
    "com.annejan.fallout-ce": ("apps/tanmatsu-fallout", "build/why2025-release/application.bin", []),
    "com.annejan.openxcom": ("apps/tanmatsu-xcom", "build/why2025-release/application.bin", []),
    "com.annejan.keen": ("apps/tanmatsu-keen", "build/why2025-release/application.bin", []),
    "com.annejan.dethrace": ("apps/tanmatsu-dethrace", "build/why2025-release/application.bin", []),
    "com.github.sebastius.pc": ("apps/why-pc", "build/why2025/application.bin", []),
    "com.annejan.tic80": ("apps/tanmatsu-tic80/src/system/tanmatsu", "project/build/why2025/tic80.bin", []),
    "team.badge.nofrendo": ("apps/tanmatsu-nofrendo", "build/why2025/nofrendo.bin", []),
    "at.cavac.ayb": ("apps/tanmatsu-ayb", "build/why2025/application.bin", ["ayb.bin"]),
    "com.github.siviqt.tanradio": ("apps/TanRadio", "build/why2025/application.bin", []),
    "at.cavac.tadoom": ("apps/tanmatsu-tadoom", "build/why2025/tanmatsu-tadoom.bin", ["doom1.wad", "prboom.wad"]),
    "com.github.siviqt.chronos": ("apps/Chronos", "build/why2025/chronos.bin", []),
    "com.github.psychic-nl.tanmatsu-serial-terminal": ("apps/tanmatsu-serial-terminal/source", "build/why2025/application.bin", []),
    "com.annejan.atari5200": ("apps/tanmatsu-atari5200", "build/why2025/application.bin", []),
    "com.annejan.atari7800": ("apps/tanmatsu-atari7800", "build/why2025/application.bin", []),
    "com.annejan.wipeout": ("apps/tanmatsu-wipeout-rewrite", "build/why2025/application.bin", []),
    "com.annejan.prehistorik2": ("apps/tanmatsu-prehistorik2", "build/why2025/application.bin", []),
    "com.annejan.hocus": ("apps/tanmatsu-hocus", "build/why2025/application.bin", []),
    "com.annejan.atari8": ("apps/tanmatsu-atari8", "build/why2025/application.bin", []),
    "com.annejan.flashback": ("apps/tanmatsu-flashback", "build/why2025/application.bin", []),
    "com.annejan.moo": ("apps/tanmatsu-moo", "build/why2025/application.bin", []),
    "com.annejan.uqm": ("apps/tanmatsu-sc2", "build/why2025/application.bin", []),
    "com.annejan.titus": ("apps/tanmatsu-titus", "build/why2025/application.bin", []),
    "com.annejan.tyrian": ("apps/tanmatsu-tyrian", "build/why2025/application.bin", []),
    "com.annejan.fodder": ("apps/tanmatsu-fodder", "build/why2025/application.bin", []),
    "com.annejan.julius": ("apps/tanmatsu-julius", "build/why2025/application.bin", []),
    "com.annejan.duke2": ("apps/tanmatsu-duke2", "build/why2025/application.bin", []),
    "com.annejan.blakestone": ("apps/tanmatsu-blakestone", "build/why2025/application.bin", []),
    "com.annejan.lynx": ("apps/tanmatsu-lynx", "build/why2025/application.bin", []),
    "com.annejan.pop": ("apps/tanmatsu-pop", "build/why2025/application.bin", []),
    "com.annejan.wc1": ("apps/tanmatsu-wc1", "build/why2025/application.bin", []),
    "com.annejan.atarist": ("apps/tanmatsu-atarist", "build/why2025/application.bin", []),
    "com.annejan.ultima7": ("apps/tanmatsu-ultima7", "build/why2025/application.bin", []),
    "com.annejan.darkforces": ("apps/tanmatsu-darkforces", "build/why2025/application.bin", []),
    "com.annejan.dune2000": ("apps/tanmatsu-dune2000", "build/why2025/application.bin", []),
    "com.annejan.blood": ("apps/tanmatsu-blood", "build/why2025/application.bin", []),
    "com.annejan.quake3": ("apps/tanmatsu-quake3", "build/why2025/application.bin", []),
    "com.annejan.quake2": ("apps/tanmatsu-quake2", "build/why2025/application.bin", []),
    "com.annejan.openttd": ("apps/tanmatsu-openttd", "build/why2025/application.bin", []),
    "com.annejan.masagin": ("apps/tanmatsu-masagin", "build/why2025/application.bin", []),
    "com.annejan.doom": ("apps/tanmatsu-doom", "build/why2025/application.bin", []),
    "com.annejan.descent2": ("apps/tanmatsu-descent2", "build/why2025/application.bin", []),
    "com.annejan.opendune": ("apps/tanmatsu-OpenDUNE", "build/why2025/application.bin", []),
    "com.annejan.rct": ("apps/tanmatsu-rct", "build/why2025/application.bin", []),
    "com.annejan.jediknight": ("apps/tanmatsu-jediknight", "build/why2025/application.bin", []),
    "com.annejan.pinball": ("apps/tanmatsu-pinball", "build/why2025/application.bin", []),
    "com.annejan.ink": ("apps/tanmatsu-ink", "build/why2025/application.bin", []),
    "com.annejan.freesynd": ("apps/tanmatsu-syndicate", "build/why2025/application.bin", []),
    "com.annejan.abuse": ("apps/tanmatsu-abuse", "build/why2025/application.bin", []),
    "com.annejan.lba2": ("apps/tanmatsu-lba2", "build/why2025/application.bin", []),
    "com.annejan.jazz2": ("apps/tanmatsu-jazz2", "build/why2025/application.bin", []),
    "at.cavac.zoetrope": ("apps/tanmatsu-videoplayer", "build/why2025/application.bin", []),
    "com.annejan.heartofdarkness": ("apps/tanmatsu-heartofdarkness", "build/why2025/application.bin", []),
    "com.github.siviqt.gadget": ("apps/Gadget", "build/why2025/gadget.bin", []),
    "com.annejan.glest": ("apps/tanmatsu-glest", "build/why2025/application.bin", []),
}


# slug: (folder with files that belong to the build, where they go on the card)
COMPANIONS = {
    "com.annejan.scummvm": ("apps/tanmatsu-scummvm/build/why2025-release/plugins", "/sd/scummvm/engines"),
}

# Apps from their author's own repository (tools/external_apps.py), fetched into build/external/
sys.path.insert(0, str(ROOT / "tools"))
import external_apps  # noqa: E402

APPS.update({e["slug"]: external_apps.park_entry(e) for e in external_apps.entries()})


def badgelink(*args, tries=4):
    for _ in range(tries):
        r = subprocess.run([BL, *args], env={**__import__("os").environ, "BADGELINK_ACTIVE": "1"},
                           capture_output=True, text=True)
        if r.returncode == 0:
            return r.stdout
    raise SystemExit(f"BadgeLink failed: {' '.join(args)}\n{r.stdout}{r.stderr}")


def stage(slug, folder, binary, extra, out):
    """The app's folder as the launcher wants it: one why2025 entry, its executable next to it."""
    meta_dir = ROOT / folder / "metadata"
    if not meta_dir.exists():  # TIC-80 keeps it in appfs/
        meta_dir = ROOT / folder / "appfs"
    meta = json.loads((meta_dir / "metadata.json").read_text())
    entries = meta["application"]
    app = dict(next((e for e in entries if "why2025" in [t.lower() for t in e.get("targets", [])]), entries[0]))
    app["targets"] = ["WHY2025"]
    app["type"] = "appfs"
    for k in ("assets", "external_only"):
        app.pop(k, None)
    exe = app.get("executable") or f"{slug.split('.')[-1]}-why2025.bin"
    app["executable"] = exe
    meta["application"] = [app]
    files = {"metadata.json": json.dumps(meta, indent=2).encode() + b"\n"}
    for icon in meta.get("icon", {}).values():
        files[icon] = (meta_dir / icon).read_bytes()
    files[exe] = (ROOT / folder / binary).read_bytes()
    for f in extra:
        files[pathlib.Path(f).name] = (ROOT / folder / f).read_bytes()
    for name, data in files.items():
        (out / name).write_bytes(data)
    return list(files)


def main(slugs):
    external_apps.fetch_all()
    slugs = slugs or [s for s, (f, b, _) in APPS.items() if (ROOT / f / b).exists()]
    subprocess.run([BL, "fs", "list", "/sd"], capture_output=True)  # switch the badge into BadgeLink mode
    def companions(slug):
        folder, remote = COMPANIONS.get(slug, (None, None))
        return [(p, f"{remote}/{p.name}") for p in sorted((ROOT / folder).glob("*.plg"))] if folder else []

    # The time is nearly all in the binaries, so their sizes give the progress
    todo = {s: (ROOT / APPS[s][0] / APPS[s][1]).stat().st_size + sum(p.stat().st_size for p, _ in companions(s))
            for s in slugs}
    total, done, start = sum(todo.values()), 0, time.time()
    for count, slug in enumerate(slugs, 1):
        folder, binary, extra = APPS[slug]
        remote = f"/sd/apps/{slug}"
        with tempfile.TemporaryDirectory() as tmp:
            names = stage(slug, folder, binary, extra, pathlib.Path(tmp))
            if subprocess.run([BL, "fs", "stat", remote], capture_output=True,
                              env={**__import__("os").environ, "BADGELINK_ACTIVE": "1"}).returncode != 0:
                badgelink("fs", "mkdir", remote)
            for name in names:
                badgelink("fs", "upload", f"{remote}/{name}", str(pathlib.Path(tmp) / name))
            size = sum((pathlib.Path(tmp) / n).stat().st_size for n in names)
        for path, target in companions(slug):
            badgelink("fs", "upload", target, str(path))
        done += todo[slug]
        left = (time.time() - start) * (total - done) / done / 60
        print(f"{slug}: {len(names)} files, {size // 1024} KB in {remote}; "
              f"{count} of {len(slugs)}, {100 * done // total}%, about {left:.0f} min left", flush=True)


if __name__ == "__main__":
    main(sys.argv[1:])
