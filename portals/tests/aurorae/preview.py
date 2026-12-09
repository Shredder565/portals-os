#!/usr/bin/env python3
"""Validate the Portals Aurorae themes and render preview PNGs.

    python3 tests/aurorae/preview.py          # validate + render
    python3 tests/aurorae/preview.py --check  # validate only

Writes tests/aurorae/screens/light.png and dark.png. The renderer mimics what
KWin's aurorae.qml does with the theme: a 9-slice KSvg FrameSvg for the
decoration (margins = element sizes, edges stretched) and one FrameSvg per
button whose "<state>-center" element is stretched over the button.
Needs PySide6 (pip install --break-system-packages PySide6).
"""
import configparser
import os
import sys
import xml.etree.ElementTree as ET

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
THEMES_DIR = os.path.join(ROOT, "share", "aurorae", "themes")
SCREENS = os.path.join(HERE, "screens")

THEMES = {"Portals": "light", "PortalsDark": "dark"}
SLICES = ["topleft", "top", "topright", "left", "center", "right",
          "bottomleft", "bottom", "bottomright"]
REQUIRED_BUTTONS = ["close", "minimize", "maximize", "restore"]
OPTIONAL_BUTTONS = ["help", "alldesktops", "keepabove", "keepbelow", "shade", "appmenu"]
BUTTON_STATES = ["active", "hover", "pressed", "inactive"]
GENERAL_KEYS = ["ActiveTextColor", "InactiveTextColor", "TitleAlignment",
                "TitleVerticalAlignment", "Shadow"]
LAYOUT_KEYS = ["BorderLeft", "BorderRight", "BorderBottom", "TitleHeight",
               "TitleEdgeTop", "TitleEdgeBottom", "TitleEdgeLeft", "TitleEdgeRight",
               "TitleBorderLeft", "TitleBorderRight", "ButtonWidth", "ButtonHeight",
               "ButtonSpacing", "ButtonMarginTop", "ExplicitButtonSpacer",
               "PaddingTop", "PaddingBottom", "PaddingLeft", "PaddingRight"]
SVG_NS = "{http://www.w3.org/2000/svg}"

errors = []


def fail(msg):
    errors.append(msg)
    print("FAIL:", msg)


def svg_ids(path):
    try:
        tree = ET.parse(path)
    except ET.ParseError as e:
        fail(f"{path}: XML parse error: {e}")
        return set()
    if tree.getroot().tag != SVG_NS + "svg":
        fail(f"{path}: root element is not <svg>")
    return {el.get("id") for el in tree.iter() if el.get("id")}


def read_rc(path):
    cp = configparser.ConfigParser(interpolation=None)
    cp.optionxform = str
    cp.read(path, encoding="utf-8")
    return cp


def validate(theme):
    d = os.path.join(THEMES_DIR, theme)
    # metadata.desktop (what ThemeProvider::findAllSvgThemes() scans for)
    md = read_rc(os.path.join(d, "metadata.desktop"))
    if not md.has_section("Desktop Entry"):
        fail(f"{theme}: metadata.desktop lacks [Desktop Entry]")
    else:
        e = md["Desktop Entry"]
        if e.get("X-KDE-PluginInfo-Name") != theme:
            fail(f"{theme}: X-KDE-PluginInfo-Name != folder name")
        if not e.get("Name"):
            fail(f"{theme}: metadata.desktop has no Name")
    # <Theme>rc (Helper::component() requires it to exist)
    rcpath = os.path.join(d, theme + "rc")
    if not os.path.exists(rcpath):
        fail(f"{theme}: missing {theme}rc")
    rc = read_rc(rcpath)
    for grp, keys in (("General", GENERAL_KEYS), ("Layout", LAYOUT_KEYS)):
        if not rc.has_section(grp):
            fail(f"{theme}rc: missing [{grp}]")
            continue
        for k in keys:
            if k not in rc[grp]:
                fail(f"{theme}rc: [{grp}] missing {k}")
    for k in ("ActiveTextColor", "InactiveTextColor"):
        v = rc["General"].get(k, "")
        parts = v.split(",")
        if len(parts) != 3 or not all(p.strip().isdigit() and 0 <= int(p) <= 255 for p in parts):
            fail(f"{theme}rc: {k}={v!r} is not r,g,b")

    # decoration.svg
    ids = svg_ids(os.path.join(d, "decoration.svg"))
    for prefix in ("decoration", "decoration-inactive"):
        for s in SLICES:
            if f"{prefix}-{s}" not in ids:
                fail(f"{theme}/decoration.svg: missing {prefix}-{s}")
    # buttons
    for b in REQUIRED_BUTTONS + OPTIONAL_BUTTONS:
        path = os.path.join(d, b + ".svg")
        if not os.path.exists(path):
            if b in REQUIRED_BUTTONS:
                fail(f"{theme}: missing {b}.svg")
            continue
        ids = svg_ids(path)
        for st in BUTTON_STATES:
            if f"{st}-center" not in ids:
                fail(f"{theme}/{b}.svg: missing {st}-center")
    return rc


