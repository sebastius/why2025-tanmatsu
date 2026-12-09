#!/usr/bin/env python3
"""Import PNG art into the Comic Chat firmware (src/art_data.cpp).

Layout (relative to the project, or pass --art DIR):

  art/characters/<name>/neutral.png       required (or at least one PNG)
  art/characters/<name>/<emotion>.png      optional
  art/characters/<name>/<gesture>.png      optional (neutral face + gesture)
  art/characters/<name>/<emotion>_<gesture>.png  optional
  art/characters/<name>/_icon.png          optional: small square icon ("Starring" panel)
  art/characters/<name>/meta.txt           optional: "<pose> <face_x> <head_y>" per line
                                           (written by avb2png.py; tail target and
                                           bottom of the head, used for zooming)
  art/characters/<name>/flip               optional empty file: art faces LEFT
  art/backgrounds/*.png                    backgrounds (stored as JPEG)
  art/background.txt                       optional: name of the room's background
  art/self.txt                             optional: character name for yourself

emotions: neutral happy laugh sad angry surprised wink bored
gestures: wave self point shrug armsup

Characters face right (or add 'flip'), on a transparent background (PNG alpha;
--key-white makes near-white transparent). Like Comic Chat, the firmware scales
characters and backgrounds per panel, so they are stored larger than shown:
characters --height px tall (crisp, no new colours), backgrounds at 2x.
Run with --clear to go back to the built-in drawn characters.
"""
import argparse, io, os, sys
from PIL import Image

EMOS = ["neutral", "happy", "laugh", "sad", "angry", "surprised", "wink", "bored"]
GESTS = ["none", "wave", "self", "point", "shrug", "armsup"]
# when an emotion is missing, try these before neutral
EMO_FALLBACK = {"laugh": ["happy"], "wink": ["happy"], "bored": ["sad"], "angry": ["surprised"],
                "surprised": [], "happy": [], "sad": [], "neutral": []}
PW, PH = 156, 224          # panel size on screen
BG_SCALE = 2               # backgrounds are stored at 2x for zooming in
ICON = 20

STUB = """// Placeholder: no imported art. Regenerate with: python3 tools/import_art.py
#include "art.h"
const ArtImage ART_IMAGES[1] = {};
const ArtChar ART_CHARS[1] = {};
const int ART_NCHARS = 0;
const int ART_SELF = -1;
const ArtBackground ART_BGS[1] = {};
const int ART_NBGS = 0;
const int ART_BG_DEFAULT = 0;
"""


def rgb565(r, g, b):
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)


def flat(img):
    return list(img.get_flattened_data() if hasattr(img, "get_flattened_data") else img.getdata())


AURA = 1   # palette index of the white halo (drawn under all parts first)


