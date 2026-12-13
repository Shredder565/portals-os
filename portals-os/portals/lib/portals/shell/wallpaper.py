"""The desktop wallpaper: the Portals Autumn wallpaper package of the
look-and-feel (contents/defaults: [Wallpaper] Image=PortalsAutumn, drawn
at install time into /usr/share/wallpapers/PortalsAutumn).

The package only has a 3840x2160 picture; decoding that for every start
would cost ~35 MB for a moment, so a copy scaled to each screen's size is
kept in ~/.cache/portals/shell/ and used from then on. A screen can have a
picture of its own (config desktop.wallpapers, see config.py).
"""
import glob
import os
import re

PACKAGE = "/usr/share/wallpapers/PortalsAutumn"


def dark_scheme(env=None):
    """The light/dark Portals colours ([General] ColorScheme in kdeglobals)."""
    env = os.environ if env is None else env
    cfg = os.path.join(env.get("XDG_CONFIG_HOME") or os.path.join(env.get("HOME", ""), ".config"), "kdeglobals")
    try:
        with open(cfg, encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError:
        return True          # the shell itself is dark
    m = re.search(r"^\[General\][^\[]*?^ColorScheme=(.*)$", text, re.M | re.S)
    return bool(m and "dark" in m.group(1).lower())


def source_image(package=None, dark=True):
    package = package or os.environ.get("PORTALS_WALLPAPER") or PACKAGE
    if os.path.isfile(package):
        return package
    folders = ["images_dark", "images"] if dark else ["images", "images_dark"]
    for folder in folders:
        best, area = None, -1
        for p in glob.glob(os.path.join(package, "contents", folder, "*")):
            m = re.match(r"(\d+)x(\d+)\.(png|jpe?g|webp)$", os.path.basename(p))
            if m and int(m.group(1)) * int(m.group(2)) > area:
                best, area = p, int(m.group(1)) * int(m.group(2))
        if best:
            return best
    return ""


def cache_dir(env=None):
    env = os.environ if env is None else env
    base = env.get("XDG_CACHE_HOME") or os.path.join(env.get("HOME", os.path.expanduser("~")), ".cache")
    return os.path.join(base, "portals", "shell")


def scaled(width, height, package=None, dark=None, env=None):
    """file:// URL of the wallpaper scaled to cover width x height ("" if none)."""
    from PySide6.QtCore import QSize, Qt
    from PySide6.QtGui import QImageReader
    dark = dark_scheme(env) if dark is None else dark
    src = source_image(package, dark)
    if not src:
        return ""
    try:
        st = os.stat(src)
    except OSError:
        return ""
    import zlib
    tag = f"{zlib.crc32(src.encode()):08x}-{width}x{height}"
    out = os.path.join(cache_dir(env), f"wallpaper-{tag}-{int(st.st_mtime)}-{st.st_size}"
                                       f"{'-dark' if dark else ''}.png")
    if os.path.exists(out):
        return "file://" + out
    reader = QImageReader(src)
    size = reader.size()
    if size.isValid() and width > 0 and height > 0:
        size.scale(QSize(width, height), Qt.KeepAspectRatioByExpanding)
        reader.setScaledSize(size)
    img = reader.read()
    if img.isNull():
        return "file://" + src
    try:
        os.makedirs(os.path.dirname(out), exist_ok=True)
        # older copies of this picture at this size (one per screen size is
        # kept: several screens, several sizes); copies in the pre-screen format
        d = os.path.dirname(out)
        legacy = [p for p in glob.glob(os.path.join(d, "wallpaper-*.png"))
                  if re.match(r"wallpaper-\d+x\d+-\d+-\d+(-dark)?\.png$", os.path.basename(p))]
        for old in glob.glob(os.path.join(d, f"wallpaper-{tag}-*.png")) + legacy:
            os.remove(old)
        tmp = out + ".tmp.png"
        if img.save(tmp, "PNG", 50):
            os.replace(tmp, out)
            return "file://" + out
    except OSError:
        pass
    return "file://" + src
