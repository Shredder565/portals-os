#!/usr/bin/env bash
# run.sh - tests of the Intel display driver (drivers/gpu/intel):
#   1. run-host.sh: the driver against a register-level fake of display
#      versions 9/11/12/13 (host gcc; ~3 s);
#   2. qemu-idle.py: QEMU has no Intel GPU - the kernel with the driver
#      compiled in boots on std VGA, the driver stays idle, "intelgpu" and
#      "brightness" answer (needs out/portals-core.img from build.sh; skipped
#      without it or without QEMU/OVMF).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../../.." && pwd)
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
rc=0
"$here/run-host.sh" || rc=1
IMG=$core/out/portals-core.img
if [ -f "$IMG" ] && command -v qemu-system-x86_64 >/dev/null && [ -f "$OVMF_CODE" ]; then
    echo "== Intel display driver: idle in QEMU (no Intel GPU there)"
    V=$(mktemp /tmp/portals-intel-vars.XXXXXX); cp "$OVMF_VARS" "$V"
    timeout --kill-after=10 500 python3 "$here/qemu-idle.py" --img "$IMG" --code "$OVMF_CODE" --vars "$V" \
        --log "$core/out/serial-intel-idle.log" --extra "${QEMU_EXTRA:-}" || rc=1
    rm -f "$V"
else echo "SKIP Intel driver idle check in QEMU (needs out/portals-core.img, QEMU and OVMF)"; fi
exit $rc
