#!/usr/bin/env bash
# run.sh [SCRATCH_DIR] - the OpenGL tests of Portals Core.
#   1. host: the GLSL compiler's unit tests, then conformance: 20 scenes
#      rendered by Portals GL (win32/opengl built for the host) and by Mesa
#      llvmpipe (EGL surfaceless), compared image by image (conf/compare.py);
#   2. QEMU (2 CPUs): copies core/ to SCRATCH_DIR (default /tmp/opengl-build),
#      builds it, builds the demo programs (apps/: glcube, gears, gl33) and
#      runs gl-test.py: GLTEST lines, frame rates, a screenshot of each.
# GL_HOST_ONLY=1 / GL_QEMU_ONLY=1 run one half. Images: SCRATCH/conf/cmp/*.png
# (ours | Mesa | difference) and SCRATCH/core/out/opengl/*.png (screenshots).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
S=${1:-/tmp/opengl-build}
CC=${CC:-x86_64-w64-mingw32-gcc}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
rc=0
mkdir -p "$S"

if [ "${GL_QEMU_ONLY:-0}" != 1 ]; then
    echo "== opengl: GLSL compiler unit tests and conformance against Mesa (host)"
    C="$S/conf"; rm -rf "$C"; mkdir -p "$C/ours" "$C/ref"
    if ! "$here/conf/build.sh" "$C" 2>"$C/build.log"; then tail -20 "$C/build.log"; echo "FAIL opengl: the host build of win32/opengl"; exit 1; fi
    "$C/glsltest" || rc=1
    "$C/jittest" || rc=1                             # the JIT against the interpreter: every opcode, 3000 random IR programs
    # the 20 scenes: with the JIT (the default; this is what is compared with Mesa below), then every shader execution
    # of every scene through both the JIT and the interpreter (PGL_JIT_VERIFY, per JIT mode), then with the
    # interpreter alone and without the hierarchical depth test: the images must be the same files
    if "$C/scenes-pgl" "$C/ours"; then echo "PASS opengl conformance: Portals GL rendered every scene without a GL error (JIT: $(PGL_JIT= "$C/bench-glcube" 1 2>/dev/null | grep -o 'jit=[a-z0-9]*' | cut -d= -f2))"
    else echo "FAIL opengl conformance: a scene reported an error (see above)"; rc=1; fi
    for mode in sse2 avx2; do
        mkdir -p "$C/jit-$mode"
        PGL_JIT=$mode PGL_JIT_VERIFY=1 "$C/scenes-pgl" "$C/jit-$mode" 2>/dev/null | grep -E "^(PASS|FAIL) opengl jit" || { echo "FAIL opengl jit: no verification result with PGL_JIT=$mode"; rc=1; }
    done
    mkdir -p "$C/interp" "$C/nohiz"
    PGL_JIT=0 "$C/scenes-pgl" "$C/interp" >/dev/null 2>&1; PGL_HIZ=0 "$C/scenes-pgl" "$C/nohiz" >/dev/null 2>&1
    same=1; n=0
    for f in "$C"/ours/*; do
        n=$((n + 1))
        for d in interp nohiz jit-sse2 jit-avx2; do cmp -s "$f" "$C/$d/$(basename "$f")" || { echo "   $(basename "$f") differs in $d"; same=0; }; done
    done
    if [ $same = 1 ] && [ $n -ge 20 ]; then echo "PASS opengl jit / hierarchical depth: the $n scene images are identical with the interpreter, with each JIT mode and without the hierarchical depth test"
    else echo "FAIL opengl jit / hierarchical depth: images differ between the interpreter, the JIT and PGL_HIZ=0"; rc=1; fi
    # host micro-benchmarks (native speed, all CPUs of the build host): megapixels shaded per second, and the demos
    echo "   fill rate, megapixels/s (640x480 full-screen quads; conf/fillbench.c):"
    for mode in 0 sse2 avx2; do
        PGL_JIT=$mode "$C/fillbench" 0.3 2>/dev/null | awk -v m=$mode '{ for (i = 1; i <= NF; i++) { split($i, kv, "="); v[kv[1]] = kv[2] } line = line sprintf(" %s %s", v["case"], v["mpix_s"]); j = v["jit"] } END { printf "     %-11s%s\n", j ":", line }'
    done
    echo "     overdraw without the hierarchical depth test (PGL_HIZ=0): $(PGL_HIZ=0 "$C/fillbench" 0.3 2>/dev/null | grep case=overdraw | grep -o 'mpix_s=[0-9.]*' | head -1 | cut -d= -f2)"
    echo "   the demos on the host, frames/s (640x480, off-screen): $(for d in glcube gears gl33; do for mode in 0 sse2; do PGL_JIT=$mode "$C/bench-$d" 40 2>/dev/null | awk '{ for (i = 1; i <= NF; i++) { split($i, kv, "="); v[kv[1]] = kv[2] } printf "%s %s %s (%s Mpix/s)  ", $2, v["jit"], v["fps"], v["mpix_s"] }'; done; done)"
    if [ -x "$C/scenes-ref" ] && LIBGL_ALWAYS_SOFTWARE=1 "$C/scenes-ref" "$C/ref" 2>"$C/ref.log"; then
        python3 "$here/conf/compare.py" "$C/ours" "$C/ref" "$C/cmp" || rc=1
        echo "   reference: Mesa llvmpipe through EGL (surfaceless); side-by-side images in $C/cmp"
    else
        echo "SKIP opengl conformance against Mesa: no usable Mesa EGL/GL on this host (apt-get install libegl1 libgl1-mesa-dri libegl-dev libgl-dev)"
    fi
fi

if [ "${GL_HOST_ONLY:-0}" != 1 ]; then
    echo "== opengl: building the tree and the demo programs"
    rm -rf "$S/core"; cp -r "$core" "$S/core"; rm -rf "$S/core/out"
    blog=$( (cd "$S/core" && ./build.sh) 2>&1 ) || {
        if ! echo "$blog" | grep -q "BOOTX64.EFI: "; then echo "$blog" | tail -20; exit 1; fi
        echo "   (build.sh failed after the kernel was built: $(echo "$blog" | grep -m1 -o 'error: .*' | cut -c1-80); going on)"; }
    if echo "$blog" | grep -q "core alone" && [ -d "$S/core/drivers/acpi" ]; then
        # another part of Portals is in the middle of a change and the kernel did not link with it:
        # this test needs the GUI in the kernel, not that part; build the copy again without it
        culprit=$(echo "$blog" | grep -m1 "core alone" | cut -c1-110)
        echo "   (the kernel does not link right now:$culprit; building the copy without drivers/acpi)"
        rm -rf "$S/core/drivers/acpi" "$S/core/out"
        blog=$( (cd "$S/core" && ./build.sh) 2>&1 ) || true
    fi
    echo "$blog" | grep -E "^   [!]|BOOTX64|portals.dll:|opengl32.dll|glu32.dll|mkexports" || true
    O="$S/core/out"
    if [ ! -f "$O/system/opengl32.dll" ] || echo "$blog" | grep -qE "! (win32/gui|win32/opengl)|core alone|win32/\*/user failed"; then echo "FAIL opengl: opengl32.dll or the GUI did not build"; exit 1; fi
    mkdir -p "$O/opengl/apps"
    for src in "$here"/apps/*.c; do
        name=$(basename "$src" .c)
        "$CC" -O2 -s -mwindows -o "$O/opengl/apps/$name.exe" "$src" -lopengl32 -lglu32 -lgdi32 || { echo "FAIL opengl: $name.c does not compile"; exit 1; }
    done
    echo "   opengl32.dll $(stat -c %s "$O/system/opengl32.dll") bytes, glu32.dll $(stat -c %s "$O/system/glu32.dll") bytes; demos: $(cd "$O/opengl/apps" && stat -c '%n %s' *.exe | tr '\n' ' ')"
    esp="$O/opengl/esp.img"
    rm -f "$esp"; truncate -s 32M "$esp"
    mformat -i "$esp" -T 65536 -h 64 -s 32 -v PORTALS ::
    mmd -i "$esp" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS ::/PORTALS/SYSTEM
    mcopy -i "$esp" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
    mcopy -i "$esp" "$O"/opengl/apps/*.exe ::/PORTALS/APPS/
    mcopy -i "$esp" "$O/system/opengl32.dll" "$O/system/glu32.dll" ::/PORTALS/SYSTEM/
    mcopy -i "$esp" "$here/STARTUP-GL.TXT" ::/PORTALS/STARTUP.TXT
    if ls "$O"/fonts/*.ttf >/dev/null 2>&1; then mmd -i "$esp" ::/PORTALS/FONTS; mcopy -i "$esp" "$O"/fonts/* ::/PORTALS/FONTS/; fi
    python3 "$S/core/tools/mkgpt.py" "$O/opengl/portals-gl-test.img" "$esp"
    rm -f "$esp"
    VARS=$(mktemp /tmp/portals-gl-vars.XXXXXX)
    cp "$OVMF_VARS" "$VARS"
    trap 'rm -f "$VARS"' EXIT
    echo "== opengl: the demos in QEMU (-smp ${GL_SMP:-2})"
    start=$(date +%s)
    timeout --kill-after=10 1700 python3 "$here/gl-test.py" --img "$O/opengl/portals-gl-test.img" --code "$OVMF_CODE" --vars "$VARS" \
        --out "$O/opengl" --timeout 1600 --smp "${GL_SMP:-2}" --extra "${QEMU_EXTRA:-}" || rc=1
    echo "   finished in $(( $(date +%s) - start ))s; screenshots and serial.log in $O/opengl"
fi
exit $rc
