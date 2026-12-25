#!/usr/bin/env bash
# run.sh [SCRATCH_DIR] - the tests of Direct2D (d2d1.dll), DirectWrite's text layout (dwrite.dll) and WIC (windowscodecs.dll).
#   1. host: unit tests under the sanitizers - geometry, strokes and the rasteriser (unit/geomtest.cpp), line breaking
#      against Unicode's LineBreakTest.txt (texttest.cpp), the picture files (codectest.c, comparepng.py); then
#      apps/d2dtest.cpp under Wine's loader with OUR DLLs as native overrides (no Wine DLL of these runs; skipped without
#      Wine), and the demo's picture as SCRATCH/host/win/d2ddemo.png.
#   2. QEMU: copies core/ to SCRATCH_DIR (default /tmp/d2d-test), builds it, boots an image that runs d2dtest and d2ddemo
#      (an HWND target, a DXGI swap chain, a DC target) and checks them with d2d-test.py: the serial log and the pixels
#      of screenshots (SCRATCH/core/out/d2d/*.png).
# D2D_HOST_ONLY=1 / D2D_QEMU_ONLY=1 run one half. TIMEOUT: seconds for QEMU (default 900).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
S=${1:-/tmp/d2d-test}
CC=${CC:-x86_64-w64-mingw32-gcc}
CXX=${CXX:-x86_64-w64-mingw32-g++}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
rc=0
mkdir -p "$S"
apps() {     # apps OUT_DIR: the test programs
    "$CXX" -std=gnu++17 -O1 -s -static-libgcc -static-libstdc++ -w -o "$1/d2dtest.exe" "$here/apps/d2dtest.cpp" -ld2d1 -ldwrite -ld3d11 -ldxgi -lole32 -loleaut32 -luuid -lgdi32 -luser32 &&
    "$CXX" -std=gnu++17 -O2 -s -static-libgcc -static-libstdc++ -w -o "$1/d2ddemo.exe" "$here/apps/d2ddemo.cpp" -ld2d1 -ldwrite -ld3d11 -ldxgi -lole32 -luuid -lgdi32 -luser32
}

if [ "${D2D_QEMU_ONLY:-0}" != 1 ]; then
    echo "== d2d: unit tests (host)"
    H="$S/host"; rm -rf "$H"; mkdir -p "$H/png" "$H/win"
    SAN=(-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined)
    if g++ -std=gnu++17 "${SAN[@]}" -o "$H/geomtest" "$here/unit/geomtest.cpp" 2>"$H/build.log" &&
       g++ -std=gnu++17 "${SAN[@]}" -o "$H/texttest" "$here/unit/texttest.cpp" 2>>"$H/build.log" &&
       gcc -std=gnu11 "${SAN[@]}" -DPORTALS_PLAIN_DLL -o "$H/codectest" "$here/unit/codectest.c" "$core/win32/wincodec/codecs.c" "$core/win32/gui/user/png.c" "$core/win32/mf/user/jpegdec.c" "$core/net/http/inflate.c" 2>>"$H/build.log"; then
        "$H/geomtest" || rc=1
        "$H/texttest" "${LINEBREAKTEST:-/usr/share/unicode/auxiliary/LineBreakTest.txt}" || rc=1
        "$H/codectest" "$H/png" || rc=1
        python3 -I "$here/unit/comparepng.py" "$H/png" || rc=1
    else grep -m5 -E "error|undefined" "$H/build.log"; echo "FAIL d2d: the unit tests do not build"; rc=1; fi
    WINE=${WINE:-/usr/lib/wine/wine64}
    [ -x "$WINE" ] || WINE=$(command -v wine64 || command -v wine || true)
    if [ -n "$WINE" ]; then
        # our DLLs as build.sh makes them, in a copy of the tree
        rm -rf "$S/dlls"; mkdir -p "$S/dlls"; cp -r "$core/win32" "$core/net" "$core/src" "$S/dlls/"
        if (cd "$S/dlls" && OUT=out && mkdir -p out/system out/obj/d3d && export STRICT_EXTERNAL=1 &&
            { echo "set -euo pipefail; OUT=out; CC=$CC; CXX=$CXX"; sed -n '/^# ---- 3c.. Direct3D/,/^# ---- 3e\. /p' "$core/build.sh"; } > dlls.sh && bash dlls.sh) > "$H/dll.log" 2>&1 && apps "$H/win" 2>>"$H/dll.log"; then
            cp "$S/dlls/out/system/"{d2d1,dwrite,windowscodecs,d3d11,dxgi}.dll "$H/win/"; mkdir -p "$S/wine-home"
            W() { (cd "$H/win" && env -i HOME="$S/wine-home" PATH=/usr/bin:/bin D2D_HOST=1 WINEPREFIX="$S/wine" WINEDEBUG=-all WINEDLLOVERRIDES="d2d1,dwrite,windowscodecs,d3d11,dxgi=n" timeout 600 "$WINE" "$@" 2>&1); }
            W d2dtest.exe > "$H/d2dtest.log"; r=$?
            grep -a "D2DTEST FAIL" "$H/d2dtest.log"
            res=$(grep -a "D2DTEST RESULT" "$H/d2dtest.log" | tr -d '\r')
            if [ $r = 0 ] && [ -n "$res" ]; then echo "PASS d2d interfaces under Wine's loader, our DLLs: ${res#D2DTEST RESULT }"; else echo "FAIL d2d interfaces under Wine's loader: exit $r, ${res:-no result line} ($H/d2dtest.log)"; rc=1; fi
            if W d2ddemo.exe png > "$H/d2ddemo.log" && [ -s "$H/win/d2ddemo.png" ]; then echo "PASS d2d demo picture: $H/win/d2ddemo.png ($(grep -a -o '[0-9.]* ms for a frame' "$H/d2ddemo.log"))"; else echo "FAIL d2d demo picture ($H/d2ddemo.log)"; rc=1; fi
        else grep -m5 -E "error|undefined" "$H/dll.log"; echo "FAIL d2d: the DLLs or the test programs do not build ($H/dll.log)"; rc=1; fi
    else echo "SKIP d2d interfaces on the host: no Wine to load the Windows programs (they run in QEMU)"; fi
