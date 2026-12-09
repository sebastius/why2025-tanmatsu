#!/usr/bin/env python3
"""Convert Microsoft Comic Chat characters (.avb) and backgrounds (.bgb) to PNG.

The parser is a Python port of the original reader that Microsoft released
under the MIT licence (comic-chat/artifacts/avtools/avbfile.cpp); the
compositing follows the client (v2.5-beta-1/bodycam.cpp, avatar.cpp).

  python3 tools/avb2png.py anna.avb tux.avb ...        -> art/characters/<name>/*.png
  python3 tools/avb2png.py room.bgb                     -> art/backgrounds/room.png
  python3 tools/avb2png.py --dump anna.avb              -> every raw pose + info.txt
  options: --art DIR, --no-aura, --dump,
           --composite (whole poses as <emotion>.png instead of parts; --combos adds <emotion>_<gesture>.png)

By default a character is written the way Comic Chat keeps it: separate faces
and torsos (or whole bodies for single-image characters), each with its aura,
plus parts.txt with their positions. The firmware composites them at runtime,
so any face fits on any torso. Then run tools/import_art.py as usual.
"""
import argparse, os, struct, sys, zlib
from PIL import Image

AK_NAME, AK_FLAGS, AK_ICON, AK_NFACES, AK_NTORSOS, AK_STARTDATA = 1, 2, 3, 4, 5, 6
AK_STYLE, AK_NBODIES, AK_NFACES2, AK_NTORSOS2, AK_NBODIES2 = 8, 9, 10, 11, 12
AK_ICON_NEW, AK_COLORPALETTE, AK_BACKDROP, AK_OFFSET_ADJUSTMENT = 256, 257, 258, 263
AT_SIMPLE, AT_COMPLEX, AT_BACKDROP = 1, 2, 3
AIF_DIB, AIF_LZDEFLATE = 0, 1
AIP_NOPALETTE, AIP_GLOBAL, AIP_LOCAL, AIP_MONO, AIP_MASKEDMONO, AIP_DUALMASK = range(6)
HEADMASK, TORSOMASK, TORSOFIRST = 1, 2, 4

# index -> name, as in emFloats[] (v2.5-beta-1/avatario.cpp)
EMOTIONS = ["none", "happy", "coy", "bored", "scared", "sad", "angry", "shout", "laugh",
            "neutral", "wave", "pointother", "pointself", "doublepoint", "shrug",
            "3qrwalk", "sidewalk", "3qfwalk"]
# Comic Chat name -> our firmware's emotion / gesture names (first match wins)
EMO_MAP = {"neutral": ["neutral"], "happy": ["happy"], "laugh": ["laugh"], "sad": ["sad"],
           "angry": ["angry"], "surprised": ["scared", "shout"], "wink": ["coy"],
           "bored": ["bored"]}
GEST_MAP = {"wave": ["wave"], "self": ["pointself"], "point": ["pointother"],
            "shrug": ["shrug"], "armsup": ["doublepoint"]}

WHITE, BLACK = (255, 255, 255), (0, 0, 0)


class Reader:
    def __init__(self, data):
        self.d, self.p = data, 0

    def read(self, n):
        if self.p + n > len(self.d):
            raise ValueError("unexpected end of file")
        b = self.d[self.p:self.p + n]
        self.p += n
        return b

    def u8(self):  return self.read(1)[0]
    def u16(self): return struct.unpack("<H", self.read(2))[0]
    def i32(self): return struct.unpack("<i", self.read(4))[0]
    def u32(self): return struct.unpack("<I", self.read(4))[0]

    def string(self, maxlen):
        out = bytearray()
        while len(out) < maxlen - 1:
            c = self.u8()
            if c == 0:
                break
            out.append(c)
        return out.decode("cp1252", "replace")

    def palette(self):
        n = self.u16()
        if n > 2048:
            raise ValueError("palette too big")
        return [tuple(self.read(3)) for _ in range(n)]  # COLORREF bytes: R, G, B


# ---------------------------------------------------------------- images
# An image is returned as (w, h, rows) with rows[y][x] = (r, g, b), top row first.

