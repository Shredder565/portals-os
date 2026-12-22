#!/usr/bin/env bash
# run.sh - host tests of the laptop touchpad stack (drivers/i2c, drivers/input):
# QEMU has no Intel LPSS I2C controller and no HID over I2C touchpad, so the
# DesignWare driver runs against a register-level model, the HID over I2C
# protocol against a model of a precision touchpad behind it, the gesture
# code on synthesised reports of Microsoft's sample Precision Touchpad report
# descriptor, and the ACPI lookup on touchpad.asl (compiled with iasl).
# Built with ASan/UBSan when the compiler has them. Work files: $W
# (default /tmp/input-test). Needs gcc and iasl (apt-get install acpica-tools).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
W=${W:-/tmp/input-test}
for t in iasl gcc; do command -v $t >/dev/null || { echo "FAIL input: missing $t (apt-get install acpica-tools gcc)"; exit 1; }; done
rm -rf "$W"; mkdir -p "$W"
echo "== input: touchpad host tests (HID parser, precision touchpad gestures, DesignWare I2C, HID over I2C, ACPI)"
if ! iasl -p "$W/touchpad" "$here/touchpad.asl" > "$W/iasl.log" 2>&1; then cat "$W/iasl.log"; echo "FAIL input: iasl touchpad.asl"; exit 1; fi
HOSTCC=${HOSTCC:-gcc}
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
echo 'int main(void){return 0;}' > "$W/san.c"
$HOSTCC $SAN -o "$W/san" "$W/san.c" 2>/dev/null && "$W/san" 2>/dev/null || SAN=""
A="$core/drivers/acpi"; D="$core/drivers"
if ! $HOSTCC -std=gnu11 -O1 -g -Wall -Wextra -fno-builtin -fno-strict-aliasing $SAN -I"$core/src" -I"$D" -I"$D/input" -I"$A" -I"$core/tests/acpi" -I"$here" \
        -o "$W/inputtest" "$here/inputtest.c" "$core/tests/acpi/host_os.c" "$A/aml.c" "$A/aml_ops.c" "$A/aml_field.c" "$A/aml_res.c" \
        "$D/input/hidparse.c" "$D/input/ptp.c" "$D/input/i2c_hid.c" "$D/input/i2c_hid_acpi.c" "$D/i2c/i2c.c" "$D/i2c/dw_i2c.c" 2> "$W/cc.err"; then
    cat "$W/cc.err"; echo "FAIL input: the host test does not compile"; exit 1
fi
rc=0
"$W/inputtest" "$W/touchpad.aml" | sed 's/^/   /'; [ "${PIPESTATUS[0]}" = 0 ] || rc=1
rm -rf "$W"
[ $rc = 0 ] && echo "== input tests passed" || echo "== input tests FAILED"
exit $rc
