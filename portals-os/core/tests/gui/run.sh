#!/usr/bin/env bash
# run.sh [SCRATCH_DIR] - GUI tests of Portals Core in QEMU.
#   1. copies core/ to SCRATCH_DIR (default /tmp/gui-build) and applies the
#      core-side integration there (hookup.py) - the real tree is not touched;
#   2. builds it (build.sh) and the GUI test programs (tests/gui/*.c, -mwindows);
#   3. makes a disk image whose STARTUP.TXT runs "desktop";
#   4. drives it with gui-test.py (mouse, keyboard, screenshots, serial log).
# Screenshots: SCRATCH_DIR/core/out/gui/*.png; serial log: .../out/gui/serial.log
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
S=${1:-/tmp/gui-build}
CC=${CC:-x86_64-w64-mingw32-gcc}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}

# host unit test of the TrueType rasteriser against FreeType (Pillow) and fontTools (a few seconds; skipped without them)
echo "== ttftest (host)"
if ! python3 "$here/font/ttftest.py" > "/tmp/ttftest-$$.log" 2>&1; then cat "/tmp/ttftest-$$.log"; echo "FAIL ttftest (the TrueType rasteriser)"; exit 1; fi
grep -E "^(SKIP|== ttftest)" "/tmp/ttftest-$$.log" | sed 's/^/   /'; rm -f "/tmp/ttftest-$$.log"

# text shaping and the bidirectional algorithm against HarfBuzz and the Unicode test files (skipped parts without them)
echo "== shapetest (host)"
if ! python3 "$here/font/shapetest.py" > "/tmp/shapetest-$$.log" 2>&1; then cat "/tmp/shapetest-$$.log"; echo "FAIL shapetest (bidi, shaping)"; exit 1; fi
cut -c1-200 "/tmp/shapetest-$$.log" | sed 's/^/   /'; rm -f "/tmp/shapetest-$$.log"

# DirectWrite's font reader (win32/dwrite) against FreeType, and damaged fonts under the sanitizers
echo "== dwritetest (host)"
python3 -I "$here/font/dwritetest.py" | sed 's/^/   /' || { echo "FAIL dwritetest"; exit 1; }

# The rectangle lists of clip and update regions, against bitmaps; the PNG reader of icons, against pictures made in Python. Both under the sanitizers.
echo "== regiontest, pngtest (host)"
x=$(mktemp -d /tmp/regiontest-XXXXXX)
gcc -std=gnu11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -o "$x/t" "$here/regiontest.c" && "$x/t" | sed 's/^/   /' || { echo "FAIL regiontest"; rm -rf "$x"; exit 1; }
rm -rf "$x"
python3 -I "$here/pngtest.py" | sed 's/^/   /' || { echo "FAIL pngtest"; exit 1; }

rm -rf "$S"; mkdir -p "$S"
cp -r "$core" "$S/core"
rm -rf "$S/core/out"
python3 "$here/hookup.py" "$S/core"
(cd "$S/core" && STRICT_EXTERNAL=1 ./build.sh | grep -v "^   [a-z]*\.exe:")

O="$S/core/out"
mkdir -p "$O/gui/apps"
echo "== building GUI test programs"
for src in "$here"/*.c; do
    name=$(basename "$src" .c)
    extra=()
    if [ -f "$here/$name.rc" ]; then              # resources (gres.rc): windres, icons/bitmaps drawn by mkres.py
        mkdir -p "$O/gui/res"
        python3 "$here/mkres.py" "$O/gui/res"
        ${WINDRES:-x86_64-w64-mingw32-windres} -I "$here" -I "$O/gui/res" "$here/$name.rc" -O coff -o "$O/gui/res/$name.res.o"
        extra=("$O/gui/res/$name.res.o" -lversion)
    fi
    "$CC" -O2 -s -mwindows -I"$here" -o "$O/gui/apps/$name.exe" "$src" "${extra[@]}" -lcomctl32 -lcomdlg32 -lshell32 -lole32 -luuid -lusp10
    echo "   $name.exe: $(stat -c %s "$O/gui/apps/$name.exe") bytes"
done

echo "== building the GUI test image"
img="$O/gui/esp.img"
rm -f "$img"; truncate -s 32M "$img"
mformat -i "$img" -T 65536 -h 64 -s 32 -v PORTALS ::
mmd -i "$img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
mcopy -i "$img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$img" "$O"/apps/hello.exe "$O"/gui/apps/*.exe ::/PORTALS/APPS/
mcopy -i "$img" "$here/STARTUP-GUI.TXT" ::/PORTALS/STARTUP.TXT
if ls "$O"/fonts/*.ttf >/dev/null 2>&1; then                 # TrueType fonts (build.sh: win32/gui/font/mkfonts.py)
    mmd -i "$img" ::/PORTALS/FONTS
    mcopy -i "$img" "$O"/fonts/* ::/PORTALS/FONTS/
fi
python3 "$S/core/tools/mkgpt.py" "$O/gui/portals-gui-test.img" "$img"
rm -f "$img"

VARS=$(mktemp /tmp/portals-gui-vars.XXXXXX)
cp "$OVMF_VARS" "$VARS"
trap 'rm -f "$VARS"' EXIT
echo "== running the desktop in QEMU"
start=$(date +%s)
rc=0
timeout --kill-after=10 900 python3 "$here/gui-test.py" --img "$O/gui/portals-gui-test.img" --code "$OVMF_CODE" \
    --vars "$VARS" --log "$O/gui/serial.log" --out "$O/gui" --timeout 840 --extra "${QEMU_EXTRA:-}" --only "${GUI_ONLY:-}" || rc=$?
echo "   finished in $(( $(date +%s) - start ))s; screenshots in $O/gui"
exit $rc
