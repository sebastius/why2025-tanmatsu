#!/usr/bin/env python3
"""Draw the launcher icons (metadata/icon16/32/64.png): a terminal window with a prompt and a lock."""
import pathlib
from PIL import Image, ImageDraw

OUT = pathlib.Path(__file__).resolve().parents[1] / "metadata"


def draw(size):
    S = 16  # supersampling
    n = size * S
    u = n / 64  # one unit on the 64 px grid
    im = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    # window: dark body with a title bar
    d.rounded_rectangle([2 * u, 4 * u, 62 * u, 60 * u], radius=9 * u, fill=(36, 40, 48, 255), outline=(14, 16, 20, 255),
                        width=round(2 * u))
    d.rounded_rectangle([3 * u, 5 * u, 61 * u, 17 * u], radius=8 * u, fill=(70, 78, 92, 255))
    d.rectangle([3 * u, 12 * u, 61 * u, 17 * u], fill=(70, 78, 92, 255))
    for i, c in enumerate([(237, 106, 94), (245, 191, 79), (98, 197, 84)]):
        x = (10 + i * 7) * u
        d.ellipse([x - 2.5 * u, 11 * u - 2.5 * u, x + 2.5 * u, 11 * u + 2.5 * u], fill=c + (255,))
    # prompt: ">" and "_" in terminal green
    g = (80, 250, 123, 255)
    w = round(5 * u)
    d.line([(11 * u, 26 * u), (22 * u, 35 * u), (11 * u, 44 * u)], fill=g, width=w, joint="curve")
    d.rectangle([25 * u, 41 * u, 36 * u, 45.5 * u], fill=g)
    # lock in the lower right corner
    gold = (250, 204, 60, 255)
    d.arc([43 * u, 32 * u, 55 * u, 46 * u], 180, 360, fill=gold, width=round(3 * u))
    d.line([(43 * u + 1.5 * u, 39 * u), (43 * u + 1.5 * u, 42 * u)], fill=gold, width=round(3 * u))
    d.line([(55 * u - 1.5 * u, 39 * u), (55 * u - 1.5 * u, 42 * u)], fill=gold, width=round(3 * u))
    d.rounded_rectangle([40 * u, 41 * u, 58 * u, 55 * u], radius=2.5 * u, fill=gold, outline=(150, 110, 20, 255),
                        width=round(1 * u))
    d.ellipse([47 * u, 45 * u, 51 * u, 49 * u], fill=(60, 45, 10, 255))
    d.rectangle([48.2 * u, 48 * u, 49.8 * u, 52 * u], fill=(60, 45, 10, 255))
    return im.resize((size, size), Image.LANCZOS)


for s in (16, 32, 64):
    draw(s).save(OUT / f"icon{s}.png")
    print("wrote", OUT / f"icon{s}.png")
