#!/usr/bin/python3
"""Generate the Portals Autumn KDE color schemes (light and dark).

Pumpkin orange accent on fall-leaf browns. Run from the repo root; writes
config/includes.chroot/usr/share/color-schemes/PortalsAutumn{Light,Dark}.colors
"""
import os

OUT = "config/includes.chroot/usr/share/color-schemes"

PALETTES = {
    "Light": dict(
        name="Portals Autumn Light",
        window="246,238,227", window_alt="239,227,211",
        view="255,250,243", view_alt="248,240,229",
        button="238,224,205", button_alt="230,213,190",
        header="233,215,192", header_inactive="240,228,212",
        tooltip="59,39,23", tooltip_text="250,240,228",
        complementary="58,38,24", complementary_alt="74,50,32", complementary_text="246,232,214",
        text="59,39,23", inactive="122,92,67", link="184,84,10", visited="139,69,19",
        negative="178,34,34", neutral="201,122,0", positive="85,121,38",
        accent="232,115,26", accent_hover="242,140,56", selection_text="255,255,255",
    ),
    "Dark": dict(
        name="Portals Autumn Dark",
        window="43,29,20", window_alt="51,35,25",
        view="34,23,15", view_alt="42,29,20",
        button="58,40,27", button_alt="66,46,31",
        header="51,35,26", header_inactive="43,29,20",
        tooltip="30,20,13", tooltip_text="243,230,214",
        complementary="26,17,11", complementary_alt="36,24,16", complementary_text="243,230,214",
        text="243,230,214", inactive="183,156,130", link="245,155,80", visited="214,140,90",
        negative="232,92,82", neutral="242,180,60", positive="150,190,90",
        accent="242,140,56", accent_hover="248,166,98", selection_text="30,20,12",
    ),
}


def section(name, bg, bg_alt, fg, p):
    return f"""[Colors:{name}]
BackgroundAlternate={bg_alt}
BackgroundNormal={bg}
DecorationFocus={p['accent']}
DecorationHover={p['accent_hover']}
ForegroundActive={p['accent']}
ForegroundInactive={p['inactive'] if fg == p['text'] else fg}
ForegroundLink={p['link']}
ForegroundNegative={p['negative']}
ForegroundNeutral={p['neutral']}
ForegroundNormal={fg}
ForegroundPositive={p['positive']}
ForegroundVisited={p['visited']}

"""


def scheme(variant, p):
    out = f"""[ColorEffects:Disabled]
Color=112,111,110
ColorAmount=0
ColorEffect=0
ContrastAmount=0.65
ContrastEffect=1
IntensityAmount=0.1
IntensityEffect=2

[ColorEffects:Inactive]
ChangeSelectionColor=true
Color=112,111,110
ColorAmount=0.025
ColorEffect=2
ContrastAmount=0.1
ContrastEffect=2
Enable=false
IntensityAmount=0
IntensityEffect=0

"""
    out += section("Button", p["button"], p["button_alt"], p["text"], p)
    out += section("Complementary", p["complementary"], p["complementary_alt"], p["complementary_text"], p)
    out += section("Header", p["header"], p["window_alt"], p["text"], p)
    out += section("Header][Inactive", p["header_inactive"], p["window_alt"], p["text"], p)
    out += section("Selection", p["accent"], p["accent_hover"], p["selection_text"], p)
    out += section("Tooltip", p["tooltip"], p["tooltip"], p["tooltip_text"], p)
    out += section("View", p["view"], p["view_alt"], p["text"], p)
    out += section("Window", p["window"], p["window_alt"], p["text"], p)
    out += f"""[General]
ColorScheme=PortalsAutumn{variant}
Name={p['name']}
shadeSortColumn=true

[KDE]
contrast=4

[WM]
activeBackground={p['header']}
activeBlend={p['text']}
activeForeground={p['text']}
inactiveBackground={p['header_inactive']}
inactiveBlend={p['inactive']}
inactiveForeground={p['inactive']}
"""
    return out


os.makedirs(OUT, exist_ok=True)
for variant, p in PALETTES.items():
    with open(f"{OUT}/PortalsAutumn{variant}.colors", "w") as f:
        f.write(scheme(variant, p))
print("ok")
