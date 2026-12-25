#!/usr/bin/env bash
# run.sh [SCRATCH_DIR] - the Direct3D tests of Portals Core (d3d9.dll, d3d11.dll, dxgi.dll).
#   1. host: the shader translators' unit tests (unit/: D3D9 byte code SM1-3 and DXBC SM4/5 -> IR, run through the
#      interpreter and the JIT, compared with C), then the scenes: d3d9scenes.exe and d3d11scenes.exe (mingw) run
#      under Wine against OUR DLLs as native overrides and render 13 scenes off-screen; glref.c draws the same
#      scenes with OpenGL through Portals GL and through Mesa llvmpipe; compare.py compares the images. Wine is
#      only the Windows process loader here (kernel32 / msvcrt); no Wine Direct3D code runs. Without Wine the
#      scenes are skipped.
#   2. QEMU (2 CPUs): copies core/ to SCRATCH_DIR (default /tmp/d3d-test), builds it, builds the demo programs
#      (apps/: d3d9cube, d3d11cubes) and runs d3d-test.py: D3DTEST lines, frame rates, a screenshot of each.
# D3D_HOST_ONLY=1 / D3D_QEMU_ONLY=1 run one half. Images: SCRATCH/host/cmp-*/NAME.png (Direct3D | OpenGL |
# difference) and SCRATCH/core/out/d3d/*.png (screenshots). The test shaders' byte code is checked in
# (shaders/gen/blobs.h); tools/mkshaders.sh regenerates it with Wine's d3dcompiler_47 (vkd3d) from shaders/.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
S=${1:-/tmp/d3d-test}
CC=${CC:-x86_64-w64-mingw32-gcc}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
rc=0
mkdir -p "$S"

