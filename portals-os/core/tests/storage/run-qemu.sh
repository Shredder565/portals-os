#!/usr/bin/env bash
# run-qemu.sh - boot the storage drivers in QEMU (OVMF, q35) with a test
# disk attached as virtio-blk, then AHCI, then NVMe. The kernel (the
# storage code + ktest/kshim.c, built in a scratch dir) lists the disks,
# reads the GPT, mounts the boot partition as C:, the test disk's FAT32
# partition as D: and its NTFS partition as E:, checks a known file's
# checksum and writes files. Afterwards the host checks the FAT32
# partition with fsck.fat and mtools. Prints PASS/FAIL; exits 1 on failure.
#
#   ./run-qemu.sh [virtio] [ahci] [nvme] [polled] [win32]   (default: all;
#   "polled" = NVMe and AHCI with a kernel that offers no interrupts;
#   "win32" = run-win32.sh: the real kernel, Windows programs on exFAT D: and
#   NTFS E:, change notices, memory-mapped files)
# Needs: x86_64-w64-mingw32-gcc, qemu-system-x86_64, OVMF, mtools,
#        dosfstools, python3; ntfs-3g for the NTFS partition (optional).
set -uo pipefail
cd "$(dirname "$0")"
HERE=$(pwd); CORE=$(cd ../.. && pwd)
W=${W:-/tmp/storage-build}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
MODES=${*:-virtio ahci nvme polled win32}
rm -rf "$W"; mkdir -p "$W"
fail=0

# ---- 1. the test kernel (scratch dir; nothing in core/ is modified) --------
echo "== building the test kernel in $W"
cp "$CORE/src/efi.h" "$W/"
CFLAGS=(-std=gnu11 -O2 -Wall -Wextra -Wno-comment -ffreestanding -fno-builtin -nostdlib -fno-stack-protector
        -fno-stack-check -mno-stack-arg-probe -mno-red-zone -fno-asynchronous-unwind-tables
        -fno-tree-loop-distribute-patterns -fno-strict-aliasing -I"$W")
