#!/usr/bin/env bash
# s3.sh - suspend to RAM (ACPI S3) in QEMU: tests/acpi/s3-test.py on q35, pc,
# VMware SVGA, and machines that must refuse. Called by run.sh; run ./build.sh first.
#   S3_SCENARIOS="q35 pc vmware refuse" (default), QEMU_EXTRA=..., CORE_OUT=folder of BOOTX64.EFI
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
W=${S3_WORK:-/tmp/portals-s3-test}
O=${CORE_OUT:-$core/out}
CC=${CC:-x86_64-w64-mingw32-gcc}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
for t in mformat mcopy mkfs.fat fsck.fat qemu-system-x86_64; do command -v $t >/dev/null || { echo "FAIL s3: missing $t"; exit 1; }; done
[ -f "$O/BOOTX64.EFI" ] || { echo "FAIL s3: $O/BOOTX64.EFI not found (run ./build.sh)"; exit 1; }
mkdir -p "$W"
rc=0
$CC -O2 -s -o "$W/s3app.exe" "$here/apps/s3app.c" -lgdi32 || exit 1
truncate -s 0 "$W/esp.img"; truncate -s 40M "$W/esp.img"
mformat -i "$W/esp.img" -T 81920 -h 64 -s 32 -v PORTALS ::
mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS ::/PORTALS/SYSTEM
mcopy -i "$W/esp.img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$W/esp.img" "$O/apps/hello.exe" "$O/apps/smp.exe" "$W/s3app.exe" ::/PORTALS/APPS/
if ls "$O"/fonts/*.ttf >/dev/null 2>&1; then mmd -i "$W/esp.img" ::/PORTALS/FONTS; mcopy -i "$W/esp.img" "$O"/fonts/* ::/PORTALS/FONTS/; fi
printf '# S3 test run (tests/acpi/s3.sh)\r\nver\r\n' > "$W/STARTUP.TXT"
mcopy -i "$W/esp.img" "$W/STARTUP.TXT" ::/PORTALS/STARTUP.TXT
python3 "$core/tools/mkgpt.py" "$W/boot.img" "$W/esp.img" >/dev/null
for sc in ${S3_SCENARIOS:-q35 pc vmware refuse}; do
    echo "== S3: QEMU $sc"
    cp "$OVMF_VARS" "$W/vars.fd"; cp "$W/boot.img" "$W/b.img"
    for d in d e usb; do                                   # empty 40 MB FAT32 disks
        truncate -s 0 "$W/disk-$d.img"; truncate -s 40000K "$W/disk-$d.img"
        mkfs.fat -F 32 -n "S3$d" "$W/disk-$d.img" >/dev/null 2>&1
    done
    start=$(date +%s)
    timeout --kill-after=10 "${S3_TIMEOUT:-1500}" python3 "$here/s3-test.py" --scenario "$sc" --img "$W/b.img" \
        --d "$W/disk-d.img" --e "$W/disk-e.img" --usb "$W/disk-usb.img" \
        --code "$OVMF_CODE" --vars "$W/vars.fd" --out "$W" --extra "${QEMU_EXTRA:-}" || rc=1
    if [ "$sc" = q35 ] || [ "$sc" = pc ]; then
        for d in d e usb; do
            if out=$(fsck.fat -n "$W/disk-$d.img" 2>&1) && ! grep -qiE "differ|wrong|invalid|lost|bad|orphan|dirty" <<<"$out"; then
                echo "PASS $sc: fsck.fat: disk-$d.img is clean after the sleeps"
            else echo "FAIL $sc: fsck.fat disk-$d.img:"; echo "$out" | sed 's/^/     /'; rc=1; fi
        done
    fi
    echo "   finished in $(( $(date +%s) - start ))s; serial logs and screenshots in $W"
done
for f in esp.img boot.img b.img disk-d.img disk-e.img disk-usb.img vars.fd; do rm -f "${W:?}/$f"; done
[ $rc = 0 ] && echo "== S3 tests passed" || echo "== S3 tests FAILED"
exit $rc
