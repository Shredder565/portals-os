#!/usr/bin/env bash
# build.sh OUT_DIR - the host unit tests of the Direct3D shader translators: sm3test (win32/d3d9/sm3_ir.c) and
# dxbctest (win32/d3d11/dxbc_ir.c), linked with win32/opengl/src built for the host (IR interpreter, JIT).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../../.." && pwd)
O=$1; mkdir -p "$O"
"$core/tests/opengl/conf/build.sh" "$O/pgl" >/dev/null
CF=(-O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -fno-strict-aliasing -fno-math-errno -I"$core/win32/opengl/src" -I"$O/pgl/gen" -I"$core/win32/d3d9" -I"$core/win32/d3d11")
objs=("$O"/pgl/obj/*.o)
gcc "${CF[@]}" "$here/sm3test.c" "$core/win32/d3d9/sm3_ir.c" "${objs[@]}" -lm -lpthread -o "$O/sm3test"
if [ -f "$core/win32/d3d11/dxbc_ir.c" ] && [ -f "$here/dxbctest.c" ]; then
    gcc "${CF[@]}" "$here/dxbctest.c" "$core/win32/d3d11/dxbc_ir.c" "${objs[@]}" -lm -lpthread -o "$O/dxbctest"
fi