if [ "${D3D_QEMU_ONLY:-0}" != 1 ]; then
    echo "== d3d: shader translators (host) and the scenes against OpenGL"
    H="$S/host"; rm -rf "$H"; mkdir -p "$H/dll" "$H/out" "$H/gl" "$H/mesa"
    if ! "$here/unit/build.sh" "$H" 2>"$H/build.log"; then tail -20 "$H/build.log"; echo "FAIL d3d: the host build of the shader translators"; exit 1; fi
    "$H/sm3test" || rc=1
    "$H/dxbctest" || rc=1
    # our DLLs, as build.sh builds them (same sources and flags)
    PGLCORE=(sw_drv sw_exec sw_jit sw_tex glsl_pp glsl_parse glsl_gen ir_build pgl_util plat_win32 gen9_sys gen9_drv gen9_comp gen9_tile)
    DF=(-std=gnu11 -O3 -msse2 -fno-math-errno -fno-strict-aliasing -fno-trapping-math -Wall -Wno-clobbered -Wno-attributes -I"$core/win32/opengl/src" -I"$core/win32/d3d9" -I"$core/win32/d3d11")
    csrc=(); for f in "${PGLCORE[@]}"; do csrc+=("$core/win32/opengl/src/$f.c"); done
    if "$CC" "${DF[@]}" -shared -static-libgcc -s -o "$H/dll/d3d9.dll" "$core"/win32/d3d9/*.c "${csrc[@]}" "$core/win32/d3d9/d3d9.def" -Wl,--out-implib,"$H/dll/libd3d9.a" -lgdi32 -luser32 -ldxguid -luuid 2>"$H/dll.log" &&
       "$CC" "${DF[@]}" -shared -static-libgcc -s -o "$H/dll/d3d11.dll" "$core"/win32/d3d11/*.c "$core/win32/dxgi/dxgi_impl.c" "${csrc[@]}" "$core/win32/d3d11/d3d11.def" -Wl,--out-implib,"$H/dll/libd3d11.a" -lgdi32 -luser32 -ldxguid -luuid 2>>"$H/dll.log" &&
       "$CC" "${DF[@]}" -shared -static-libgcc -s -o "$H/dll/dxgi.dll" "$core/win32/dxgi/dxgi_dll.c" "$core/win32/dxgi/dxgi.def" -Wl,--out-implib,"$H/dll/libdxgi.a" 2>>"$H/dll.log"; then
        echo "   d3d9.dll $(stat -c %s "$H/dll/d3d9.dll") bytes, d3d11.dll $(stat -c %s "$H/dll/d3d11.dll") bytes, dxgi.dll $(stat -c %s "$H/dll/dxgi.dll") bytes"
    else grep -m5 -E "error|undefined" "$H/dll.log"; echo "FAIL d3d: the DLLs do not build"; exit 1; fi
    if ! "$here/scenes/build.sh" "$H" "$H/dll" 2>"$H/scenes.log"; then grep -m5 error "$H/scenes.log"; echo "FAIL d3d: the scene programs do not build"; exit 1; fi
    "$H/glref-pgl" "$H/gl" || { echo "FAIL d3d: the OpenGL twins of the scenes (Portals GL) reported an error"; rc=1; }
    WINE=${WINE:-/usr/lib/wine/wine64}
    [ -x "$WINE" ] || WINE=$(command -v wine64 || command -v wine || true)
    if [ -n "$WINE" ]; then
        cp "$H"/dll/*.dll "$H/win/"
        W() { (cd "$H/win" && env -i HOME="$S/wine-home" PATH=/usr/bin:/bin WINEPREFIX="$S/wine" WINEDEBUG=-all WINEDLLOVERRIDES="d3d9,d3d11,dxgi=n" timeout 600 "$WINE" "$@" 2>&1); }
        mkdir -p "$S/wine-home"
        W d3d9scenes.exe ../out > "$H/d3d9scenes.log"; r9=$?
        W d3d11scenes.exe ../out > "$H/d3d11scenes.log"; r11=$?
        grep -hE "^(FAIL|   d3d)|d3d11 api" "$H/d3d9scenes.log" "$H/d3d11scenes.log"
        n=$(ls "$H/out"/*.ppm 2>/dev/null | wc -l)
        if [ $r9 = 0 ] && [ $r11 = 0 ] && [ "$n" -ge 13 ]; then echo "PASS d3d scenes: d3d9.dll and d3d11.dll rendered $n scenes without an error (under Wine's loader, our DLLs as native overrides)"
        else echo "FAIL d3d scenes: d3d9scenes exit $r9, d3d11scenes exit $r11, $n images (logs in $H)"; rc=1; fi
        python3 "$here/compare.py" "Portals GL" "$H/out" "$H/gl" "$H/cmp-gl" || rc=1
        if [ -x "$H/glref-mesa" ] && LIBGL_ALWAYS_SOFTWARE=1 "$H/glref-mesa" "$H/mesa" 2>"$H/mesa.log"; then
            python3 "$here/compare.py" Mesa "$H/out" "$H/mesa" "$H/cmp-mesa" || rc=1
            echo "   references: the same scenes through OpenGL - Portals GL and Mesa llvmpipe (EGL surfaceless); side-by-side images in $H/cmp-gl, $H/cmp-mesa"
        else echo "SKIP d3d scenes against Mesa: no usable Mesa EGL/GL on this host (compared with Portals GL only)"; fi
    else
        echo "SKIP d3d scenes: no Wine on this host to run the Windows scene programs (apt-get install wine64); the unit tests ran"
    fi
fi

if [ "${D3D_HOST_ONLY:-0}" != 1 ]; then
    echo "== d3d: building the tree and the demo programs"
    rm -rf "$S/core"; cp -r "$core" "$S/core"; rm -rf "$S/core/out"
    blog=$( (cd "$S/core" && ./build.sh) 2>&1 ) || {
        if ! echo "$blog" | grep -q "BOOTX64.EFI: "; then echo "$blog" | tail -20; exit 1; fi
        echo "   (build.sh failed after the kernel was built: $(echo "$blog" | grep -m1 -o 'error: .*' | cut -c1-80); going on)"; }
    if echo "$blog" | grep -q "core alone" && [ -d "$S/core/drivers/acpi" ]; then
        culprit=$(echo "$blog" | grep -m1 "core alone" | cut -c1-110)
        echo "   (the kernel does not link right now:$culprit; building the copy without drivers/acpi)"
        rm -rf "$S/core/drivers/acpi" "$S/core/out"
        blog=$( (cd "$S/core" && ./build.sh) 2>&1 ) || true
    fi
    echo "$blog" | grep -E "^   [!]|BOOTX64|portals.dll:|d3d9.dll|d3d11.dll|dxgi.dll" || true
    O="$S/core/out"
    if [ ! -f "$O/system/d3d9.dll" ] || [ ! -f "$O/system/d3d11.dll" ] || [ ! -f "$O/system/dxgi.dll" ] || echo "$blog" | grep -qE "! win32/gui|core alone|win32/\*/user failed"; then echo "FAIL d3d: d3d9.dll / d3d11.dll / dxgi.dll or the GUI did not build"; exit 1; fi
    mkdir -p "$O/d3d/apps"
    for src in "$here"/apps/*.c; do
        name=$(basename "$src" .c)
        "$CC" -O2 -s -mwindows -Wno-unused-function -Wno-unused-variable -o "$O/d3d/apps/$name.exe" "$src" -L"$O/obj/d3d" -ld3d9 -ld3d11 -ldxgi -ldxguid -luuid -lgdi32 || { echo "FAIL d3d: $name.c does not compile"; exit 1; }
    done
    echo "   d3d9.dll $(stat -c %s "$O/system/d3d9.dll") bytes, d3d11.dll $(stat -c %s "$O/system/d3d11.dll") bytes, dxgi.dll $(stat -c %s "$O/system/dxgi.dll") bytes; demos: $(cd "$O/d3d/apps" && stat -c '%n %s' *.exe | tr '\n' ' ')"
    esp="$O/d3d/esp.img"
    rm -f "$esp"; truncate -s 32M "$esp"
    mformat -i "$esp" -T 65536 -h 64 -s 32 -v PORTALS ::
    mmd -i "$esp" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS ::/PORTALS/SYSTEM
    mcopy -i "$esp" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
    mcopy -i "$esp" "$O"/d3d/apps/*.exe ::/PORTALS/APPS/
    mcopy -i "$esp" "$O/system/d3d9.dll" "$O/system/d3d11.dll" "$O/system/dxgi.dll" ::/PORTALS/SYSTEM/
    mcopy -i "$esp" "$here/STARTUP-D3D.TXT" ::/PORTALS/STARTUP.TXT
    if ls "$O"/fonts/*.ttf >/dev/null 2>&1; then mmd -i "$esp" ::/PORTALS/FONTS; mcopy -i "$esp" "$O"/fonts/* ::/PORTALS/FONTS/; fi
    python3 "$S/core/tools/mkgpt.py" "$O/d3d/portals-d3d-test.img" "$esp"
    rm -f "$esp"
    VARS=$(mktemp /tmp/portals-d3d-vars.XXXXXX)
    cp "$OVMF_VARS" "$VARS"
    trap 'rm -f "$VARS"' EXIT
    echo "== d3d: the demos in QEMU (-smp ${D3D_SMP:-2})"
    start=$(date +%s)
    timeout --kill-after=10 1700 python3 "$here/d3d-test.py" --img "$O/d3d/portals-d3d-test.img" --code "$OVMF_CODE" --vars "$VARS" \
        --out "$O/d3d" --timeout 1600 --smp "${D3D_SMP:-2}" --extra "${QEMU_EXTRA:-}" || rc=1
    echo "   finished in $(( $(date +%s) - start ))s; screenshots and serial.log in $O/d3d"
fi
exit $rc