# ---------------------------------------------------------------- rendering ---
def render(theme, rc, out_png):
    from PySide6.QtCore import QRectF, Qt, QPointF
    from PySide6.QtGui import QColor, QFont, QImage, QPainter, QPainterPath
    from PySide6.QtSvg import QSvgRenderer

    d = os.path.join(THEMES_DIR, theme)
    L = rc["Layout"]
    G = rc["General"]
    iv = lambda k: int(L[k])
    pad = dict(l=iv("PaddingLeft"), r=iv("PaddingRight"), t=iv("PaddingTop"), b=iv("PaddingBottom"))
    border = max(4, min(6, iv("BorderLeft")))  # KWin clamps to [4,6] at "Normal"
    title_h = max(iv("TitleHeight"), iv("ButtonHeight") + iv("ButtonMarginTop")) + iv("TitleEdgeTop") + iv("TitleEdgeBottom")
    bw, bh = iv("ButtonWidth"), iv("ButtonHeight")
    col = lambda k: QColor(*[int(x) for x in G[k].split(",")])
    dark = theme.endswith("Dark")

    deco = QSvgRenderer(os.path.join(d, "decoration.svg"))
    assert deco.isValid(), "decoration.svg invalid for QtSvg"
    btn = {b: QSvgRenderer(os.path.join(d, b + ".svg")) for b in REQUIRED_BUTTONS}
    for b, r in btn.items():
        assert r.isValid(), f"{b}.svg invalid for QtSvg"
        for st in BUTTON_STATES:
            rect = r.boundsOnElement(f"{st}-center")
            if (round(rect.width()), round(rect.height())) != (bw, bh):
                fail(f"{theme}/{b}.svg {st}-center bounds {rect.width()}x{rect.height()} != {bw}x{bh}")

    def sz(prefix, s):
        return deco.boundsOnElement(f"{prefix}-{s}").size()

    for prefix in ("decoration", "decoration-inactive"):
        for s in SLICES:
            b = deco.boundsOnElement(f"{prefix}-{s}")
            if any(abs(v - round(v)) > 1e-6 for v in (b.x(), b.y(), b.width(), b.height())):
                # KSvg uses these bounds as frame margins; fractions (e.g. from
                # strokes poking out) cause seams between slices
                fail(f"{theme}: {prefix}-{s} has fractional bounds {b}")
        lw, rw = sz(prefix, "left").width(), sz(prefix, "right").width()
        th, bth = sz(prefix, "top").height(), sz(prefix, "bottom").height()
        for s, w, h in (("topleft", lw, th), ("topright", rw, th),
                        ("bottomleft", lw, bth), ("bottomright", rw, bth)):
            e = sz(prefix, s)
            if round(e.width()) != round(w) or round(e.height()) != round(h):
                fail(f"{theme}: {prefix}-{s} is {e.width()}x{e.height()}, expected {w}x{h}")
        if round(th) != pad["t"] + title_h:
            fail(f"{theme}: {prefix}-top height {th} != PaddingTop+title {pad['t'] + title_h}")

    def frame(p, prefix, rect, borders=True):
        if not borders:  # maximized: NoBorder -> only the centre, stretched
            deco.render(p, f"{prefix}-center", rect)
            return
        lw = sz(prefix, "left").width(); rw = sz(prefix, "right").width()
        th = sz(prefix, "top").height(); bth = sz(prefix, "bottom").height()
        x0, y0, x1, y1 = rect.left(), rect.top(), rect.right(), rect.bottom()
        xs = [(x0, lw), (x0 + lw, rect.width() - lw - rw), (x1 - rw, rw)]
        ys = [(y0, th), (y0 + th, rect.height() - th - bth), (y1 - bth, bth)]
        for i, s in enumerate(SLICES):
            x, w = xs[i % 3]; y, h = ys[i // 3]
            deco.render(p, f"{prefix}-{s}", QRectF(x, y, w, h))

    WIN_W, CLIENT_H = 620, 56
    scenes = [
        ("Active", True, {}, False),
        ("Active - hover minimize, pressed maximize", True, {"minimize": "hover", "maximize": "pressed"}, False),
        ("Active - hover close", True, {"close": "hover"}, False),
        ("Active - pressed close", True, {"close": "pressed"}, False),
        ("Inactive", False, {}, False),
        ("Inactive - hover close / minimize", False, {"close": "hover", "minimize": "hover"}, False),
        ("Maximized (restore glyph), active", True, {"maximize": "hover"}, True),
    ]
    win_h = title_h + CLIENT_H + border
    gap = 6
    zoom_h = 2 * (pad["t"] + title_h + 24) + 30
    W = WIN_W + pad["l"] + pad["r"] + 40
    H = len(scenes) * (win_h + pad["t"] + pad["b"] + gap) + zoom_h + 40
    img = QImage(W, H, QImage.Format_ARGB32_Premultiplied)
    img.fill(QColor("#7d8a8f") if not dark else QColor("#1d2326"))
    p = QPainter(img)
    p.setRenderHint(QPainter.Antialiasing)
    font = QFont("Noto Sans", 10)
    font.setPixelSize(13)

    y = 20
    shots = []
    for label, active, states, maximized in scenes:
        prefix = "decoration" if active else "decoration-inactive"
        ox = 20
        if maximized:
            outer = QRectF(ox + pad["l"], y + pad["t"], WIN_W, title_h + CLIENT_H)
            win = outer
            frame(p, prefix, outer, borders=False)
            client = QRectF(outer.left(), outer.top() + title_h, outer.width(), CLIENT_H)
        else:
            full = QRectF(ox, y, WIN_W + pad["l"] + pad["r"], win_h + pad["t"] + pad["b"])
            frame(p, prefix, full)
            win = full.adjusted(pad["l"], pad["t"], -pad["r"], -pad["b"])
            client = QRectF(win.left() + border, win.top() + title_h,
                            win.width() - 2 * border, CLIENT_H)
        # client contents
        p.fillRect(client, QColor("#FBF6F0") if not dark else QColor("#22170F"))
        p.setPen(QColor("#8a735e"))
        p.setFont(font)
        p.drawText(client.adjusted(12, 0, 0, 0), Qt.AlignVCenter | Qt.AlignLeft, label)
        # buttons: right group "IAX", flush with the outer window edge
        bx = win.right() + 1 - iv("TitleEdgeRight")
        for b in ("close", "maximize", "minimize"):
            bx -= bw
            name = "restore" if (b == "maximize" and maximized) else b
            st = states.get(b, "active" if active else "inactive")
            if not active and st == "hover":
                st = "hover-inactive" if btn[name].elementExists("hover-inactive-center") else "hover"
            btn[name].render(p, f"{st}-center", QRectF(bx, win.top() + iv("ButtonMarginTop"), bw, bh))
            bx -= iv("ButtonSpacing")
        # left group "M": app icon in a ButtonWidthMenu x ButtonHeight box
        ix = win.left() + iv("TitleEdgeLeft")
        iw = iv("ButtonWidthMenu")
        icon = QRectF(ix, win.top() + (bh - iw) / 2, iw, iw)
        path = QPainterPath(); path.addRoundedRect(icon, 3, 3)
        p.fillPath(path, QColor("#C8642D"))
        p.fillRect(icon.adjusted(4, 4, -4, -4), QColor("#F6E3C8"))
        # caption
        tx = ix + iw + iv("TitleBorderLeft")
        p.setPen(col("ActiveTextColor") if active else col("InactiveTextColor"))
        p.drawText(QRectF(tx, win.top(), bx - tx, title_h), Qt.AlignVCenter | Qt.AlignLeft,
                   "Documents - Portals Files")
        shots.append(win)
        y += win_h + pad["t"] + pad["b"] + gap

    # 2x zoom of the top-right corner of the "hover close" window
    src = shots[2]
    crop = img.copy(int(src.right() - 110), int(src.top() - pad["t"]), 110 + pad["r"] + 4, pad["t"] + title_h + 24)
    p.drawText(QRectF(20, y, 600, 16), Qt.AlignLeft, "2x: top-right corner (close hover) | bottom-left corner")
    p.drawImage(QRectF(20, y + 18, crop.width() * 2, crop.height() * 2), crop)
    s0 = shots[0]
    crop2 = img.copy(int(s0.left() - pad["l"]), int(s0.bottom() - 30), 100, 30 + pad["b"])
    p.drawImage(QRectF(40 + crop.width() * 2, y + 18, crop2.width() * 2, crop2.height() * 2), crop2)
    p.end()
    os.makedirs(os.path.dirname(out_png), exist_ok=True)
    img.save(out_png)
    print("wrote", out_png)


def main(argv):
    rcs = {t: validate(t) for t in THEMES}
    if "--check" not in argv:
        from PySide6.QtGui import QGuiApplication
        os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
        app = QGuiApplication.instance() or QGuiApplication([])  # noqa: F841 (fonts)
        for t, name in THEMES.items():
            render(t, rcs[t], os.path.join(SCREENS, name + ".png"))
    if errors:
        print(f"{len(errors)} problem(s)")
        return 1
    print("OK: all theme files valid")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