def encode(img, palimg=None, aura=None):
    """img: RGBA, opaque where alpha >= 128; aura: optional L mask (>= 128 = halo).
    Index 0 = transparent, 1 = aura (white), 2.. = colours. Returns (w, h, palette565, rle).
    palimg: P-mode image whose palette is used as-is (keeps the art crisp)."""
    w, h = img.size
    alpha = img.getchannel("A")
    rgb = Image.new("RGB", img.size, (255, 255, 255))
    rgb.paste(img.convert("RGB"), mask=alpha)
    if palimg is not None:
        q = rgb.quantize(palette=palimg, dither=Image.Dither.NONE)
        ncol = len(palimg.getpalette()) // 3
    else:
        q = rgb.quantize(colors=62, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
        ncol = 62                                # the firmware handles palettes up to 64 entries
    pal = q.getpalette()[: ncol * 3]
    a = flat(alpha)
    au = flat(aura) if aura is not None else [0] * (w * h)
    idx = [v + 2 if a[i] >= 128 else (AURA if au[i] >= 128 else 0) for i, v in enumerate(flat(q))]
    colors = [0, 0xFFFF] + [rgb565(*pal[i * 3:i * 3 + 3]) for i in range(len(pal) // 3)]
    # compact the palette to the colours actually used (0 and AURA stay)
    remap, newpal = {0: 0, AURA: AURA}, [0, 0xFFFF]
    for v in sorted(set(idx) - {0, AURA}):
        remap[v] = len(newpal)
        newpal.append(colors[v])
    rle = bytearray()
    for y in range(h):
        row = idx[y * w:(y + 1) * w]
        x = 0
        while x < w:
            v, n = row[x], 1
            while x + n < w and row[x + n] == v and n < 255:
                n += 1
            rle += bytes((n, remap[v]))
            x += n
    return w, h, newpal, bytes(rle)


def load(path, key_white):
    img = Image.open(path).convert("RGBA")
    if key_white:
        px = img.load()
        for y in range(img.height):
            for x in range(img.width):
                r, g, b, a = px[x, y]
                if r > 245 and g > 245 and b > 245:
                    px[x, y] = (255, 255, 255, 0)
    bbox = img.getchannel("A").getbbox()
    off = (0, 0)
    if bbox:
        img, off = img.crop(bbox), bbox[:2]
    return img, off


def shrink(img, scale, palimg, aura=None):
    """Smooth downscale, then snap back to the source colours (no blur, no halo).
    Returns (RGBA, aura L or None)."""
    size = (max(1, round(img.width * scale)), max(1, round(img.height * scale)))
    alpha = img.getchannel("A").resize(size, Image.LANCZOS).point(lambda v: 255 if v >= 128 else 0)
    rgb = Image.new("RGB", img.size, (255, 255, 255))
    rgb.paste(img.convert("RGB"), mask=img.getchannel("A"))
    out = rgb.resize(size, Image.LANCZOS).quantize(palette=palimg, dither=Image.Dither.NONE).convert("RGBA")
    out.putalpha(alpha)
    if aura is not None:
        aura = aura.resize(size, Image.LANCZOS).point(lambda v: 255 if v >= 128 else 0)
    return out, aura


def read_character(d, key_white):
    """Returns (simple, torsofirst, parts, box, flip) or None.
    parts: {(kind, name): {img, aura, x, y, fx, hy}} with kind f(ace)/t(orso)/b(ody),
    positions in the character's own frame; box = neutral pose bounding box (x, y, w, h)."""
    flip = os.path.exists(os.path.join(d, "flip"))
    pp = os.path.join(d, "parts.txt")
    parts, simple, torsofirst = {}, True, True
    if os.path.exists(pp):                       # written by avb2png.py
        for line in open(pp):
            f = line.split()
            if not f:
                continue
            if f[0] == "simple":
                simple = f[1] == "1"
            elif f[0] == "torsofirst":
                torsofirst = f[1] == "1"
            elif f[0] in ("face", "torso", "body"):
                img = Image.open(os.path.join(d, f[2] + ".png")).convert("RGBA")
                ap = os.path.join(d, f[2] + "_aura.png")
                au = Image.open(ap).convert("L") if os.path.exists(ap) else None
                x, y = int(f[3]), int(f[4])
                fx, hy = (int(f[5]), int(f[6])) if len(f) >= 7 else (x + img.width // 2, y + img.height // 2)
                parts[(f[0][0], f[1].lower())] = {"img": img, "aura": au, "x": x, "y": y, "fx": fx, "hy": hy}
    else:                                        # plain PNGs, one whole pose each
        meta = {}
        mp = os.path.join(d, "meta.txt")
        if os.path.exists(mp):
            for line in open(mp):
                f = line.split()
                if len(f) == 3:
                    meta[f[0].lower()] = (int(f[1]), int(f[2]))
        for fn in os.listdir(d):
            k = os.path.splitext(fn)[0].lower()
            if not fn.lower().endswith(".png") or fn.startswith("_") or k not in EMOS + GESTS:
                continue
            img, off = load(os.path.join(d, fn), key_white)
            fx, hy = meta.get(k, (off[0] + img.width // 2, off[1] + img.height // 2))
            parts[("b", k)] = {"img": img, "aura": None, "x": off[0], "y": off[1], "fx": fx, "hy": hy}
        if parts and ("b", "neutral") not in parts:
            parts[("b", "neutral")] = parts[sorted(parts)[0]]
    if not parts:
        return None
    if simple:
        n = [parts[("b", "neutral")]]
    else:
        n = [parts[("f", "neutral")], parts[("t", "neutral")]]
    x0 = min(p["x"] for p in n); y0 = min(p["y"] for p in n)
    x1 = max(p["x"] + p["img"].width for p in n); y1 = max(p["y"] + p["img"].height for p in n)
    return simple, torsofirst, parts, (x0, y0, x1 - x0, y1 - y0), flip


def char_palette(imgs):
    """One palette (<= 63 colours) for all poses of a character."""
    strip = Image.new("RGB", (sum(i.width for i in imgs), max(i.height for i in imgs)), (255, 255, 255))
    x = 0
    for i in imgs:
        strip.paste(i.convert("RGB"), (x, 0), i.getchannel("A"))
        x += i.width
    return strip.quantize(colors=62, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)


def cover_jpeg(path, quality):
    img = Image.open(path).convert("RGB")
    W, H = PW * BG_SCALE, PH * BG_SCALE
    s = max(W / img.width, H / img.height)
    img = img.resize((round(img.width * s), round(img.height * s)), Image.LANCZOS)
    x = (img.width - W) // 2
    y = img.height - H          # keep the floor: anchor at the bottom
    img = img.crop((x, y, x + W, y + H))
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=quality, optimize=True)   # baseline: TJpgDec needs that
    return W, H, buf.getvalue()


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser()
    ap.add_argument("--art", default=os.path.join(root, "art"))
    ap.add_argument("--out", default=os.path.join(root, "src", "art_data.cpp"))
    ap.add_argument("--height", type=int, default=270, help="stored character height in px")
    ap.add_argument("--quality", type=int, default=80, help="JPEG quality for backgrounds")
    ap.add_argument("--key-white", action="store_true", help="treat near-white pixels as transparent")
    ap.add_argument("--clear", action="store_true", help="remove imported art (use built-in drawings)")
    args = ap.parse_args()

    if args.clear:
        open(args.out, "w").write(STUB)
        print("built-in art restored:", args.out)
        return

    images = []        # (label, encoded, x, y, face_x, head_y)
    chars = []         # (name, face[8], torsoE[8], torsoG[6], icon, flags, box)
    cdir = os.path.join(args.art, "characters")
    names = sorted(d for d in os.listdir(cdir) if os.path.isdir(os.path.join(cdir, d))) if os.path.isdir(cdir) else []
    for name in names:
        c = read_character(os.path.join(cdir, name), args.key_white)
        if c is None:
            print(f"skip {name}: no PNG files", file=sys.stderr)
            continue
        simple, torsofirst, parts, box, flip = c
        scale = min(1.0, args.height / box[3])
        palimg = char_palette([p["img"] for p in parts.values()])
        index = {}
        for key, p in parts.items():
            img, au = shrink(p["img"], scale, palimg, p["aura"])
            x, y = round(p["x"] * scale), round(p["y"] * scale)
            fx, hy = round(p["fx"] * scale), round(p["hy"] * scale)
            if flip:
                img = img.transpose(Image.FLIP_LEFT_RIGHT)
                au = au.transpose(Image.FLIP_LEFT_RIGHT) if au is not None else None
                x, fx = -(x + img.width), -fx
            index[key] = len(images)
            images.append((f"{name}/{key[0]}_{key[1]}", encode(img, palimg, au), x, y, fx, hy))
        bx, by = round(box[0] * scale), round(box[1] * scale)
        bw, bh = round(box[2] * scale), round(box[3] * scale)
        if flip:
            bx = -(bx + bw)
        icon = -1
        ip = os.path.join(name and os.path.join(cdir, name), "_icon.png")
        if os.path.exists(ip):
            im = Image.open(ip).convert("RGBA").resize((ICON, ICON), Image.LANCZOS)
            icon = len(images)
            images.append((f"{name}/_icon", encode(im), 0, 0, ICON // 2, ICON))
        # pose tables with Comic Chat-like fallbacks (nearest emotion, else neutral)
        kind = "b" if simple else "f"
        face = []
        for e in EMOS:
            cand = [e] + EMO_FALLBACK[e]
            hit = next((index[(kind, n)] for n in cand if (kind, n) in index), -1)
            if hit < 0 and not simple:
                hit = index[("f", "neutral")]
            face.append(hit)
        if simple:
            torsoE = [-1] * len(EMOS)
            torsoG = [index.get(("b", g), -1) for g in GESTS]
            torsoG[0] = index[("b", "neutral")]
        else:
            torsoE = [index.get(("t", e), -1) if e != "neutral" else -1 for e in EMOS]
            torsoG = [index.get(("t", g), -1) for g in GESTS]
            torsoG[0] = index[("t", "neutral")]
        flags = (1 if simple else 0) | (2 if torsofirst else 0)
        chars.append((name, face, torsoE, torsoG, icon, flags, (bx, by, bw, bh)))
        print(f"character {name}: {len(parts)} part(s){' + icon' if icon >= 0 else ''}{' (flipped)' if flip else ''}")

    bgs = []
    bdir = os.path.join(args.art, "backgrounds")
    if os.path.isdir(bdir):
        for f in sorted(os.listdir(bdir)):
            if f.lower().endswith(".png"):
                w, h, jpg = cover_jpeg(os.path.join(bdir, f), args.quality)
                bgs.append((os.path.splitext(f)[0], w, h, jpg))
                print(f"background {f}: {len(jpg) // 1024} KB")
    bg_default = 0
    bp = os.path.join(args.art, "background.txt")
    if os.path.exists(bp):
        want = open(bp).read().strip().lower()
        names_bg = [b[0].lower() for b in bgs]
        if want in names_bg:
            bg_default = names_bg.index(want)
        else:
            print(f"background.txt: no background named '{want}'", file=sys.stderr)

    self_idx = -1
    sp = os.path.join(args.art, "self.txt")
    if os.path.exists(sp):
        want = open(sp).read().strip()
        for i, n in enumerate(c[0] for c in chars):
            if n.lower() == want.lower():
                self_idx = i
        if self_idx < 0:
            print(f"self.txt: no character named '{want}'", file=sys.stderr)

    if not images and not bgs:
        open(args.out, "w").write(STUB)
        print("no art found in", args.art, "- built-in art kept")
        return

    out = ['// Generated by tools/import_art.py - do not edit.', '#include "art.h"', ""]
    total = 0
    for i, (label, (w, h, pal, rle), x, y, fx, hy) in enumerate(images):
        out.append(f"// {label}: {w}x{h}, {len(pal)} colours, {len(rle)} bytes")
        out.append(f"static const uint16_t P{i}[] = {{" + ",".join(f"0x{c:04X}" for c in pal) + "};")
        out.append(f"static const uint8_t R{i}[] = {{" + ",".join(str(b) for b in rle) + "};")
        total += len(rle) + 2 * len(pal)
    for i, (n, w, h, jpg) in enumerate(bgs):
        out.append(f"// background {n}: {w}x{h} JPEG")
        out.append(f"static const uint8_t J{i}[] = {{" + ",".join(str(b) for b in jpg) + "};")
        total += len(jpg)
    if images:
        out.append("const ArtImage ART_IMAGES[] = {")
        for i, (_, (w, h, pal, rle), x, y, fx, hy) in enumerate(images):
            out.append(f"  {{{w}, {h}, {x}, {y}, {fx}, {hy}, P{i}, R{i}, {len(rle)}}},")
        out.append("};")
    else:
        out.append("const ArtImage ART_IMAGES[1] = {};")
    out.append("const ArtChar ART_CHARS[] = {" if chars else "const ArtChar ART_CHARS[1] = {")
    for n, face, torsoE, torsoG, icon, flags, box in chars:
        arr = lambda a: "{" + ", ".join(map(str, a)) + "}"
        out.append(f'  {{"{n}", {arr(face)}, {arr(torsoE)}, {arr(torsoG)}, {icon}, {flags}, {arr(box)}}},')
    out.append("};")
    out.append(f"const int ART_NCHARS = {len(chars)};")
    out.append(f"const int ART_SELF = {self_idx};")
    if bgs:
        out.append("const ArtBackground ART_BGS[] = {")
        for i, (n, w, h, jpg) in enumerate(bgs):
            out.append(f'  {{"{n}", {w}, {h}, J{i}, {len(jpg)}}},')
        out.append("};")
    else:
        out.append("const ArtBackground ART_BGS[1] = {};")
    out.append(f"const int ART_NBGS = {len(bgs)};")
    out.append(f"const int ART_BG_DEFAULT = {bg_default};")
    open(args.out, "w").write("\n".join(out) + "\n")
    print(f"{len(chars)} characters, {len(bgs)} backgrounds, {total // 1024} KB -> {args.out}")


if __name__ == "__main__":
    main()
