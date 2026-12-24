#!/usr/bin/env bash
# build.sh OUT_DIR - build the conformance harness on the host: scenes-pgl
# (Portals GL, software backend) and scenes-ref (Mesa through EGL), and
# glsltest (the GLSL compiler's unit tests).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../../../win32/opengl" && pwd)
O=$1; mkdir -p "$O/gen" "$O/obj"
python3 "$src/tools/mkexports.py" "$src/src" "$O/gen" >/dev/null
CF=(-O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-clobbered -fno-strict-aliasing -fno-math-errno -I"$src/src" -I"$O/gen")
objs=()
for f in "$src"/src/*.c; do
    o="$O/obj/$(basename "${f%.c}").o"
    if [ ! -f "$o" ] || [ "$f" -nt "$o" ] || [ -n "$(find "$src/src" -name '*.h' -newer "$o" | head -1)" ]; then gcc "${CF[@]}" -c "$f" -o "$o"; fi
    objs+=("$o")
done
gcc "${CF[@]}" -c "$here/host.c" -o "$O/host-bench.o"
gcc "${CF[@]}" -Wno-unused-function "$here/scenes.c" "$O/host-bench.o" "${objs[@]}" -lm -lpthread -o "$O/scenes-pgl"
gcc "${CF[@]}" "$here/glsltest.c" "${objs[@]}" -lm -lpthread -o "$O/glsltest"
gcc "${CF[@]}" "$here/jittest.c" "${objs[@]}" -lm -lpthread -o "$O/jittest"
gcc "${CF[@]}" "$here/fillbench.c" "$O/host-bench.o" "${objs[@]}" -lm -lpthread -o "$O/fillbench"
# the three demo programs as host benchmarks (apps/gltest_host.h); -O3 like the DLL
for d in glcube gears gl33; do
    gcc -O2 -fno-strict-aliasing -DGLTEST_HOST -Wno-unused-function -I"$here/../apps" "$here/../apps/$d.c" "$O/host-bench.o" "${objs[@]}" -lm -lpthread -o "$O/bench-$d"
done
if gcc -O2 "$here/scenes.c" "$here/ref.c" -lEGL -lGL -lm -o "$O/scenes-ref" 2>"$O/ref-build.log"; then :; else echo "   (no Mesa EGL/GL development files: the reference harness was not built)"; rm -f "$O/scenes-ref"; fi
