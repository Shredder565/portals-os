#!/usr/bin/env bash
# run.sh [SCRATCH_DIR] - the Intel Gen9 backend (win32/opengl/src/gen9_*.c) and its kernel half
# (drivers/gpu/intel/intel_gt.c) without the hardware, which QEMU cannot emulate:
#   1. the kernel driver against a register-level fake of the render engine (../intel/run-host.sh runs it: test_gt);
#   2. random shader programs: EU code against the IR interpreter (fuzz.c);
#   3. the 20 OpenGL conformance scenes and the three demos through the batches and shaders the backend emits, executed by
#      an interpreter written from the documentation (sim.c): every draw on the GPU path, no rule broken, the pictures
#      compared with the software rasteriser and with Mesa llvmpipe; again with 40 and 24 registers (spilling, and
#      draws that fall back to software); again through the kernel driver's system calls and page tables; and with a GPU
#      that hangs in the middle;
#   4. the emitted kernels and packets through other people's decoders, where installed (external.sh; MESA_SRC, MESA_BUILD);
#   (GEN9_MUTATE=1: eight deliberate mistakes, each must be noticed: mutate.sh)
#   5. the 13 Direct3D scenes the same way under Wine (GEN9_D3D=0 leaves them out).
# None of this shows that a real GPU accepts it (win32/opengl/README.md, "Intel Gen9").
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../../.." && pwd)
S=${1:-/tmp/gen9-test}
rc=0
rm -rf "$S/out"; mkdir -p "$S/out"
O="$S/out"; C="$S/conf"; mkdir -p "$C"
ok() { echo "PASS gen9 $*"; }
bad() { echo "FAIL gen9 $*"; rc=1; }
val() { echo "$2" | grep -o "\b$1=[0-9]*" | head -1 | cut -d= -f2; }     # val KEY LINE

