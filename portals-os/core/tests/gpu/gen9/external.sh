#!/usr/bin/env bash
# external.sh DUMP_DIR - the kernels (*.bin) and batches (*.batch) of a run with PGL_GEN9_DUMP=DUMP_DIR through
# decoders we did not write:
#   1. iga64, Intel's own assembler/disassembler (Ubuntu: apt-get install libigc-tools): every instruction of every
#      kernel must decode for GEN9 and, assembled again, give the same 16 bytes;
#   2. MESA_SRC (an unpacked Mesa 25 source tree) + MESA_BUILD (built there: meson setup BUILD -Dtools=intel
#      -Dgallium-drivers= -Dvulkan-drivers= ...; ninja src/intel/compiler/brw_disasm): Mesa's EU validator, which knows
#      the restrictions of Gen9, accepts every kernel (mesa_validate.c);
#   3. MESA_SRC alone: genxml.py decodes every packet and structure with Mesa's src/intel/genxml/gen90.xml: no bit may be
#      set outside a documented field, enumerations must have a defined value, lengths must be right.
# What is not installed is skipped and said so.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
D=$1; W=$(mktemp -d /tmp/gen9-ext.XXXXXX); trap 'rm -rf "$W"' EXIT
rc=0
kern=("$D"/*.bin)
if command -v iga64 >/dev/null; then
    python3 -I "$here/iga_check.py" "$W" "${kern[@]}" || rc=1
else echo "SKIP gen9 iga64: not installed (apt-get install libigc-tools)"; fi
if [ -n "${MESA_SRC:-}" ] && [ -n "${MESA_BUILD:-}" ] && [ -x "$MESA_BUILD/src/intel/compiler/brw_disasm" ]; then
    cc=$(ninja -C "$MESA_BUILD" -t commands src/intel/compiler/brw_disasm | grep 'brw_disasm_tool.c.o -c\|-c [^ ]*brw_disasm_tool.c' | head -1)
    ld=$(ninja -C "$MESA_BUILD" -t commands src/intel/compiler/brw_disasm | tail -1)
    cc=$(echo "$cc" | sed -E "s#-o [^ ]*brw_disasm_tool.c.o#-o $W/v.o#; s#-c [^ ]*brw_disasm_tool.c#-c $here/mesa_validate.c#; s#-M[DQF] [^ ]*brw_disasm_tool[^ ]*##g; s#-MD##; s#-UNDEBUG##")
    ld=$(echo "$ld" | sed -E "s#-o src/intel/compiler/brw_disasm #-o $W/validate #; s#[^ ]*brw_disasm_tool.c.o#$W/v.o#")
    if (cd "$MESA_BUILD" && eval "$cc" && eval "$ld") >"$W/build.log" 2>&1; then
        for id in 1912 5912 3E92; do
            out=$("$W/validate" $id "${kern[@]}"); r=$?
            if [ $r = 0 ]; then echo "PASS gen9 EU validator of Mesa (PCI id $id): $out"; else echo "$out" | head -60; echo "FAIL gen9 EU validator of Mesa (PCI id $id)"; rc=1; fi
        done
    else tail -5 "$W/build.log"; echo "FAIL gen9: mesa_validate.c does not build against $MESA_BUILD"; rc=1; fi
else echo "SKIP gen9 EU validator of Mesa: MESA_SRC / MESA_BUILD not given"; fi
if [ -n "${MESA_SRC:-}" ]; then python3 -I "$here/genxml.py" "$MESA_SRC/src/intel/genxml/gen90.xml" "$D"/*.batch $(ls "$D"/state.txt 2>/dev/null) || rc=1
else echo "SKIP gen9 packet layouts against genxml: MESA_SRC not given"; fi
exit $rc
