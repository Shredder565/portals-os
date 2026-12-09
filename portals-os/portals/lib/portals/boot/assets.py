"""Pictures for the boot splash (Plymouth) and the boot menu (GRUB theme).

No picture files live in the source tree: everything is drawn here with
Pillow from the same geometry as share/theme/start.svg, when the package is
installed (postinst runs `portals boot assets plymouth|grub DIR`).

    python3 -m portals.boot assets plymouth /usr/share/plymouth/themes/portals
    python3 -m portals.boot assets grub /usr/share/portals/grub/theme
"""
import math
import os
import shutil
import subprocess

from PIL import Image, ImageDraw, ImageFont

# Brand colours (Portals Autumn)
PUMPKIN = (0xE8, 0x73, 0x1A)
PUMPKIN_LIGHT = (0xF5, 0x9A, 0x45)
PUMPKIN_DARK = (0xD9, 0x64, 0x0F)
CREAM = (0xFF, 0xF4, 0xE6)
DOOR = (0x7A, 0x3E, 0x12)
BG = (0x1A, 0x0F, 0x08)          # splash and menu background (near-black brown)
BG_LIGHT = (0x2B, 0x19, 0x0D)
MUTED = (0xC9, 0xA2, 0x7E)

LOGO_SIZES = (96, 128, 192, 256)
DOT_SIZE = 32                     # one spinner dot; the script scales it down
TEXT_SIZE = 24                    # px at 1x; @2x for screens taller than 1600 px

# Fixed sentences of the splash. They are drawn here so the splash needs no
# Plymouth font plugin; free text from `plymouth display-message` still uses
# Image.Text when a label plugin is present.
TEXTS = {
    "restarting": "Restarting",
    "shutting-down": "Shutting down",
    "updates": "Working on updates",
    "dont-turn-off": "Don’t turn off your computer",
    "password": "Enter the password to unlock this disk",
    "complete": "complete",
}
TEXT_CHARS = "0123456789%"

# Spinner: the same numbers are in portals.script (keep them in step).
SPINNER_DOTS = 6
SPINNER_PERIOD = 110              # frames per turn at 50 frames a second (2.2 s)
SPINNER_DELAY = 7                 # frames between dots
SPINNER_EASE = 0.14               # how much the dots slow down at the top

FONT_CANDIDATES = {
    "regular": [
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/opentype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
    ],
    "bold": [
        "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/opentype/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
        "/usr/share/fonts/truetype/freefont/FreeSansBold.ttf",
    ],
}

# GRUB fonts (made with grub-mkfont); theme.txt names them "Portals <Style> <size>".
GRUB_FONTS = (("regular", 14), ("regular", 16), ("bold", 16), ("bold", 24))


def font_path(style="regular"):
    for p in FONT_CANDIDATES[style]:
        if os.path.isfile(p):
            return p
    return None


def _font(size, style="regular"):
    p = font_path(style)
    if p:
        return ImageFont.truetype(p, size)
    try:
        return ImageFont.load_default(size=size)
    except TypeError:  # Pillow < 10.1
        return ImageFont.load_default()


# ---------------------------------------------------------------- the logo

def logo(size):
    """The Start icon (open doorway on a pumpkin tile) as an RGBA image, size x size.

    Same geometry as share/theme/start.svg (viewBox 0 0 64 64), drawn 4x larger
    and scaled down for smooth edges."""
    ss = 4
    big = size * ss
    k = big / 64.0
    img = Image.new("RGBA", (big, big), (0, 0, 0, 0))

    # Tile with the vertical gradient #F59A45 -> #D9640F
    grad = Image.new("RGBA", (big, big))
    gd = ImageDraw.Draw(grad)
    top, bottom = PUMPKIN_LIGHT, PUMPKIN_DARK
    for y in range(big):
        t = min(max((y - 4 * k) / (56 * k), 0.0), 1.0)
        c = tuple(round(top[i] + (bottom[i] - top[i]) * t) for i in range(3))
        gd.line([(0, y), (big, y)], fill=c + (255,))
    mask = Image.new("L", (big, big), 0)
    ImageDraw.Draw(mask).rounded_rectangle([4 * k, 4 * k, 60 * k, 60 * k], radius=14 * k, fill=255)
    img.paste(grad, (0, 0), mask)

    d = ImageDraw.Draw(img)

    def arch(x0, x1, y_spring, r, y_bottom, fill):
        cx = (x0 + x1) / 2
        d.rectangle([x0 * k, y_spring * k, x1 * k, y_bottom * k], fill=fill)
        d.pieslice([(cx - r) * k, (y_spring - r) * k, (cx + r) * k, (y_spring + r) * k],
                   180, 360, fill=fill)

    arch(20, 44, 28, 12, 50, CREAM + (255,))   # M20 50 V28 a12 12 0 0 1 24 0 V50 Z
    arch(26, 38, 30, 6, 50, DOOR + (255,))     # M26 50 V30 a6 6 0 0 1 12 0 V50 Z
    return img.resize((size, size), Image.LANCZOS)


def dot(size=DOT_SIZE, color=CREAM):
    ss = 4
    img = Image.new("RGBA", (size * ss, size * ss), (0, 0, 0, 0))
    ImageDraw.Draw(img).ellipse([0, 0, size * ss - 1, size * ss - 1], fill=color + (255,))
    return img.resize((size, size), Image.LANCZOS)


