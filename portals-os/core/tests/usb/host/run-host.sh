#!/usr/bin/env bash
# run-host.sh - what no emulator can show, on the build machine under ASan/UBSan:
#   test_pads: reports of generic HID pads, DualShock 4 / DualSense, Xbox 360 and Xbox One pads, and hostile ones;
#   test_uac:  USB Audio Class descriptors (1.0 and 2.0), formats, clocks, volume units, feedback, sample packing, hostile ones.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../../.." && pwd)
W=${W:-/tmp/usb-host}
HOSTCC=${HOSTCC:-gcc}
mkdir -p "$W"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
echo 'int main(void){return 0;}' > "$W/san.c"
$HOSTCC $SAN -o "$W/san" "$W/san.c" 2>/dev/null && "$W/san" 2>/dev/null || SAN=""
rc=0
cc() { local o=$1; shift; $HOSTCC -std=gnu11 -O1 -g -Wall -Wextra -fno-builtin -fno-strict-aliasing $SAN -I"$core/src" -I"$core/drivers" -o "$W/$o" "$@" 2>"$W/cc.err" || { cat "$W/cc.err"; echo "FAIL usb host: $o does not compile"; return 1; }; }
if cc test_pads "$here/test_pads.c" "$core/drivers/input/gamepad.c" "$core/drivers/input/hidparse.c"; then "$W/test_pads" || rc=1; else rc=1; fi
python3 "$here/../uacdev.py" > "$W/uac_cfg.inc" || rc=1
if cc test_uac -I"$W" "$here/test_uac.c" -lm; then "$W/test_uac" || rc=1; else rc=1; fi
rm -rf "$W"
exit $rc