STORAGE_SRC=("$CORE"/drivers/storage/*.c "$CORE"/fs/*.c)
x86_64-w64-mingw32-gcc "${CFLAGS[@]}" -nostdlib -Wl,--subsystem,10 -e efi_main -s -o "$W/BOOTX64.EFI" \
    ktest/kshim.c ktest/ktest.c "${STORAGE_SRC[@]}" || exit 1
echo "   BOOTX64.EFI: $(stat -c %s "$W/BOOTX64.EFI") bytes"
mkdir -p "$W/polled"
x86_64-w64-mingw32-gcc "${CFLAGS[@]}" -DSHIM_NO_IRQ -nostdlib -Wl,--subsystem,10 -e efi_main -s -o "$W/polled/BOOTX64.EFI" \
    ktest/kshim.c ktest/ktest.c "${STORAGE_SRC[@]}" || exit 1

# ---- 2. boot disk: GPT + ESP (with \PORTALS so it looks like Portals') -----
truncate -s 32M "$W/esp.img"
mformat -i "$W/esp.img" -v PORTALS ::
mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS
mcopy -i "$W/esp.img" "$W/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
python3 mkdisk.py gpt "$W/boot.img" "$W/esp.img"
mcopy -o -i "$W/esp.img" "$W/polled/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
python3 mkdisk.py gpt "$W/boot-polled.img" "$W/esp.img"

# ---- 3. test disk: GPT with a FAT32 and (if we can make one) an NTFS partition
head -c 200000 /dev/urandom > "$W/KNOWN.BIN"
python3 -c "import zlib,sys; print('%08x' % zlib.crc32(open(sys.argv[1],'rb').read()))" "$W/KNOWN.BIN" > "$W/KNOWN.CRC"
mkfs.fat -C -F 32 -n PORTALSD "$W/fat.img" 66000 >/dev/null
mmd -i "$W/fat.img" ::/TESTDATA
mcopy -i "$W/fat.img" "$W/KNOWN.BIN" "$W/KNOWN.CRC" ::/TESTDATA/
parts=("$W/fat.img")
if command -v mkntfs >/dev/null; then
    truncate -s 32M "$W/ntfs.img"; mkntfs -F -Q -q -L PORTALSE "$W/ntfs.img" >/dev/null 2>&1
    mkdir -p "$W/mnt"
    if ntfs-3g "$W/ntfs.img" "$W/mnt" 2>/dev/null; then
        mkdir "$W/mnt/TestData"; cp "$W/KNOWN.BIN" "$W/KNOWN.CRC" "$W/mnt/TestData/"
        umount "$W/mnt" || fusermount -u "$W/mnt"
        parts+=("$W/ntfs.img")
    else echo "   (no NTFS partition: ntfs-3g cannot mount here)"; fi
fi
python3 mkdisk.py gpt "$W/data-clean.img" "${parts[@]}"

# What Portals is asked to write (the host compares against these).
printf 'Hello from Portals Core!\r\n' > "$W/expect-hello.txt"
python3 - "$W/expect-pattern.bin" <<'EOF'
import sys
x, out = 1, bytearray(1 << 20)
for i in range(len(out)):
    x = (x * 1103515245 + 12345) & 0xFFFFFFFF
    out[i] = (x >> 16) & 0xFF
open(sys.argv[1], "wb").write(out)
EOF

# ---- 4. boot once per controller --------------------------------------------
for mode in $MODES; do
    case $mode in
        win32)  continue ;;
        virtio) DEV=(-device virtio-blk-pci,drive=d) ;;
        ahci)   DEV=(-device ahci,id=ahci -device ide-hd,drive=d,bus=ahci.0) ;;
        nvme)   DEV=(-device nvme,serial=portals1,drive=d) ;;
        polled) DEV=(-device nvme,serial=portals1,drive=d) ;;
        *) echo "unknown mode $mode"; exit 2 ;;
    esac
    echo "== $mode"
    cp "$W/data-clean.img" "$W/data.img"
    cp "$OVMF_VARS" "$W/vars.fd"
    LOG="$W/serial-$mode.log"
    start=$(date +%s)
    timeout --kill-after=5 180 qemu-system-x86_64 -machine q35 -m 512M \
        -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" -drive if=pflash,format=raw,file="$W/vars.fd" \
        -drive format=raw,file="$W/$([ $mode = polled ] && echo boot-polled.img || echo boot.img)" \
        -drive if=none,id=d,format=raw,file="$W/data.img" "${DEV[@]}" \
        -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
        -serial file:"$LOG" -display none -net none -no-reboot >/dev/null 2>"$W/qemu-$mode.err"
    rc=$?
    echo "   QEMU ran $(( $(date +%s) - start ))s (exit code $rc; 1 = the kernel exited QEMU itself)"
    tr -d '\r' < "$LOG" | grep -E "^\[(storage|vfs)\]|^STORAGE disk" | sed 's/^/   /'
    tr -d '\r' < "$LOG" | grep -E "^(PASS|FAIL) " | sed "s/^\(PASS\|FAIL\) /\1 $mode: /"
    if ! grep -q "STORAGE-TEST DONE failures=0" "$LOG"; then
        echo "FAIL $mode: kernel self-test did not finish cleanly"; tail -n 20 "$LOG" | sed 's/^/     /'; fail=1; continue
    fi
    # The FAT32 partition is the first one: starts at 1 MiB.
    python3 - "$W/data.img" "$W/fat-out.img" <<'EOF'
import struct, sys
d = open(sys.argv[1], "rb")
d.seek(1024); entries = d.read(128)                      # partition entry 1 (table at LBA 2)
first, last = struct.unpack_from("<QQ", entries, 32)
d.seek(first * 512); open(sys.argv[2], "wb").write(d.read((last - first + 1) * 512))
EOF
    out=$(fsck.fat -n -V "$W/fat-out.img" 2>&1); rc=$?
    if [ $rc = 0 ] && ! grep -qiE "differ|wrong|invalid|lost|bad|orphan|free cluster summary" <<<"$out"; then
        echo "PASS $mode: host fsck.fat -n: volume clean after Portals wrote to it"
    else echo "FAIL $mode: fsck.fat:"; echo "$out" | sed 's/^/     /'; fail=1; fi
    if mtype -i "$W/fat-out.img" "::/Portals Wrote This/Hello From Portals Core.txt" | cmp -s - "$W/expect-hello.txt" &&
       mtype -i "$W/fat-out.img" "::/Portals Wrote This/Sub Folder/Hello Again.txt" | cmp -s - "$W/expect-hello.txt" &&
       mtype -i "$W/fat-out.img" "::/Portals Wrote This/Sub Folder/pattern.bin" | cmp -s - "$W/expect-pattern.bin"; then
        echo "PASS $mode: host mtools reads Portals' files byte for byte (text + 1 MB)"
    else echo "FAIL $mode: mtools content check"; fail=1; fi
done

case " $MODES " in *" win32 "*) ./run-win32.sh || fail=1 ;; esac

[ $fail = 0 ] && echo "== QEMU storage tests passed" || echo "== QEMU storage tests FAILED"
exit $fail
