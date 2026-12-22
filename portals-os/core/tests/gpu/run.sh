#!/usr/bin/env bash
# run.sh [SCRATCH_DIR] - display driver tests of Portals Core in QEMU (OVMF, no KVM).
#   1. copies core/ to SCRATCH_DIR (default /tmp/gpu-build), applies the GUI
#      integration (tests/gui/hookup.py) and builds it there;
#   2. builds display.exe (tests/gpu/display.c) and the GUI test programs;
#   3. runs gpu-test.py once per adapter: virtio-gpu, std VGA (Bochs DISPI),
#      VMware SVGA II, plain GOP (ramfb) - ADAPTERS="virtio std" to choose;
#   4. runs the GUI test suite (tests/gui/gui-test.py) on virtio-gpu
#      (GUI_SUITE=0 to leave it out).
# Screenshots and serial logs: SCRATCH_DIR/core/out/gpu/<adapter>/
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
S=${1:-/tmp/gpu-build}
CC=${CC:-x86_64-w64-mingw32-gcc}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
ADAPTERS=${ADAPTERS:-virtio std vmware gop}

rm -rf "$S"; mkdir -p "$S"
cp -r "$core" "$S/core"
rm -rf "$S/core/out"
python3 "$core/tests/gui/hookup.py" "$S/core" >/dev/null
# Other parts of Portals may be in the middle of a change: build.sh leaves out
# what does not compile; the display drivers and the GUI must be in.
# Only the kernel (BOOTX64.EFI) is needed here: a later step of build.sh that
# fails (another part's test programs) does not stop these tests.
blog=$( (cd "$S/core" && ./build.sh) 2>&1 ) || {
    if ! echo "$blog" | grep -q "BOOTX64.EFI: "; then echo "$blog" | tail -20; exit 1; fi
    echo "   (build.sh failed after the kernel was built: $(echo "$blog" | grep -m1 -o 'error: .*' | cut -c1-80); going on)"; }
echo "$blog" | grep -E "^   [!+]|BOOTX64|portals.dll:" || true
if echo "$blog" | grep -qE "! (drivers/gpu|win32/gui)|core alone|win32/\*/user failed"; then
    echo "run.sh: the display drivers or the GUI did not build"; exit 1
fi

O="$S/core/out"
mkdir -p "$O/gpu/apps"
echo "== building display.exe and the GUI test programs"
mkdir -p "$O/gpu/res"
for src in "$here"/display.c "$core"/tests/gui/*.c; do
    name=$(basename "$src" .c)
    extra=()
    if [ -f "$core/tests/gui/$name.rc" ] && [ "$src" != "$here/display.c" ]; then   # resources, as tests/gui/run.sh does
        [ -f "$core/tests/gui/mkres.py" ] && python3 "$core/tests/gui/mkres.py" "$O/gpu/res" >/dev/null
        ${WINDRES:-x86_64-w64-mingw32-windres} -I "$core/tests/gui" -I "$O/gpu/res" "$core/tests/gui/$name.rc" -O coff -o "$O/gpu/res/$name.res.o"
        extra=("$O/gpu/res/$name.res.o" -lversion)
    fi
    "$CC" -O2 -s -mwindows -I"$core/tests/gui" -o "$O/gpu/apps/$name.exe" "$src" "${extra[@]}" -lcomctl32 -lcomdlg32 -lshell32 -lole32 -luuid
done
echo "   display.exe: $(stat -c %s "$O/gpu/apps/display.exe") bytes"

mkimg() {   # mkimg IMAGE STARTUP
    local esp="$O/gpu/esp.img"
    rm -f "$esp"; truncate -s 32M "$esp"
    mformat -i "$esp" -T 65536 -h 64 -s 32 -v PORTALS ::
    mmd -i "$esp" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
    mcopy -i "$esp" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
    mcopy -i "$esp" "$O"/gpu/apps/*.exe ::/PORTALS/APPS/
    mcopy -i "$esp" "$2" ::/PORTALS/STARTUP.TXT
    if ls "$O"/fonts/*.ttf >/dev/null 2>&1; then                 # TrueType fonts, as tests/gui/run.sh does
        mmd -i "$esp" ::/PORTALS/FONTS
        mcopy -i "$esp" "$O"/fonts/* ::/PORTALS/FONTS/
    fi
    python3 "$S/core/tools/mkgpt.py" "$1" "$esp"
    rm -f "$esp"
}
mkimg "$O/gpu/portals-gpu-test.img" "$here/STARTUP-GPU.TXT"
mkimg "$O/gpu/portals-gui-sw.img" "$here/STARTUP-GUI-SW.TXT"

VARS=$(mktemp /tmp/portals-gpu-vars.XXXXXX)
trap 'rm -f "$VARS"' EXIT
rc=0
for ad in $ADAPTERS; do
    cp "$OVMF_VARS" "$VARS"
    echo "== $ad"
    start=$(date +%s)
    timeout --kill-after=10 960 python3 "$here/gpu-test.py" --img "$O/gpu/portals-gpu-test.img" --code "$OVMF_CODE" \
        --vars "$VARS" --out "$O/gpu" --adapter "$ad" --timeout 900 --extra "${QEMU_EXTRA:-}" || rc=1
    echo "   finished in $(( $(date +%s) - start ))s; screenshots in $O/gpu/$ad"
done

if [ "${GUI_SUITE:-1}" = 1 ]; then
    cp "$OVMF_VARS" "$VARS"
    echo "== the GUI test suite on virtio-gpu (-vga none -device virtio-gpu-pci)"
    start=$(date +%s)
    mkdir -p "$O/gpu/gui-suite"
    timeout --kill-after=10 900 python3 "$core/tests/gui/gui-test.py" --img "$O/gpu/portals-gui-sw.img" --code "$OVMF_CODE" \
        --vars "$VARS" --log "$O/gpu/gui-suite/serial.log" --out "$O/gpu/gui-suite" --timeout 840 \
        --extra "-vga none -device virtio-gpu-pci ${QEMU_EXTRA:-}" || rc=1
    echo "   finished in $(( $(date +%s) - start ))s; screenshots in $O/gpu/gui-suite"
fi
exit $rc