fi

if [ "${D2D_HOST_ONLY:-0}" != 1 ]; then
    echo "== d2d: building the tree and the test programs"
    rm -rf "$S/core"; mkdir -p "$S/core"; (cd "$core" && tar cf - --exclude=./out .) | tar xf - -C "$S/core"
    blog=$( (cd "$S/core" && ./build.sh) 2>&1 ) || {
        if ! echo "$blog" | grep -q "BOOTX64.EFI: "; then echo "$blog" | tail -20; echo "FAIL d2d: the tree does not build"; exit 1; fi
        echo "   (build.sh failed after the kernel was built: $(echo "$blog" | grep -m1 -o 'error: .*' | cut -c1-80); going on)"; }
    echo "$blog" | grep -E "^   [!]|BOOTX64|portals.dll:|d2d1.dll|dwrite.dll|windowscodecs.dll|d3d11.dll" || true
    O="$S/core/out"
    for f in d2d1 dwrite windowscodecs d3d11 dxgi; do [ -f "$O/system/$f.dll" ] || { echo "FAIL d2d: $f.dll did not build"; exit 1; }; done
    mkdir -p "$O/d2d/apps"
    apps "$O/d2d/apps" || { echo "FAIL d2d: the test programs do not compile"; exit 1; }
    esp="$O/d2d/esp.img"; rm -f "$esp"; truncate -s 32M "$esp"
    mformat -i "$esp" -T 65536 -h 64 -s 32 -v PORTALS ::
    mmd -i "$esp" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS ::/PORTALS/SYSTEM
    mcopy -i "$esp" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
    mcopy -i "$esp" "$O"/d2d/apps/*.exe ::/PORTALS/APPS/
    mcopy -i "$esp" "$O"/system/{d2d1,dwrite,windowscodecs,d3d11,dxgi}.dll ::/PORTALS/SYSTEM/
    mcopy -i "$esp" "$here/STARTUP-D2D.TXT" ::/PORTALS/STARTUP.TXT
    if ls "$O"/fonts/*.ttf >/dev/null 2>&1; then mmd -i "$esp" ::/PORTALS/FONTS; mcopy -i "$esp" "$O"/fonts/* ::/PORTALS/FONTS/; fi
    python3 "$S/core/tools/mkgpt.py" "$O/d2d/portals-d2d-test.img" "$esp"; rm -f "$esp"
    VARS=$(mktemp /tmp/portals-d2d-vars.XXXXXX); cp "$OVMF_VARS" "$VARS"; trap 'rm -f "$VARS"' EXIT
    echo "== d2d: the test programs in QEMU (-smp ${D2D_SMP:-2})"
    start=$(date +%s)
    python3 "$here/d2d-test.py" --img "$O/d2d/portals-d2d-test.img" --code "$OVMF_CODE" --vars "$VARS" --out "$O/d2d" --timeout "${TIMEOUT:-900}" --smp "${D2D_SMP:-2}" --extra "${QEMU_EXTRA:-}" || rc=1
    echo "   finished in $(( $(date +%s) - start ))s; screenshots and serial.log in $O/d2d"
fi
exit $rc