def unpack_bits(bits, w, h, bpp, pal):
    stride = ((w * bpp + 31) // 32) * 4
    if len(bits) < stride * h:
        raise ValueError("image data too short")
    rows = []
    for y in range(h):
        line = bits[(h - 1 - y) * stride:(h - y) * stride]      # DIBs are bottom-up
        if bpp == 24:
            row = [(line[3 * x + 2], line[3 * x + 1], line[3 * x]) for x in range(w)]
        elif bpp == 32:
            row = [(line[4 * x + 2], line[4 * x + 1], line[4 * x]) for x in range(w)]
        else:
            per = 8 // bpp
            mask = (1 << bpp) - 1
            row = []
            for x in range(w):
                v = (line[x // per] >> (8 - bpp * (x % per + 1))) & mask
                row.append(pal[v] if v < len(pal) else BLACK)
        rows.append(row)
    return rows


def raw_indices(bits, w, h, bpp):
    """Pixel values of a 2 bpp image (for masked-mono / dual-mask)."""
    stride = ((w * bpp + 31) // 32) * 4
    out = []
    for y in range(h):
        line = bits[(h - 1 - y) * stride:(h - y) * stride]
        out.append([(line[x // 4] >> (6 - 2 * (x % 4))) & 3 for x in range(w)])
    return out


def read_dib(r):
    """AIF_DIB: a complete .BMP file stored at the current position."""
    start = r.p
    if r.read(2) != b"BM":
        raise ValueError("no BMP here")
    size = r.u32()
    import io
    img = Image.open(io.BytesIO(r.d[start:start + size])).convert("RGB")
    w, h = img.size
    px = img.load()
    return ("rgb", w, h, [[px[x, y] for x in range(w)] for y in range(h)])


def read_zlib(r, paltype, gpal):
    if paltype == AIP_LOCAL:
        tag, _size = r.u16(), r.u16()
        if tag != AK_COLORPALETTE:
            raise ValueError("expected local palette")
        pal = r.palette()
    elif paltype == AIP_GLOBAL:
        pal = gpal
    elif paltype == AIP_MONO:
        pal = [WHITE, BLACK]
    elif paltype in (AIP_MASKEDMONO, AIP_DUALMASK):
        pal = None
    else:
        pal = []
    hsize = r.u32()
    if not 40 <= hsize <= 240:
        raise ValueError("bad BITMAPINFOHEADER size")
    hdr = r.read(hsize - 4)
    w, h, _planes, bpp = struct.unpack("<iiHH", hdr[:12])
    usize, csize = r.u32(), r.u32()
    bits = zlib.decompress(r.read(csize)) if usize else b""
    if pal is None:
        return ("2bpp", w, h, raw_indices(bits, w, h, bpp))
    return ("rgb", w, h, unpack_bits(bits, w, h, bpp, pal))


def read_image(data, off, fmt, paltype, gpal):
    r = Reader(data)
    r.p = off
    if fmt == AIF_DIB:
        return read_dib(r)
    if fmt == AIF_LZDEFLATE:
        return read_zlib(r, paltype, gpal)
    raise ValueError("unknown image format %d" % fmt)


def is_black(c):
    return c != WHITE  # 1-bit masks: index 1 = black = "on"


def load_pose(data, pose, gpal):
    """Returns dict with 'img' (rgb rows), 'mask' and 'aura' (bool rows or None)."""
    offs, fmts, pts = pose
    imgs = [read_image(data, offs[i], fmts[i], pts[i], gpal) if offs[i] else None
            for i in range(3)]
    kind, w, h, rows = imgs[0]
    if pts[0] == AIP_MASKEDMONO:
        # 00 blank, 01 aura, 10 white, 11 black (see ConvertMasksCommon)
        img = [[BLACK if (v & 1) and (v & 2) else WHITE for v in row] for row in rows]
        mask = [[bool(v & 2) for v in row] for row in rows]
        aura = [[v != 0 for v in row] for row in rows]
        return {"w": w, "h": h, "img": img, "mask": mask, "aura": aura}
    mask = aura = None
    if imgs[1] is not None:
        k1, _, _, r1 = imgs[1]
        if k1 == "2bpp":                      # dual mask: bit 0 = mask, bit 1 = aura
            mask = [[bool(v & 1) for v in row] for row in r1]
            aura = [[bool(v & 2) for v in row] for row in r1]
        else:
            mask = [[is_black(c) for c in row] for row in r1]
    if imgs[2] is not None and aura is None:
        aura = [[is_black(c) for c in row] for row in imgs[2][3]]
    return {"w": w, "h": h, "img": rows, "mask": mask, "aura": aura}


# ---------------------------------------------------------------- avatar file

def parse_avatar(data):
    r = Reader(data)
    magic, atype, _ver = r.u16(), r.u16(), r.u16()
    if magic not in (0x81, 0x8181):
        raise ValueError("not a Comic Chat file")
    av = {"type": atype, "name": None, "flags": 0, "palette": [], "bodies": [],
          "faces": [], "torsos": [], "icon": None, "copyright": None, "backdrop": None}
    adj = 0

    def fix(o):
        return o + adj if o else 0

    def records(n_old, n_new, extra_fmt):
        # extra_fmt: fields after the three offsets, before the format bytes
        n = r.u16()
        out, prev = [], 0
        base = 12 + struct.calcsize("<" + extra_fmt)
        size = base + (16 if n_old else 6)
        for _ in range(n):
            raw = r.read(size)
            offs = list(struct.unpack("<III", raw[:12]))
            extra = struct.unpack("<" + extra_fmt, raw[12:base])
            if n_old:
                fmts, pts = [AIF_DIB] * 3, [AIP_NOPALETTE] * 3
            else:
                b = raw[base:base + 6]
                fmts, pts = list(b[:3]), list(b[3:])
            if offs[0] != prev or not out:
                pose = ([fix(o) for o in offs], fmts, pts)
                prev = offs[0]
            else:
                pose = out[-1]["pose"]   # "ditto" record
            out.append({"pose": pose, "emotion": extra[0], "intensity": extra[1], "extra": extra[2:]})
        return out

    while True:
        tag = r.u16()
        size = r.u16() if tag >= AK_ICON_NEW else 0
        if tag == AK_STARTDATA:
            break
        if atype == AT_BACKDROP and tag == AK_BACKDROP:
            off, fmt, pt = r.u32(), r.u8(), r.u8()
            av["backdrop"] = ([fix(off), 0, 0], [fmt, 0, 0], [pt, 0, 0])
            break
        if tag == AK_NAME:
            av["name"] = r.string(60)
        elif tag in (259,):
            av["copyright"] = r.string(256)
        elif tag in (260, 261):
            r.string(512)
        elif tag in (AK_STYLE, AK_FLAGS):
            v = r.u16()
            if tag == AK_FLAGS:
                av["flags"] = v & 0xFF
        elif tag in (AK_ICON, AK_ICON_NEW):
            if tag == AK_ICON:
                off, fmt, pt = r.u32(), AIF_DIB, AIP_NOPALETTE
            else:
                off, fmt, pt = r.u32(), r.u8(), r.u8()
            av["icon"] = ([fix(off), 0, 0], [fmt, 0, 0], [pt, 0, 0])
        elif tag == AK_COLORPALETTE:
            av["palette"] = r.palette()
        elif tag == AK_OFFSET_ADJUSTMENT:
            adj += r.i32()
        elif tag in (AK_NBODIES, AK_NBODIES2):
            av["bodies"] = records(tag == AK_NBODIES, None, "HBhh")       # emo, int, x, y
        elif tag in (AK_NFACES, AK_NFACES2):
            av["faces"] = records(tag == AK_NFACES, None, "HBhhhhhh")     # emo,int,cx,cy,dx,dy,x,y
        elif tag in (AK_NTORSOS, AK_NTORSOS2):
            av["torsos"] = records(tag == AK_NTORSOS, None, "HBhh")       # emo, int, cx, cy
        elif tag >= AK_ICON_NEW:
            r.p += size
        else:
            raise ValueError("unknown record %d at %d" % (tag, r.p))
    return av


# ---------------------------------------------------------------- compositing

class Canvas:
    """Simulates the client's raster ops on a white, initially transparent canvas."""

    def __init__(self, w, h):
        self.w, self.h = w, h
        self.rgb = [[WHITE] * w for _ in range(h)]
        self.a = [[False] * w for _ in range(h)]

    def mergepaint(self, bmask, ox, oy):        # MERGEPAINT: black mask -> white
        if bmask is None:
            return
        for y, row in enumerate(bmask):
            for x, on in enumerate(row):
                if on:
                    self.rgb[oy + y][ox + x] = WHITE
                    self.a[oy + y][ox + x] = True

    def srcand(self, img, ox, oy):              # SRCAND: dest &= src
        for y, row in enumerate(img):
            for x, c in enumerate(row):
                if c != WHITE:
                    d = self.rgb[oy + y][ox + x]
                    self.rgb[oy + y][ox + x] = (d[0] & c[0], d[1] & c[1], d[2] & c[2])
                    self.a[oy + y][ox + x] = True

    def image(self):
        """Returns (cropped RGBA image, (crop_left, crop_top))."""
        im = Image.new("RGBA", (self.w, self.h))
        im.putdata([(*self.rgb[y][x], 255 if self.a[y][x] else 0)
                    for y in range(self.h) for x in range(self.w)])
        bbox = im.getchannel("A").getbbox()
        return (im.crop(bbox), bbox[:2]) if bbox else (im, (0, 0))


def render_simple(p, aura=True):
    c = Canvas(p["w"], p["h"])
    if aura:
        c.mergepaint(p["aura"], 0, 0)
    c.srcand(p["img"], 0, 0)
    return c.image()


def simple_meta(p, rec, crop):
    """Face x (balloon tail target) and bottom of the head, as the client uses them.
    For simple avatars the client assumes the head is the top half (avatar.cpp)."""
    face_x = rec["extra"][0] if rec else p["w"] // 2
    return face_x - crop[0], p["h"] // 2 - crop[1]


def render_double(face, frec, torso, trec, flags, aura=True):
    tcx, tcy = trec["extra"][0], trec["extra"][1]
    fcx, fcy, fdx, fdy = frec["extra"][0:4]
    xo, yo = tcx + fdx - fcx, tcy + fdy - fcy
    left, top = min(0, xo), min(0, yo)
    right = max(torso["w"], xo + face["w"])
    bottom = max(torso["h"], yo + face["h"])
    c = Canvas(right - left, bottom - top)
    hx, hy, tx, ty = xo - left, yo - top, -left, -top
    if aura:
        c.mergepaint(torso["aura"], tx, ty)
        c.mergepaint(face["aura"], hx, hy)

    def draw_torso():
        if flags & TORSOMASK:
            c.mergepaint(torso["mask"], tx, ty)
        c.srcand(torso["img"], tx, ty)

    if flags & TORSOFIRST:
        draw_torso()
    if flags & HEADMASK:
        c.mergepaint(face["mask"], hx, hy)
    c.srcand(face["img"], hx, hy)
    if not flags & TORSOFIRST:
        draw_torso()
    im, crop = c.image()
    face_x = frec["extra"][4] + hx - crop[0]          # CBodyDouble::GetDimInfo
    head_y = hy + face["h"] - crop[1]
    return im, (face_x, head_y)


# ---------------------------------------------------------------- export

def part_png(p, use_mask, aura=True):
    """One raster layer as the client draws it: RGBA part (mask -> its image colour,
    non-white image pixels) and an L-mode aura (the white halo under everything)."""
    w, h = p["w"], p["h"]
    part = Image.new("RGBA", (w, h))
    au = Image.new("L", (w, h))
    pd, ad = [], []
    for y in range(h):
        for x in range(w):
            c = p["img"][y][x]
            on = c != WHITE or (use_mask and p["mask"] is not None and p["mask"][y][x])
            pd.append((*c, 255) if on else (255, 255, 255, 0))
            ad.append(255 if on or (aura and p["aura"] is not None and p["aura"][y][x]) else 0)
    part.putdata(pd)
    au.putdata(ad)
    # some faces carry stray aura lines along their edge (in the original data too): keep the aura near the figure
    # (the halo inside the figure, e.g. a white shirt far from any line, must stay)
    from PIL import ImageChops, ImageDraw, ImageFilter
    pa = part.getchannel("A")
    near = pa.filter(ImageFilter.MaxFilter(17))        # within 8 px of a line
    pad = Image.new("L", (w + 2, h + 2), 0)
    pad.paste(pa.filter(ImageFilter.MaxFilter(5)), (1, 1))   # outline with small gaps closed
    ImageDraw.floodfill(pad, (0, 0), 128)              # everything outside the outline
    inside = pad.crop((1, 1, w + 1, h + 1)).point(lambda v: 0 if v == 128 else 255)
    au = ImageChops.multiply(au, ImageChops.lighter(near, inside))
    return part, au


def export_parts(av, pose, out):
    """Faces/torsos (or bodies) + parts.txt. Frame: the torso's neck point is (0, 0)."""
    for f in os.listdir(out):                    # drop older whole-pose PNGs
        if f.endswith(".png") and f != "_icon.png":
            os.remove(os.path.join(out, f))
    lines, written, done = [], [], set()

    def save(kind, name, rec, use_mask):
        fn = "%s_%s" % (kind, name)
        if fn not in done:
            part, au = part_png(pose(rec), use_mask)
            part.save(os.path.join(out, fn + ".png"))
            au.save(os.path.join(out, fn + "_aura.png"))
            done.add(fn)
        return fn

    if av["type"] == AT_SIMPLE:
        lines.append("simple 1")
        recs = av["bodies"]
        targets = {e: pick(recs, n) for e, n in EMO_MAP.items()}
        targets.update({g: pick(recs, n) for g, n in GEST_MAP.items()})
        if targets["neutral"] is None:
            targets["neutral"] = neutral_of(recs)
        for name, rec in targets.items():
            if rec is None:
                continue
            p = pose(rec)
            fn = save("b", name, rec, False)
            fx, hy = simple_meta(p, rec, (0, 0))
            lines.append("body %s %s 0 0 %d %d" % (name, fn, fx, hy))
            written.append(name)
    else:
        lines.append("simple 0")
        lines.append("torsofirst %d" % (1 if av["flags"] & TORSOFIRST else 0))
        faces, torsos = av["faces"], av["torsos"]
        for e, names in EMO_MAP.items():
            f = pick(faces, names) or (neutral_of(faces) if e == "neutral" else None)
            if f is not None:
                fcx, fcy, fdx, fdy, fx = f["extra"][0:5]
                fn = save("f", e, f, bool(av["flags"] & HEADMASK))
                x, y = fdx - fcx, fdy - fcy
                lines.append("face %s %s %d %d %d %d" % (e, fn, x, y, x + fx, y + pose(f)["h"]))
                written.append("f:" + e)
        for g, names in list(EMO_MAP.items()) + list(GEST_MAP.items()):
            t = pick(torsos, names) or (neutral_of(torsos) if g == "neutral" else None)
            if t is not None:
                tcx, tcy = t["extra"][0:2]
                fn = save("t", g, t, bool(av["flags"] & TORSOMASK))
                lines.append("torso %s %s %d %d" % (g, fn, -tcx, -tcy))
                written.append("t:" + g)
    open(os.path.join(out, "parts.txt"), "w").write("\n".join(lines) + "\n")
    meta = os.path.join(out, "meta.txt")
    if os.path.exists(meta):
        os.remove(meta)
    return written


def emo_name(rec):
    e = rec["emotion"]
    name = EMOTIONS[e] if e < len(EMOTIONS) else "neutral"
    if name in ("none", "happy") and rec["intensity"] == 0:
        name = "neutral"   # happy at intensity 0 is how neutral is stored, too
    return name


def pick(recs, names):
    """Record for the first Comic Chat name that exists; strongest intensity wins."""
    for n in names:
        cands = [r for r in recs if emo_name(r) == n]
        if cands:
            return max(cands, key=lambda r: r["intensity"])
    return None


def neutral_of(recs):
    return pick(recs, ["neutral"]) or (recs[0] if recs else None)


def convert_avatar(path, outroot, aura, combos, dump, composite=False):
    data = open(path, "rb").read()
    av = parse_avatar(data)
    base = os.path.splitext(os.path.basename(path))[0].lower()
    out = os.path.join(outroot, "characters", base)
    os.makedirs(out, exist_ok=True)
    cache = {}

    def pose(rec):
        key = tuple(rec["pose"][0])
        if key not in cache:
            cache[key] = load_pose(data, rec["pose"], av["palette"])
        return cache[key]

    written, meta = [], {}
    if dump:
        info = ["name=%s type=%d flags=%d copyright=%s" % (av["name"], av["type"], av["flags"], av["copyright"])]
        for kind in ("bodies", "faces", "torsos"):
            for i, rec in enumerate(av[kind]):
                fn = "%s_%02d_%s_%d.png" % (kind, i, emo_name(rec), rec["intensity"])
                render_simple(pose(rec), aura)[0].save(os.path.join(out, fn))
                info.append("%s %s" % (fn, rec["extra"]))
        open(os.path.join(out, "info.txt"), "w").write("\n".join(info) + "\n")
        return base, len(info) - 1

    if not composite:
        written = export_parts(av, pose, out)
        write_icon(av, data, out, base)
        return base, written
    if av["type"] == AT_SIMPLE:
        recs = av["bodies"]
        targets = {e: pick(recs, n) for e, n in EMO_MAP.items()}
        targets.update({g: pick(recs, n) for g, n in GEST_MAP.items()})
        if targets["neutral"] is None:
            targets["neutral"] = neutral_of(recs)
        for name, rec in targets.items():
            if rec is not None:
                im, crop = render_simple(pose(rec), aura)
                im.save(os.path.join(out, name + ".png"))
                meta[name] = simple_meta(pose(rec), rec, crop)
                written.append(name)
    else:
        faces, torsos = av["faces"], av["torsos"]
        nf, nt = neutral_of(faces), neutral_of(torsos)
        jobs = {}
        for e, names in EMO_MAP.items():
            f = pick(faces, names)
            t = pick(torsos, names) or nt
            if f is not None or e == "neutral":
                jobs[e] = (f or nf, t)
        for g, names in GEST_MAP.items():
            t = pick(torsos, names)
            if t is not None:
                jobs[g] = (nf, t)
                if combos:
                    for e, names2 in EMO_MAP.items():
                        f = pick(faces, names2)
                        if f is not None and e != "neutral":
                            jobs[e + "_" + g] = (f, t)
        for name, (f, t) in jobs.items():
            im, meta[name] = render_double(pose(f), f, pose(t), t, av["flags"], aura)
            im.save(os.path.join(out, name + ".png"))
            written.append(name)
    write_icon(av, data, out, base)
    # face_x / head_y per pose, in the pixels of the PNG (read by import_art.py)
    with open(os.path.join(out, "meta.txt"), "w") as fh:
        for name in written:
            fh.write("%s %d %d\n" % (name, meta[name][0], meta[name][1]))
    return base, written


def write_icon(av, data, out, base):
    if av["copyright"]:                          # the file's own copyright line(s)
        text = av["copyright"].replace("\\n", "\n").strip()
        open(os.path.join(out, "COPYRIGHT.txt"), "w", encoding="utf-8").write(text + "\n")
    if av["icon"] is not None:
        try:
            p = load_pose(data, av["icon"], av["palette"])
            c = Canvas(p["w"], p["h"])
            c.srcand(p["img"], 0, 0)
            c.a = [[True] * p["w"] for _ in range(p["h"])]   # icons are opaque squares
            c.image()[0].save(os.path.join(out, "_icon.png"))
        except Exception as e:
            print("%s: no icon (%s)" % (base, e), file=sys.stderr)



def convert_backdrop(path, outroot):
    data = open(path, "rb").read()
    base = os.path.splitext(os.path.basename(path))[0].lower()
    os.makedirs(os.path.join(outroot, "backgrounds"), exist_ok=True)
    dst = os.path.join(outroot, "backgrounds", base + ".png")
    if data[:2] == b"BM":
        import io
        Image.open(io.BytesIO(data)).convert("RGB").save(dst)
        return dst
    av = parse_avatar(data)
    if av["backdrop"] is None:
        raise ValueError("no background in file")
    offs, fmts, pts = av["backdrop"]
    kind, w, h, rows = read_image(data, offs[0], fmts[0], pts[0], [])
    im = Image.new("RGB", (w, h))
    im.putdata([c for row in rows for c in row])
    im.save(dst)
    return dst


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="+", help=".avb characters and/or .bgb backgrounds")
    ap.add_argument("--art", default=os.path.join(here, "..", "art"))
    ap.add_argument("--no-aura", action="store_true", help="leave out the white halo")
    ap.add_argument("--composite", action="store_true", help="whole poses instead of faces/torsos")
    ap.add_argument("--combos", action="store_true", help="with --composite: also <emotion>_<gesture>.png")
    ap.add_argument("--dump", action="store_true", help="write every raw pose + info.txt")
    a = ap.parse_args()
    ok = True
    for f in a.files:
        try:
            if f.lower().endswith(".bgb") or open(f, "rb").read(2) == b"BM":
                print("%s -> %s" % (f, convert_backdrop(f, a.art)))
            else:
                name, w = convert_avatar(f, a.art, not a.no_aura, a.combos, a.dump, a.composite)
                print("%s -> characters/%s: %s" % (f, name, w if a.dump else " ".join(w)))
        except Exception as e:  # keep going with the other files
            ok = False
            print("%s: FAILED: %s" % (f, e), file=sys.stderr)
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