echo "== gen9: building"
if ! "$core/tests/opengl/conf/build.sh" "$C" 2>"$S/build.log"; then tail -20 "$S/build.log"; echo "FAIL gen9: the host build of win32/opengl"; exit 1; fi
CF=(-O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-clobbered -Wno-unused-function -fno-strict-aliasing -fno-math-errno -I"$core/win32/opengl/src" -I"$C/gen" -I"$here")
KF=(-std=gnu11 -O2 -g -Wall -Wextra -fno-builtin -fno-strict-aliasing -DINTEL_HOST_TEST -I"$core/src" -I"$core/drivers/gpu" -I"$core/drivers/gpu/intel" -I"$core/tests/gpu/intel")
K="$S/kobj"; mkdir -p "$K"
(
    set -e
    gcc "${CF[@]}" -c "$here/sim.c" -o "$S/sim.o"; gcc "${CF[@]}" -c "$here/sim_ws.c" -o "$S/sim_ws.o"; gcc "${CF[@]}" -c "$here/host9.c" -o "$S/host9.o"
    L=("$S/sim.o" "$S/sim_ws.o" "$C"/obj/*.o -lm -lpthread)
    gcc "${CF[@]}" -o "$S/scenes9" "$core/tests/opengl/conf/scenes.c" "$S/host9.o" "${L[@]}"
    gcc "${CF[@]}" -o "$S/fuzz9" "$here/fuzz.c" "${L[@]}"
    for d in glcube gears gl33; do gcc -O2 -fno-strict-aliasing -DGLTEST_HOST -Wno-unused-function -I"$core/tests/opengl/apps" "$core/tests/opengl/apps/$d.c" "$S/host9.o" "${L[@]}" -o "$S/demo9-$d"; done
    for f in "$core"/drivers/gpu/intel/*.c "$core/drivers/gpu/common.c" "$core/tests/gpu/intel/fake_hw.c" "$core/tests/gpu/intel/fake_gt.c"; do gcc "${KF[@]}" -c "$f" -o "$K/k_$(basename "${f%.c}").o"; done
    gcc -O2 -Wall -c "$core/tests/gpu/intel/fake_vm.c" -o "$K/k_vm.o"
    gcc "${CF[@]}" -DGEN9_KERNEL -o "$S/scenes9k" "$core/tests/opengl/conf/scenes.c" "$here/host9.c" "$here/kernel_ws.c" "$K"/*.o "${L[@]}"
) 2>>"$S/build.log" || { grep -m10 -E "error|undefined" "$S/build.log"; echo "FAIL gen9: the test programs do not build"; exit 1; }

echo "== gen9: random shader programs"
mkdir -p "$O/dumpf"
PGL_GEN9_DUMP="$O/dumpf" PGL_GEN9_DUMP_EVERY=41 "$S/fuzz9" "${GEN9_FUZZ:-600}" > "$O/fuzz.log" 2>&1 || rc=1
grep -E "^(PASS|FAIL)|ran as|opcodes" "$O/fuzz.log" | head -20

echo "== gen9: the OpenGL scenes"
mkdir -p "$O/sw" "$O/g9" "$O/spill" "$O/mixed" "$O/kern" "$O/hang" "$O/dump" "$O/ref"
"$C/scenes-pgl" "$O/sw" >/dev/null 2>&1
line=$(PGL_GEN9_DUMP="$O/dump" "$S/scenes9" "$O/g9" 2>"$O/g9.log" | grep "^GEN9"); echo "   $line"
if [ "$(val sw_draws "$line")" = 0 ] && [ "$(val lost "$line")" = 0 ] && [ "$(val violations "$line")" = 0 ] && [ "$(val faults "$line")" = 0 ] && [ "$(val gpu_draws "$line")" -gt 200 ]; then
    ok "scenes: every one of $(val gpu_draws "$line") draws and $(val clears "$line") clears of the 20 scenes on the GPU path, no violation, no fault"
else bad "scenes: see the counters above and $O/g9.log"; fi
python3 "$core/tests/opengl/conf/compare.py" "$O/g9" "$O/sw" "$O/cmp-sw" | sed 's/opengl conformance/gen9 scene vs software/' > "$O/cmp-sw.txt" || rc=1
cat "$O/cmp-sw.txt"
if [ -x "$C/scenes-ref" ] && LIBGL_ALWAYS_SOFTWARE=1 "$C/scenes-ref" "$O/ref" 2>"$O/ref.log"; then
    python3 "$core/tests/opengl/conf/compare.py" "$O/g9" "$O/ref" "$O/cmp-mesa" | sed 's/opengl conformance/gen9 scene vs Mesa llvmpipe/' || rc=1
else echo "SKIP gen9 scenes against Mesa: no usable Mesa EGL/GL on this host"; fi
line=$(PGL_GEN9_GRFS=40 "$S/scenes9" "$O/spill" 2>/dev/null | grep "^GEN9")
if [ "$(val violations "$line")" = 0 ] && [ "$(val faults "$line")" = 0 ] && [ "$(val scratch "$line")" -gt 1000 ] && python3 "$core/tests/opengl/conf/compare.py" "$O/spill" "$O/sw" >"$O/spill.txt"; then ok "scenes with 40 registers: $(val scratch "$line") scratch messages, $(val sw_draws "$line") draws in software, the same pictures"
else echo "   $line"; grep FAIL "$O/spill.txt"; bad "scenes with 40 registers"; fi
line=$(PGL_GEN9_GRFS=24 "$S/scenes9" "$O/mixed" 2>/dev/null | grep "^GEN9")
if [ "$(val sw_draws "$line")" -gt 20 ] && [ "$(val gpu_draws "$line")" -gt 20 ] && [ "$(val violations "$line")" = 0 ] && python3 "$core/tests/opengl/conf/compare.py" "$O/mixed" "$O/sw" >"$O/mixed.txt"; then ok "GPU and software draws mixed in the same scenes ($(val gpu_draws "$line") and $(val sw_draws "$line")): the same pictures"
else echo "   $line"; grep FAIL "$O/mixed.txt"; bad "GPU and software draws mixed"; fi
for d in glcube gears gl33; do
    line=$("$S/demo9-$d" 3 2>/dev/null | grep "^GEN9")
    if [ "$(val sw_draws "$line")" = 0 ] && [ "$(val violations "$line")" = 0 ] && [ "$(val faults "$line")" = 0 ] && [ "$(val gpu_draws "$line")" -gt 2 ]; then ok "demo $d: $(val gpu_draws "$line") draws, $(val pixels "$line") pixels on the GPU path"; else echo "   $line"; bad "demo $d"; fi
done

echo "== gen9: the scenes through the kernel driver"
line=$(EDID_DIR="$core/tests/gpu/intel/edid" "$S/scenes9k" "$O/kern" 2>"$O/kern.log" | grep "^GEN9-KERNEL"); echo "   $line"
same=1; for f in "$O"/g9/*.ppm; do cmp -s "$f" "$O/kern/$(basename "$f")" || { echo "   $(basename "$f") differs"; same=0; }; done
if [ $same = 1 ] && [ "$(val violations "$line")" = 0 ] && [ "$(val kernel_violations "$line")" = 0 ] && [ "$(val faults "$line")" = 0 ]; then ok "kernel path: system calls, execlists, per-process page tables, ring, fences: the same 20 image files"
else bad "kernel path (see $O/kern.log)"; fi
mkdir -p "$O/wrap"
line=$(PGL_GEN9_WRAP=1 EDID_DIR="$core/tests/gpu/intel/edid" "$S/scenes9k" "$O/wrap" 2>"$O/wrap.log" | grep "^GEN9-KERNEL")
same=1; for f in "$O"/g9/*.ppm; do cmp -s "$f" "$O/wrap/$(basename "$f")" || { echo "   $(basename "$f") differs"; same=0; }; done
if [ $same = 1 ] && [ "$(val violations "$line")" = 0 ] && [ "$(val kernel_violations "$line")" = 0 ] && [ "$(val faults "$line")" = 0 ]; then ok "drawn straight into a shared window surface (linear memory of the compositor): the same 20 image files"
else echo "   $line"; bad "shared window surface (see $O/wrap.log)"; fi
PGL_GEN9_KEEP=1 PGL_GEN9_FAIL_AT=7 "$S/scenes9" "$O/hang" >"$O/hang.txt" 2>"$O/hang.log"
n=0; for f in "$O"/hang/*.ppm; do b=$(basename "$f"); python3 - "$f" "$O/sw/$b" <<'P' && n=$((n + 1))
import sys, numpy as np
from PIL import Image
a, b = (np.asarray(Image.open(p).convert("RGB")).astype(int) for p in sys.argv[1:3])
sys.exit(0 if abs(a - b).max() <= 2 else 1)
P
done
if [ $n = 19 ] && grep -q "software rasteriser takes over" "$O/hang.log"; then ok "a GPU that hangs in scene 7: one broken picture, the 13 scenes after it are right, drawn in software on the same driver"
else bad "fallback after a hang: $n of 20 pictures right (19 expected)"; fi

echo "== gen9: the emitted code and packets in other decoders"
"$here/external.sh" "$O/dump" || rc=1
echo "   a sample of the random programs:"
"$here/external.sh" "$O/dumpf" || rc=1

if [ "${GEN9_MUTATE:-0}" = 1 ]; then echo "== gen9: deliberate mistakes"; "$here/mutate.sh" "$S" || rc=1; fi

if [ "${GEN9_D3D:-1}" = 1 ]; then
    echo "== gen9: the Direct3D scenes (Wine as the program loader, our DLLs with the interpreter linked in)"
    CC=${CC:-x86_64-w64-mingw32-gcc}; WINE=${WINE:-/usr/lib/wine/wine64}; [ -x "$WINE" ] || WINE=$(command -v wine64 || true)
    if [ -z "$WINE" ] || ! command -v "$CC" >/dev/null; then echo "SKIP gen9 Direct3D: needs mingw-w64 and Wine"
    else
        H="$S/d3d"; rm -rf "$H"; mkdir -p "$H/dll" "$H/out" "$H/gl" "$S/wine-home"
        src=("$here/sim.c" "$here/sim_ws.c"); for f in sw_drv sw_exec sw_jit sw_tex glsl_pp glsl_parse glsl_gen ir_build pgl_util plat_win32 gen9_sys gen9_drv gen9_comp gen9_tile; do src+=("$core/win32/opengl/src/$f.c"); done
        DF=(-std=gnu11 -O2 -msse2 -DPGL_GEN9_SIM -fno-math-errno -fno-strict-aliasing -fno-trapping-math -Wno-attributes -I"$core/win32/opengl/src" -I"$core/win32/d3d9" -I"$core/win32/d3d11" -I"$here")
        if "$core/tests/d3d/unit/build.sh" "$H" 2>"$H/build.log" &&
           "$CC" "${DF[@]}" -shared -static-libgcc -s -o "$H/dll/d3d9.dll" "$core"/win32/d3d9/*.c "${src[@]}" "$core/win32/d3d9/d3d9.def" -Wl,--out-implib,"$H/dll/libd3d9.a" -lgdi32 -luser32 -ldxguid -luuid 2>>"$H/build.log" &&
           "$CC" "${DF[@]}" -shared -static-libgcc -s -o "$H/dll/d3d11.dll" "$core"/win32/d3d11/*.c "$core/win32/dxgi/dxgi_impl.c" "${src[@]}" "$core/win32/d3d11/d3d11.def" -Wl,--out-implib,"$H/dll/libd3d11.a" -lgdi32 -luser32 -ldxguid -luuid 2>>"$H/build.log" &&
           "$CC" "${DF[@]}" -shared -static-libgcc -s -o "$H/dll/dxgi.dll" "$core/win32/dxgi/dxgi_dll.c" "$core/win32/dxgi/dxgi.def" -Wl,--out-implib,"$H/dll/libdxgi.a" 2>>"$H/build.log" &&
           "$core/tests/d3d/scenes/build.sh" "$H" "$H/dll" 2>>"$H/build.log"; then
            cp "$H"/dll/*.dll "$H/win/"; "$H/glref-pgl" "$H/gl" >/dev/null
            W() { (cd "$H/win" && env -i HOME="$S/wine-home" PATH=/usr/bin:/bin WINEPREFIX="$S/wine" WINEDEBUG=-all WINEDLLOVERRIDES="d3d9,d3d11,dxgi=n" PGL_GEN9_REPORT="Z:$H/report.txt" timeout 900 "$WINE" "$@" 2>&1); }
            W d3d9scenes.exe ../out >"$H/9.log"; W d3d11scenes.exe ../out >"$H/11.log"
            sed 's/^/   /' "$H/report.txt" 2>/dev/null
            if [ "$(grep -c "sw_draws=0 .*lost=0 .*violations=0 faults=0" "$H/report.txt" 2>/dev/null)" = 2 ] && [ "$(ls "$H/out"/*.ppm | wc -l)" -ge 13 ]; then ok "Direct3D: d3d9.dll and d3d11.dll draw their 13 scenes on the GPU path"; else bad "Direct3D scenes ($H/9.log, 11.log, report.txt)"; fi
            python3 "$core/tests/d3d/compare.py" "Portals GL" "$H/out" "$H/gl" "$H/cmp" | sed 's/ d3d scene/ gen9 d3d scene/' || rc=1
        else grep -m5 error "$H/build.log"; bad "Direct3D: the DLLs do not build with the interpreter"; fi
    fi
fi
exit $rc
