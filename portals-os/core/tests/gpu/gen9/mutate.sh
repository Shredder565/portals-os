#!/usr/bin/env bash
# mutate.sh SCRATCH_DIR - does the interpreter notice mistakes? Puts eight plausible ones into copies of the backend, one at a
# time, and runs the 20 scenes: each must show up as a violation or as wrong pictures. SCRATCH_DIR: the one a finished run.sh
# used (its objects and software images). About 3 minutes; run.sh runs it with GEN9_MUTATE=1.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd); core=$(cd "$here/../../.." && pwd); S=$1
M="$S/mut"; rm -rf "$M"; mkdir -p "$M/o" "$M/img"; rc=0
CF=(-O1 -w -fno-strict-aliasing -fno-math-errno -I"$core/win32/opengl/src" -I"$S/conf/gen" -I"$here")
base=(); for f in "$S"/conf/obj/*.o; do case $f in *gen9_drv.o|*gen9_comp.o) ;; *) base+=("$f") ;; esac; done
try() {     # NAME FILE OLD NEW
    python3 - "$core/win32/opengl/src/$2" "$3" "$4" "$M/$2" <<'P' || { echo "FAIL gen9 mutation \"$1\": the place to change is gone, update mutate.sh"; rc=1; return; }
import sys
f, a, b, o = sys.argv[1:]
s = open(f).read()
if a not in s: sys.exit(1)
open(o, "w").write(s.replace(a, b, 1))
P
    rm -f "$M"/o/* "$M"/img/*
    for g in gen9_drv gen9_comp; do if [ $g.c = "$2" ]; then gcc "${CF[@]}" -c "$M/$2" -o "$M/o/$g.o"; else cp "$S/conf/obj/$g.o" "$M/o/"; fi; done
    gcc "${CF[@]}" -o "$M/scenes" "$core/tests/opengl/conf/scenes.c" "$S/host9.o" "$S/sim.o" "$S/sim_ws.o" "${base[@]}" "$M"/o/*.o -lm -lpthread || { echo "FAIL gen9 mutation \"$1\" does not build"; rc=1; return; }
    local r n; r=$(timeout 300 "$M/scenes" "$M/img" 2>/dev/null | grep "^GEN9" | grep -o "violations=[0-9]*" | cut -d= -f2)
    n=$(python3 "$core/tests/opengl/conf/compare.py" "$M/img" "$S/out/sw" | grep -c "^FAIL")
    if [ "${r:-1}" != 0 ] || [ "$n" -gt 0 ]; then echo "PASS gen9 mutation \"$1\": noticed (${r:-a crash,} violations, $n scenes wrong)"; else echo "FAIL gen9 mutation \"$1\": nobody noticed"; rc=1; fi
}
try "SBE read offset 0" gen9_drv.c "(u32)(1 + vs->clip_slots / 2) << 5" "(u32)(0 + vs->clip_slots / 2) << 5"
try "no flush before sampling a render target" gen9_drv.c "    if (newfb) {
        pipe_control(d, PC_CS_STALL | PC_RT_FLUSH | PC_DEPTH_FLUSH);" "    if (0) {
        pipe_control(d, PC_CS_STALL | PC_RT_FLUSH | PC_DEPTH_FLUSH);"
try "binding tables before the constants" gen9_drv.c "emit_push(d, 21, vs, vc); emit_push(d, 23, fs, fc);
    OUT(CMD(0, 38, 2), vbt); OUT(CMD(0, 42, 2), fbt);" "OUT(CMD(0, 38, 2), vbt); OUT(CMD(0, 42, 2), fbt); emit_push(d, 21, vs, vc); emit_push(d, 23, fs, fc);"
try "stencil pitch not doubled" gen9_drv.c "(z->spitch * 2 - 1)" "(z->spitch - 1)"
try "front winding" gen9_drv.c "(st->front_ccw ? 0u : 1u) << 21" "(st->front_ccw ? 1u : 0u) << 21"
try "BREAK UIP after the WHILE" gen9_comp.c "uip = at[wh]; }" "uip = at[wh] + 1; }"
try "end-of-thread payload low" gen9_comp.c "c->v[pl.v].high = (u8)last;
            emit(c, EU_MOV, ty(pl" "c->v[pl.v].high = 0;
            emit(c, EU_MOV, ty(pl"
try "SIMD16 render target message type" gen9_comp.c "(w == 16 ? 0u : 4u) << 8" "4u << 8"
rm -rf "$M"
exit $rc
