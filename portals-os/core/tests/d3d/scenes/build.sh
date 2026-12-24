#!/usr/bin/env bash
# build.sh OUT_DIR DLL_DIR - the scene programs: glref-pgl / glref-mesa (host: the OpenGL twins of the scenes,
# through Portals GL and through Mesa) and d3d9scenes.exe / d3d11scenes.exe (mingw: run under Wine against the
# DLLs in DLL_DIR, see ../run.sh). OUT_DIR/pgl must hold the host build of win32/opengl (unit/build.sh).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../../.." && pwd)
O=$1; DLL=$2
CC=${CC:-x86_64-w64-mingw32-gcc}
conf="$core/tests/opengl/conf"
CF=(-O2 -Wall -Wno-unused-function -fno-strict-aliasing -I"$core/win32/opengl/src" -I"$O/pgl/gen")
gcc "${CF[@]}" "$here/glref.c" "$O/pgl/host-bench.o" "$O"/pgl/obj/*.o -lm -lpthread -o "$O/glref-pgl"
if gcc -O2 -Wno-unused-function "$here/glref.c" "$conf/ref.c" -lEGL -lGL -lm -o "$O/glref-mesa" 2>"$O/glref-mesa.log"; then :; else rm -f "$O/glref-mesa"; fi
mkdir -p "$O/win"
"$CC" -O2 -s -Wall -Wno-unused-function -Wno-unused-variable -o "$O/win/d3d9scenes.exe" "$here/d3d9scenes.c" -L"$DLL" -ld3d9
if [ -f "$here/d3d11scenes.c" ] && [ -f "$DLL/libd3d11.a" ]; then
    "$CC" -O2 -s -Wall -Wno-unused-function -Wno-unused-variable -o "$O/win/d3d11scenes.exe" "$here/d3d11scenes.c" -L"$DLL" -ld3d11 -ldxgi -ldxguid -luuid
fi
