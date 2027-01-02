"""Draws icon16/32/64.png: a log. Run in this folder: python3 icon.py (needs Pillow)"""
from PIL import Image, ImageDraw
BARK, DARK, LIGHT, WOOD, RING, LEAF, VEIN = '#8a5a33', '#5a3719', '#a9733f', '#f0cd94', '#c08a4e', '#39d06a', '#1d7a3b'
def draw(n):
    k = n * 8 / 64
    im = Image.new('RGBA', (n * 8, n * 8)); d = ImageDraw.Draw(im)
    def b(x0, y0, x1, y1): return [x0 * k, y0 * k, x1 * k, y1 * k]
    def line(p, c, w): d.line([v * k for v in p], fill=c, width=round(w * k), joint='curve')
    # the twig and its leaf
    line([40, 20, 44, 9], DARK, 5)
    d.polygon([v * k for v in (43, 11, 48, 3, 59, 2, 58, 10, 51, 14)], fill=LEAF); line([44, 11, 56, 4], VEIN, 1.6)
    # the log: its far end, the bark, the sawn face
    d.ellipse(b(42, 17, 62, 57), fill=DARK); d.rectangle(b(20, 17, 52, 57), fill=DARK)
    d.ellipse(b(43, 20, 59, 54), fill=BARK); d.rectangle(b(20, 20, 51, 54), fill=BARK)
    for y, x0, x1 in ((25, 34, 50), (33, 42, 57), (41, 41, 53), (48, 36, 51)): line([x0, y, x1, y], LIGHT if y < 40 else DARK, 2.4)
    d.ellipse(b(2, 17, 40, 57), fill=DARK); d.ellipse(b(5, 20, 37, 54), fill=WOOD)
    rings = ((10, 25.5, 32, 48.5), (15.5, 31.5, 26.5, 42.5)) if n > 16 else ((13, 29, 29, 45),)
    for r in rings: d.ellipse(b(*r), outline=RING, width=round((2.4 if n > 16 else 4) * k))
    if n > 16: line([21, 37, 34, 30], RING, 2)
    return im.resize((n, n), Image.LANCZOS)
for n in (16, 32, 64): draw(n).save(f'icon{n}.png')