def text_image(text, size=TEXT_SIZE, color=CREAM, style="regular"):
    """One line of text on a transparent background, cropped to the line height."""
    f = _font(size, style)
    left, top, right, bottom = f.getbbox(text)
    ascent, descent = f.getmetrics()
    w = max(1, right - min(left, 0) + 2)
    h = ascent + descent + 2
    img = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    ImageDraw.Draw(img).text((1 - min(left, 0), 1), text, font=f, fill=color + (255,))
    return img


def entry_box(width=360, height=44):
    """The password field: a rounded cream outline on a dark brown fill."""
    ss = 4
    img = Image.new("RGBA", (width * ss, height * ss), (0, 0, 0, 0))
    ImageDraw.Draw(img).rounded_rectangle(
        [ss, ss, width * ss - ss - 1, height * ss - ss - 1], radius=8 * ss,
        fill=BG_LIGHT + (255,), outline=PUMPKIN + (255,), width=2 * ss)
    return img.resize((width, height), Image.LANCZOS)


def spinner_positions(frame, cx, cy, radius):
    """Where the dots are at a frame (50 frames a second). Mirrors portals.script."""
    out = []
    for i in range(SPINNER_DOTS):
        u = ((frame - i * SPINNER_DELAY) / SPINNER_PERIOD) % 1.0
        a = 2 * math.pi * (u - SPINNER_EASE * math.sin(2 * math.pi * u))
        out.append((cx + radius * math.sin(a), cy - radius * math.cos(a)))
    return out


def make_plymouth(dest):
    """Write every picture portals.script loads into DEST. Returns the file names."""
    os.makedirs(dest, exist_ok=True)
    made = []

    def save(img, name):
        img.save(os.path.join(dest, name), optimize=True)
        made.append(name)

    for s in LOGO_SIZES:
        save(logo(s), f"logo-{s}.png")
    save(dot(), "dot.png")
    save(entry_box(), "entry.png")
    save(dot(12), "bullet.png")
    for scale, suffix in ((1, ""), (2, "@2x")):
        for key, text in TEXTS.items():
            color = MUTED if key == "dont-turn-off" else CREAM
            save(text_image(text, TEXT_SIZE * scale, color), f"text-{key}{suffix}.png")
        for ch in TEXT_CHARS:
            name = "percent" if ch == "%" else ch
            save(text_image(ch, TEXT_SIZE * scale), f"char-{name}{suffix}.png")
    return made


# ---------------------------------------------------------------- GRUB theme

def background(width=1920, height=1080):
    """Dark brown with a soft warm glow behind the logo."""
    small = Image.new("RGB", (width // 8, height // 8), BG)
    px = small.load()
    w, h = small.size
    cx, cy = w / 2, h * 0.25
    for y in range(h):
        for x in range(w):
            dist = math.hypot((x - cx) / w, (y - cy) / h)
            t = max(0.0, 1.0 - dist / 0.75) ** 2
            px[x, y] = tuple(round(BG[i] + (BG_LIGHT[i] - BG[i]) * t * 1.6) for i in range(3))
    return small.resize((width, height), Image.BICUBIC)


def nine_slice(radius=8, fill=PUMPKIN):
    """select_*.png: a rounded pumpkin box cut into GRUB's nine pieces."""
    ss = 4
    size = radius * 2 + 1
    big = Image.new("RGBA", (size * ss, size * ss), (0, 0, 0, 0))
    ImageDraw.Draw(big).rounded_rectangle([0, 0, size * ss - 1, size * ss - 1],
                                          radius=radius * ss, fill=fill + (255,))
    full = big.resize((size, size), Image.LANCZOS)
    r = radius
    boxes = {
        "nw": (0, 0, r, r), "n": (r, 0, r + 1, r), "ne": (r + 1, 0, size, r),
        "w": (0, r, r, r + 1), "c": (r, r, r + 1, r + 1), "e": (r + 1, r, size, r + 1),
        "sw": (0, r + 1, r, size), "s": (r, r + 1, r + 1, size), "se": (r + 1, r + 1, size, size),
    }
    return {k: full.crop(b) for k, b in boxes.items()}


def make_grub_fonts(dest, mkfont=None):
    """Portals-<style>-<size>.pf2 with grub-mkfont (from grub-common). Returns the
    files made; none when grub-mkfont or a font is missing (GRUB then uses its
    own unicode.pf2)."""
    mkfont = mkfont or shutil.which("grub-mkfont")
    made = []
    if not mkfont:
        return made
    for style, size in GRUB_FONTS:
        src = font_path(style)
        if not src:
            continue
        name = f"portals-{style}-{size}.pf2"
        r = subprocess.run([mkfont, "-n", "Portals", "-s", str(size), "-r", "0x20-0x7E,0xA0-0x17F,0x2010-0x2027,0x2190-0x2193",
                            "-o", os.path.join(dest, name), src],
                           capture_output=True, text=True)
        if r.returncode == 0:
            made.append(name)
    return made


def make_grub(dest, fonts=True):
    """Pictures (and fonts) for the GRUB theme next to theme.txt in DEST."""
    os.makedirs(dest, exist_ok=True)
    made = []
    background().save(os.path.join(dest, "background.png"), optimize=True)
    made.append("background.png")
    logo(96).save(os.path.join(dest, "logo.png"), optimize=True)
    made.append("logo.png")
    for k, img in nine_slice().items():
        img.save(os.path.join(dest, f"select_{k}.png"))
        made.append(f"select_{k}.png")
    if fonts:
        made += make_grub_fonts(dest)
    return made
