#!/usr/bin/env bash
# run.sh [OUT_DIR [MODE...]] - USB tests of Portals Core in QEMU (keyboard,
# mouse, tablet, hub, two USB sticks, hot-plug) on one kind of host
# controller per run: MODE = xhci (default), ehci-uhci (ICH9 EHCI + UHCI
# companions), ehci (EHCI alone), uhci (PIIX3), ohci (see usb-test.py).
# Uses the kernel and test programs build.sh made (OUT_DIR, default
# core/out); makes a boot image and two stick images in $W/MODE (default
# /tmp/usb-test), runs usb-test.py, then checks on the host (mtools,
# fsck.fat) what Portals wrote to the stick. Screenshots and the serial log:
# $W/MODE/out. Prints PASS/FAIL; exit 1 on failure.
# USB_MACHINE=q35 keeps the PS/2 controller; QEMU_EXTRA="-smp 2" etc.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
O=$(cd "${1:-$core/out}" && pwd)
shift || true
MODES=("$@"); [ ${#MODES[@]} -gt 0 ] || MODES=(xhci)
WBASE=${W:-/tmp/usb-test}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
for t in mformat mcopy mtype mkfs.fat fsck.fat qemu-system-x86_64; do
    command -v $t >/dev/null || { echo "FAIL usb: missing $t (apt-get install mtools dosfstools qemu-system-x86)"; exit 1; }
done
[ -f "$O/BOOTX64.EFI" ] || { echo "FAIL usb: $O/BOOTX64.EFI not found (run ./build.sh)"; exit 1; }
rc=0
for mode in "${MODES[@]}"; do
    W=$WBASE/$mode
    rm -rf "$W"; mkdir -p "$W/out"

    echo "== USB ($mode): making the boot image and two USB sticks in $W"
    truncate -s 32M "$W/esp.img"
    mformat -i "$W/esp.img" -T 65536 -h 64 -s 32 -v PORTALS ::
    mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
    mcopy -i "$W/esp.img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
    mcopy -i "$W/esp.img" "$O/apps/input.exe" "$O/apps/hello.exe" ::/PORTALS/APPS/
    mcopy -i "$W/esp.img" "$here/STARTUP-USB.TXT" ::/PORTALS/STARTUP.TXT
    python3 "$core/tools/mkgpt.py" "$W/boot.img" "$W/esp.img" >/dev/null
    crc() { python3 -c "import zlib,sys; print('%08x' % zlib.crc32(open(sys.argv[1],'rb').read()))" "$1"; }
    # stick 1: MBR partition table, FAT32 partition at 1 MiB (like a real stick)
    head -c 300000 /dev/urandom > "$W/KNOWN.BIN"
    mkfs.fat -C -F 32 -n PORTALSUSB "$W/fat.img" 66000 >/dev/null
    mcopy -i "$W/fat.img" "$W/KNOWN.BIN" ::/KNOWN.BIN
    python3 "$core/tests/storage/mkdisk.py" mbr "$W/stick.img" "$W/fat.img" >/dev/null
    # stick 2: FAT16 on the whole device, no partition table (behind the hub)
    printf 'A small file on the second stick.\r\n' > "$W/SMALL.TXT"
    mkfs.fat -C -F 16 -n SMALLUSB "$W/stick2.img" 16384 >/dev/null
    mcopy -i "$W/stick2.img" "$W/SMALL.TXT" ::/SMALL.TXT
    printf 'Written by Portals over USB\r\n' > "$W/expect-written.txt"

    cp "$OVMF_VARS" "$W/vars.fd"
    echo "== USB ($mode): booting with keyboard, mouse, hub, tablet, two sticks (no PS/2)"
    start=$(date +%s)
    timeout --kill-after=10 900 python3 "$here/usb-test.py" --img "$W/boot.img" --code "$OVMF_CODE" --vars "$W/vars.fd" \
        --stick "$W/stick.img" --stick2 "$W/stick2.img" --crc "$(crc "$W/KNOWN.BIN")" --crc2 "$(crc "$W/SMALL.TXT")" \
        --written-crc "$(crc "$W/expect-written.txt")" --log "$W/out/serial.log" --out "$W/out" --timeout 840 \
        --machine "${USB_MACHINE:-q35,i8042=off}" --extra "${QEMU_EXTRA:-}" --mode "$mode" || rc=1
    echo "   finished in $(( $(date +%s) - start ))s; serial log and screenshots in $W/out"

    # what Portals wrote, seen from the host
    if mtype -i "$W/stick.img@@1M" ::/WRITTEN.TXT 2>/dev/null | cmp -s - "$W/expect-written.txt"; then
        echo "PASS host ($mode): mtools reads the file Portals wrote to the USB stick"
    else echo "FAIL host ($mode): WRITTEN.TXT on the stick missing or different"; rc=1; fi
    python3 -c 'import sys; open(sys.argv[2], "wb").write(open(sys.argv[1], "rb").read()[1 << 20:])' "$W/stick.img" "$W/fat-out.img"
    out=$(fsck.fat -n "$W/fat-out.img" 2>&1); frc=$?
    if [ $frc = 0 ] && ! grep -qiE "differ|wrong|invalid|lost|bad|orphan|free cluster summary" <<<"$out"; then
        echo "PASS host ($mode): fsck.fat -n finds the stick's file system clean"
    else echo "FAIL host ($mode): fsck.fat:"; echo "$out" | sed 's/^/     /'; rc=1; fi
done
[ $rc = 0 ] && echo "== USB tests passed (${MODES[*]})" || echo "== USB tests FAILED (${MODES[*]})"
exit $rc
