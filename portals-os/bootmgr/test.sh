#!/usr/bin/env bash
# test.sh - test the Portals Boot Manager:
#   1. the Linux side (portals/tests/bootmgr: fake ESP, fake efibootmgr), and
#   2. the UEFI program in QEMU + OVMF (tests/run_tests.py): a test ESP made by
#      the Linux side, with out/fakekernel.efi as every "kernel". Checks the
#      default start (command line, initrd=), held keys (Space on the serial
#      console, F8 and Shift on the PS/2 keyboard), the oneshot flag, snapshots, boot
#      counting fallback, a missing kernel, a failing kernel, a missing
#      entries.conf, Turn off and UEFI Firmware Settings, and "Portals Core
#      (preview)" (kind app: an EFI program started with no command line).
#      real_core starts the real Portals Core from the menu (core/out from
#      core/build.sh, else skipped): banner, programs read from the ESP, shell.
#
#   bootmgr/test.sh [SCENARIO...]
#   REAL_KERNEL=/path/to/vmlinuz bootmgr/test.sh   also boots a real Linux EFI stub
#                                                  (needs gcc + static libc, cpio)
#   REAL_CORE=/path/to/core/out bootmgr/test.sh    Portals Core from elsewhere
#
# Needs: qemu-system-x86_64, OVMF (OVMF_CODE/OVMF_VARS to override), mtools,
# python3. Builds first when out/ is missing.
set -uo pipefail
cd "$(dirname "$0")" || exit 1

OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
export OVMF_CODE OVMF_VARS
for tool in qemu-system-x86_64 mformat mcopy mtype mdel python3; do
    command -v "$tool" >/dev/null || { echo "test.sh: missing $tool (apt-get install qemu-system-x86 ovmf mtools python3)"; exit 1; }
done
if [ ! -f "$OVMF_CODE" ] || [ ! -f "$OVMF_VARS" ]; then echo "test.sh: OVMF not found (apt-get install ovmf)"; exit 1; fi
if [ ! -f out/portalsboot.efi ] || [ ! -f out/fakekernel.efi ] || \
   [ -n "$(find src tests -newer out/portalsboot.efi -name '*.[ch]' 2>/dev/null)" ]; then
    ./build.sh || exit 1
fi

fail=0
if [ $# = 0 ]; then
    echo "== Linux side: portals/tests/bootmgr"
    if out=$(python3 ../portals/tests/bootmgr/test_bootmgr.py 2>&1); then
        echo "PASS Linux-side unit tests ($(grep -o 'Ran [0-9]* tests' <<<"$out"))"
    else
        echo "$out" | tail -n 40
        echo "FAIL Linux-side unit tests"; fail=1
    fi
fi
echo "== QEMU + OVMF ($(stat -c %s out/portalsboot.efi) bytes portalsboot.efi)"
python3 tests/run_tests.py "$@" || fail=1
exit $fail
