#!/usr/bin/env bash
# run.sh [OUT_DIR] - ACPI tests of Portals Core (drivers/acpi).
#   1. host: the AML interpreter against ASL test cases compiled with iasl
#      (amltest unit: asl/ops.asl, ssdt.asl, dyn.asl), with ASan/UBSan;
#   2. host: events, embedded controller, power devices and _PRT against
#      simulated PM1/GPE/EC registers (acpitest, asl/laptop.asl);
#   3. QEMU q35 and pc (i440fx) with asl/fakebat.asl loaded by -acpitable:
#      acpi-test.py (battery, AC, lid, thermal zone, tray icon,
#      WM_POWERBROADCAST, hot-plug GPE event, power button, S5);
#   4. host: the tables QEMU gave those machines (saved by `acpi dump`) swept
#      by amltest - every object and method must evaluate without parse errors.
#   5. s3.sh: suspend to RAM in QEMU (q35, pc, VMware SVGA, and machines that
#      must refuse); S3_SCENARIOS="" leaves it out.
# Uses the kernel build.sh made (OUT_DIR, default core/out). Work files:
# $W (default /tmp/acpi-test), screenshots and logs in $W/q35 and $W/pc.
# Needs iasl (apt-get install acpica-tools), gcc, mtools, qemu-system-x86, OVMF.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
O=$(cd "${1:-$core/out}" && pwd)
W=${W:-/tmp/acpi-test}
CC=${CC:-x86_64-w64-mingw32-gcc}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
for t in iasl gcc mformat mcopy qemu-system-x86_64; do
    command -v $t >/dev/null || { echo "FAIL acpi: missing $t (apt-get install acpica-tools gcc mtools qemu-system-x86)"; exit 1; }
done
[ -f "$O/BOOTX64.EFI" ] || { echo "FAIL acpi: $O/BOOTX64.EFI not found (run ./build.sh)"; exit 1; }
rm -rf "$W"; mkdir -p "$W/aml" "$W/q35" "$W/pc"
rc=0

echo "== ACPI: compiling the ASL test cases with iasl"
for f in "$here"/asl/*.asl; do
    n=$(basename "$f" .asl)
    if ! iasl -p "$W/aml/$n" "$f" > "$W/aml/$n.log" 2>&1; then cat "$W/aml/$n.log"; echo "FAIL acpi: iasl $n.asl"; exit 1; fi
done

echo "== ACPI: host tests (AML interpreter, events, EC, power devices)"
A="$core/drivers/acpi"
HOSTCC=${HOSTCC:-gcc}
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
echo 'int main(void){return 0;}' > "$W/san.c"
$HOSTCC $SAN -o "$W/san" "$W/san.c" 2>/dev/null && "$W/san" 2>/dev/null || SAN=""
HF="-std=gnu11 -O1 -g -Wall -Wextra -fno-builtin -fno-strict-aliasing $SAN -I$core/src -I$A -I$here"
if ! $HOSTCC $HF -o "$W/amltest" "$here/amltest.c" "$here/host_os.c" "$A/aml.c" "$A/aml_ops.c" "$A/aml_field.c" "$A/aml_res.c" 2> "$W/amltest.err" ||
   ! $HOSTCC $HF -o "$W/acpitest" "$here/acpitest.c" "$here/host_os.c" "$A/aml.c" "$A/aml_ops.c" "$A/aml_field.c" "$A/aml_res.c" \
        "$A/acpi_ev.c" "$A/acpi_pci.c" "$A/ec.c" "$A/power.c" 2> "$W/acpitest.err"; then
    cat "$W"/*.err; echo "FAIL acpi: the host tests do not compile"; exit 1
fi
"$W/amltest" unit "$W/aml" | sed 's/^/   /'; [ "${PIPESTATUS[0]}" = 0 ] || rc=1
"$W/acpitest" "$W/aml/laptop.aml" | sed 's/^/   /'; [ "${PIPESTATUS[0]}" = 0 ] || rc=1

echo "== ACPI: building the test programs and the boot image"
mkdir -p "$W/apps"
$CC -O2 -s -o "$W/apps/pwrstat.exe" "$here/apps/pwrstat.c" || exit 1
$CC -O2 -s -mwindows -o "$W/apps/pwrwin.exe" "$here/apps/pwrwin.c" || exit 1
truncate -s 32M "$W/esp.img"
mformat -i "$W/esp.img" -T 65536 -h 64 -s 32 -v PORTALS ::
mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
mcopy -i "$W/esp.img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$W/esp.img" "$O/apps/hello.exe" "$W"/apps/*.exe ::/PORTALS/APPS/
if ls "$O"/fonts/*.ttf >/dev/null 2>&1; then mmd -i "$W/esp.img" ::/PORTALS/FONTS; mcopy -i "$W/esp.img" "$O"/fonts/* ::/PORTALS/FONTS/; fi
printf '# ACPI test run (tests/acpi/run.sh)\r\nver\r\n' > "$W/STARTUP.TXT"
mcopy -i "$W/esp.img" "$W/STARTUP.TXT" ::/PORTALS/STARTUP.TXT
python3 "$core/tools/mkgpt.py" "$W/boot.img" "$W/esp.img" >/dev/null
rm -f "$W/esp.img"

for sc in ${ACPI_SCENARIOS:-q35 pc}; do
    echo "== ACPI: QEMU $sc with the fake battery SSDT (-acpitable)"
    cp "$OVMF_VARS" "$W/$sc/vars.fd"
    cp "$W/boot.img" "$W/$sc/boot.img"
    start=$(date +%s)
    timeout --kill-after=10 900 python3 "$here/acpi-test.py" --img "$W/$sc/boot.img" --code "$OVMF_CODE" --vars "$W/$sc/vars.fd" \
        --ssdt "$W/aml/fakebat.aml" --log "$W/$sc/serial.log" --out "$W/$sc" --scenario "$sc" --timeout 840 --extra "${QEMU_EXTRA:-}" || rc=1
    rm -f "$W/$sc/boot.img"
    echo "   finished in $(( $(date +%s) - start ))s; serial log and screenshots in $W/$sc"
    if ls "$W/$sc"/*-DSDT-*.aml >/dev/null 2>&1; then
        echo "== ACPI: host sweep over QEMU's $sc tables"
        "$W/amltest" sweep "$W/$sc"/*-DSDT-*.aml "$W/$sc"/*-SSDT-*.aml | sed 's/^/   /'; [ "${PIPESTATUS[0]}" = 0 ] || rc=1
    else echo "FAIL acpi: no tables dumped from $sc"; rc=1; fi
done
rm -f "$W/boot.img"
# suspend to RAM: s3.sh (its own machines); S3_SCENARIOS= to leave it out
if [ "${S3_SCENARIOS-all}" != "" ]; then
    [ "${S3_SCENARIOS-all}" = all ] && unset S3_SCENARIOS
    CORE_OUT="$O" "$here/s3.sh" || rc=1
fi
[ $rc = 0 ] && echo "== ACPI tests passed" || echo "== ACPI tests FAILED"
exit $rc
