#!/usr/bin/python3
"""Draw the Portals Autumn wallpaper (light and dark variants).

Original artwork: a warm gradient with soft light and a few falling leaves.
Run at image build time (9050 hook), which writes a Plasma wallpaper package:
    make-wallpaper.py /usr/share/wallpapers/PortalsAutumn
"""
import math
import os
import random
import sys

from PIL import Image, ImageDraw, ImageFilter

W, H = 3840, 2160

VARIANTS = {
    "images": dict(top=(250, 236, 214), bottom=(233, 160, 92), glow=(255, 214, 160),
                   leaves=[(214, 98, 24), (178, 74, 22), (139, 84, 40), (226, 140, 48)]),
    "images_dark": dict(top=(30, 19, 12), bottom=(92, 46, 18), glow=(214, 110, 36),
                        leaves=[(232, 115, 26), (176, 74, 20), (120, 64, 30), (205, 130, 50)]),
}


def gradient(top, bottom):
    img = Image.new("RGB", (W, H))
    px = ImageDraw.Draw(img)
    for y in range(H):
        t = y / (H - 1)
        t = t * t * (3 - 2 * t)
        px.line([(0, y), (W, y)], fill=tuple(round(a + (b - a) * t) for a, b in zip(top, bottom)))
    return img


def glow(img, color):
    layer = Image.new("RGB", (W, H), (0, 0, 0))
    d = ImageDraw.Draw(layer)
    cx, cy, r = int(W * 0.62), int(H * 0.95), int(H * 0.95)
    d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=color)
    layer = layer.filter(ImageFilter.GaussianBlur(H // 5))
    return Image.blend(img, Image.composite(layer, img, layer.convert("L")), 0.55)


def leaf(cx, cy, size, angle):
    """A generic five-pointed autumn leaf outline (not any species, flag or logo).
    Points span the top of the leaf; the stem attaches at the bottom (local +y)."""
    local = []
    tips = [200, 145, 90, 35, -20]          # degrees: five lobe tips
    tip_r = [0.62, 0.88, 1.0, 0.88, 0.62]
    local.append((0.0, 0.18))                # base, where the stem joins
    for i, (a, r) in enumerate(zip(tips, tip_r)):
        if i:
            mid = math.radians((tips[i - 1] + a) / 2)
            local.append((0.42 * math.cos(mid), -0.42 * math.sin(mid)))       # notch
        for da, rr in ((12, 0.72 * r), (0, r), (-12, 0.72 * r)):              # tooth, tip, tooth
            ang = math.radians(a + da)
            local.append((rr * math.cos(ang), -rr * math.sin(ang)))
    ca, sa = math.cos(angle), math.sin(angle)
    return [(cx + size * (x * ca - y * sa), cy + size * (x * sa + y * ca)) for x, y in local]


def stem(cx, cy, size, angle):
    ca, sa = math.cos(angle), math.sin(angle)
    x0, y0, x1, y1 = 0.0, 0.1, 0.06, 0.62
    return [(cx + size * (x0 * ca - y0 * sa), cy + size * (x0 * sa + y0 * ca)),
            (cx + size * (x1 * ca - y1 * sa), cy + size * (x1 * sa + y1 * ca))]


def leaves(img, colors, seed):
    rnd = random.Random(seed)
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    for _ in range(14):
        x = rnd.uniform(0.30, 1.0) * W
        y = rnd.uniform(0.05, 0.95) * H
        size = rnd.uniform(60, 190)
        col = rnd.choice(colors)
        alpha = rnd.randint(110, 200)
        angle = rnd.uniform(-1.1, 1.1)
        d.polygon(leaf(x, y, size, angle), fill=col + (alpha,))
        d.line(stem(x, y, size, angle), fill=col + (alpha,), width=max(4, int(size / 16)))
    soft = layer.filter(ImageFilter.GaussianBlur(3))
    img = img.convert("RGBA")
    img.alpha_composite(soft)
    # a few out-of-focus leaves in front
    front = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(front)
    for _ in range(4):
        x, y = rnd.uniform(0.55, 1.0) * W, rnd.uniform(0.0, 1.0) * H
        col = rnd.choice(colors)
        d.polygon(leaf(x, y, rnd.uniform(220, 360), rnd.uniform(0, 6.28)), fill=col + (90,))
    img.alpha_composite(front.filter(ImageFilter.GaussianBlur(28)))
    return img.convert("RGB")


def main(dest):
    for folder, v in VARIANTS.items():
        img = gradient(v["top"], v["bottom"])
        img = glow(img, v["glow"])
        img = leaves(img, v["leaves"], seed=2026)
        os.makedirs(os.path.join(dest, "contents", folder), exist_ok=True)
        img.save(os.path.join(dest, "contents", folder, f"{W}x{H}.png"), optimize=True)
        img.resize((W // 10, H // 10)).save(os.path.join(dest, "contents", "screenshot.png" if folder == "images" else "screenshot_dark.png"))
    with open(os.path.join(dest, "metadata.json"), "w") as f:
        f.write('{\n  "KPlugin": {\n    "Authors": [{"Name": "Portals"}],\n'
                '    "Id": "PortalsAutumn",\n    "License": "CC-BY-SA-4.0",\n'
                '    "Name": "Portals Autumn"\n  }\n}\n')


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "/usr/share/wallpapers/PortalsAutumn")
