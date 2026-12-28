#!/usr/bin/env bash
# mkbootmenu.sh - draws the pictures and fonts of the ISO's start menu (GRUB on UEFI, vesamenu on old BIOS PCs) into
# config/includes.binary. The results are in the repository; run this only to change the design. Needs rsvg-convert,
# grub-mkfont, python3-pil, Liberation Sans. The menu itself: config/hooks/normal/9090-portals-bootmenu.hook.binary.
set -euo pipefail
cd "$(dirname "$0")/.."
G=config/includes.binary/boot/grub/portals; S=config/includes.binary/isolinux; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$G/icons" "$S"
logo='<rect x="2" y="2" width="60" height="60" rx="14" fill="url(#tile)"/><path d="M20 50V28a12 12 0 0 1 24 0V50Z" fill="#FFF4E6"/><path d="M26 50V30a6 6 0 0 1 12 0V50Z" fill="#7A3E12"/>'
defs='<defs><linearGradient id="tile" x1="0" y1="0" x2="1" y2="1"><stop offset="0" stop-color="#F59A45"/><stop offset="1" stop-color="#D9640F"/></linearGradient>
<radialGradient id="glow" cx=".5" cy="1.05" r=".85"><stop offset="0" stop-color="#8A4513"/><stop offset=".45" stop-color="#4A2614"/><stop offset="1" stop-color="#1A110C"/></radialGradient></defs>'
# picture W H LOGO_Y LOGO_SIZE TEXT_SIZE: the glow and the rings of the desktop's wallpaper, the logo and the name
picture() {
    local w=$1 h=$2 y=$3 s=$4 t=$5
    cat <<SVG
<svg xmlns="http://www.w3.org/2000/svg" width="$w" height="$h" viewBox="0 0 $w $h">$defs
<rect width="$w" height="$h" fill="url(#glow)"/>
<g fill="none" stroke="#F0A050" stroke-width="$((h / 360 + 1))"><ellipse cx="$((w / 2))" cy="$((h * 118 / 100))" rx="$((w * 52 / 100))" ry="$((h * 66 / 100))" opacity=".16"/><ellipse cx="$((w / 2))" cy="$((h * 118 / 100))" rx="$((w * 38 / 100))" ry="$((h * 50 / 100))" opacity=".24"/></g>
<g transform="translate($((w / 2 - s / 2)) $y) scale($(python3 -c "print($s/64)"))">$logo</g>
<text x="$((w / 2))" y="$((y + s + t + t / 3))" text-anchor="middle" font-family="Liberation Sans" font-size="$t" fill="#FFF4E6">Portals</text>
</svg>
SVG
}
picture 1920 1080 150 150 64 > "$T/bg.svg"; rsvg-convert "$T/bg.svg" -o "$T/bg.png"
picture 640 480 40 72 30 > "$T/bios.svg"; rsvg-convert "$T/bios.svg" -o "$T/bios.png"
python3 - "$T" "$G" "$S" <<'PY'
import sys
from PIL import Image, ImageDraw
t, g, s = sys.argv[1:]
Image.open(t + "/bg.png").convert("RGB").save(g + "/background.png")
Image.open(t + "/bios.png").convert("RGB").save(s + "/portals.png")
def nine(name, fill, edge, r=10, k=4):                 # GRUB's styled box: name_{nw,n,ne,w,c,e,sw,s,se}.png
    n = 3 * r
    im = Image.new("RGBA", (n * k, n * k))
    ImageDraw.Draw(im).rounded_rectangle((0, 0, n * k - 1, n * k - 1), r * k, fill=fill, outline=edge, width=k + k // 2)
    im = im.resize((n, n), Image.LANCZOS)
    for j, y in enumerate("n s".split() and ["n", "", "s"]):
        for i, x in enumerate(["w", "", "e"]):
            im.crop((i * r, j * r, i * r + r, j * r + r)).save("%s/%s_%s.png" % (g, name, (y + x) or "c"))
nine("select", (240, 122, 32, 70), (245, 154, 69, 255))
nine("item", (255, 244, 230, 14), (255, 244, 230, 22))  # the same box, faint: all rows are equally high
PY
icon() { printf '<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">%s%s</svg>' "$defs" "$2" > "$T/i.svg"; rsvg-convert -w 32 -h 32 "$T/i.svg" -o "$G/icons/$1.png"; }
line='fill="none" stroke="#F5C9A0" stroke-width="5" stroke-linecap="round" stroke-linejoin="round"'
icon portals "$logo"
icon safe "<path d=\"M32 8 L52 15 V31 C52 44 43 52 32 57 C21 52 12 44 12 31 V15 Z M23 32 L30 39 L42 25\" $line/>"
icon core "<rect x=\"16\" y=\"16\" width=\"32\" height=\"32\" rx=\"6\" $line/><path d=\"M26 16V7M38 16V7M26 57V48M38 57V48M16 26H7M16 38H7M57 26H48M57 38H48\" $line/><rect x=\"27\" y=\"27\" width=\"10\" height=\"10\" rx=\"2\" fill=\"#F07A20\"/>"
icon tools "<path d=\"M8 18H34M46 18H56M8 32H16M28 32H56M8 46H36M48 46H56\" $line/><circle cx=\"40\" cy=\"18\" r=\"6\" $line/><circle cx=\"22\" cy=\"32\" r=\"6\" $line/><circle cx=\"42\" cy=\"46\" r=\"6\" $line/>"
F=$(fc-match -f '%{file}' 'Liberation Sans:style=Regular')
for z in 16 22; do grub-mkfont -s $z -r 0x20-0x17F,0x2013-0x2026,0x2190-0x2193 -n "Portals" -o "$G/portals-$z.pf2" "$F"; done
