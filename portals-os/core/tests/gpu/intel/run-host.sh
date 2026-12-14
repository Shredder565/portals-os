#!/usr/bin/env bash
# run-host.sh - host tests of the Intel display driver (drivers/gpu/intel)
# against a register-level fake of the hardware (no Intel GPU needed: QEMU
# cannot emulate one). Builds with the host gcc; prints PASS/FAIL lines.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../../.." && pwd)
W=${W:-/tmp/portals-intel-host}
mkdir -p "$W"
echo "== Intel display driver: host tests against the register-level fake"
gcc -std=gnu11 -O1 -g -Wall -Wextra -fno-builtin -fno-strict-aliasing -DINTEL_HOST_TEST \
    -I"$core/src" -I"$core/drivers/gpu" -I"$core/drivers/gpu/intel" -I"$here" -o "$W/test_intel" \
    "$here/test_intel.c" "$here/fake_hw.c" "$core"/drivers/gpu/intel/*.c "$core/drivers/gpu/common.c" || { echo "FAIL build"; exit 1; }
"$W/test_intel" "$here/edid"
