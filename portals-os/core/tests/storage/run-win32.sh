#!/usr/bin/env bash
# run-win32.sh - storage milestone 2 in QEMU with the real kernel (out/BOOTX64.EFI
# from ./build.sh): Windows programs (mingw, tests/storage/apps/) use
# ReadDirectoryChangesW / change notifications (dirwatch), memory-mapped files
# and shared memory between processes (mmap) and write to an exFAT D: and an
# NTFS E: (fswrite, with ntfs_write = safe, then full). The data disk is GPT
# with both partitions; afterwards the host checks them: fsck.exfat and
# exfat-fuse, ntfsfix, ntfscheck.py and ntfs-3g must agree with what the
# programs wrote. Prints PASS/FAIL; exits 1 on failure.
set -uo pipefail
cd "$(dirname "$0")"
CORE=$(cd ../.. && pwd)
W=${W:-/tmp/storage-win32}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
TIMEOUT=${TIMEOUT:-420}
rm -rf "$W"; mkdir -p "$W/mnt"
fail=0
[ -f "$CORE/out/BOOTX64.EFI" ] || { echo "SKIP win32 storage: run ./build.sh first"; exit 0; }
for t in mkfs.exfat mkntfs ntfs-3g mount.exfat-fuse; do
    command -v $t >/dev/null || { echo "SKIP win32 storage: $t missing (exfatprogs, exfat-fuse, ntfs-3g)"; exit 0; }
done

echo "== win32 storage: building the test programs"
for p in dirwatch mmap fswrite; do
    x86_64-w64-mingw32-gcc -O2 -s -Wall -o "$W/$p.exe" "apps/$p.c" || exit 1
done

# ---- boot disk: the kernel, the programs, STARTUP.TXT ----
cat > "$W/STARTUP.TXT" <<'EOF'
drives
ntfs_write
dirwatch D:\WATCH
mmap D:
mmap E:
fswrite
ntfs_write full
fswrite full
ntfs_write safe
sync
shutdown
EOF
truncate -s 32M "$W/esp.img"
mformat -i "$W/esp.img" -T 65536 -h 64 -s 32 -v PORTALS ::
mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
mcopy -i "$W/esp.img" "$CORE/out/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$W/esp.img" "$W"/*.exe ::/PORTALS/APPS/
mcopy -i "$W/esp.img" "$W/STARTUP.TXT" ::/PORTALS/STARTUP.TXT
python3 "$CORE/tools/mkgpt.py" "$W/boot.img" "$W/esp.img" >/dev/null

# ---- data disk: exFAT (D:) and NTFS (E:) ----
head -c 200000 /dev/urandom > "$W/KNOWN.BIN"
truncate -s 64M "$W/exfat.img"; mkfs.exfat -L PORTALSX "$W/exfat.img" >/dev/null
l=$(losetup -f --show "$W/exfat.img" 2>/dev/null)
if mount.exfat-fuse "${l:-$W/exfat.img}" "$W/mnt" >/dev/null 2>&1; then
    mkdir -p "$W/mnt/TESTDATA"; cp "$W/KNOWN.BIN" "$W/mnt/TESTDATA/"
    umount "$W/mnt"
fi
[ -n "${l:-}" ] && losetup -d "$l"
truncate -s 64M "$W/ntfs.img"; mkntfs -F -Q -q -L PORTALSE "$W/ntfs.img" >/dev/null 2>&1
ntfs-3g "$W/ntfs.img" "$W/mnt" || { echo "SKIP win32 storage: ntfs-3g cannot mount"; exit 0; }
mkdir -p "$W/mnt/TestData" "$W/mnt/Small"
cp "$W/KNOWN.BIN" "$W/mnt/TestData/"
head -c 65536 /dev/zero > "$W/mnt/TestData/inplace.bin"
head -c 10000 /dev/zero | tr '\0' 'g' > "$W/mnt/TestData/grow.bin"
echo one > "$W/mnt/Small/one.txt"
umount "$W/mnt"
python3 mkdisk.py gpt "$W/data.img" "$W/exfat.img" "$W/ntfs.img"

# ---- boot ----
echo "== win32 storage: booting (timeout ${TIMEOUT}s)"
cp "$OVMF_VARS" "$W/vars.fd"
start=$(date +%s)
timeout --kill-after=5 "$TIMEOUT" qemu-system-x86_64 -machine q35 -m 512M -smp 2 $( [ -w /dev/kvm ] && echo -enable-kvm -cpu host ) \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" -drive if=pflash,format=raw,file="$W/vars.fd" \
    -drive format=raw,file="$W/boot.img" -drive if=none,id=dd,format=raw,file="$W/data.img" -device virtio-blk-pci,drive=dd \
    -serial file:"$W/serial.log" -display none -net none -no-reboot >/dev/null 2>&1
echo "   QEMU ran $(( $(date +%s) - start ))s"
LOG=$(tr -d '\r' < "$W/serial.log")
grep -E "^(ok|FAIL) |^\[(exfat|ntfs)\]|ntfs_write =|  E: NTFS|crashed|RESULT" <<<"$LOG" | sed 's/^/   /'
chk() { if grep -qF -- "$1" <<<"$LOG"; then echo "PASS $2"; else echo "FAIL $2 (no \"$1\")"; fail=1; fi; }
chk "RESULT dirwatch OK"   "ReadDirectoryChangesW (sync, overlapped + event, subtree, CancelIo), FindFirst/NextChangeNotification"
chk "RESULT mmap D: OK"    "memory-mapped files on exFAT D: (demand paging, flush, other processes, COW) + named shared memory"
chk "RESULT mmap E: OK"    "memory-mapped file on NTFS E: (safe mode)"
chk "RESULT fswrite OK"    "writing exFAT D: and NTFS E: (ntfs_write = safe)"
chk "RESULT fswrite full OK" "NTFS E: with ntfs_write = full (B-tree insertion in the root)"
chk "E: NTFS, read-write (ntfs_write = safe)" "shell: ntfs_write shows the setting and E:'s state"
chk "[portals] ACPI power off" "clean shutdown"

# ---- the host checks both partitions ----
python3 - "$W/data.img" "$W" <<'EOF'
import struct, sys
d = open(sys.argv[1], "rb")
d.seek(1024); ents = d.read(256)
for i, name in enumerate(("exfat-out.img", "ntfs-out.img")):
    first, last = struct.unpack_from("<QQ", ents, i * 128 + 32)
    d.seek(first * 512); open(sys.argv[2] + "/" + name, "wb").write(d.read((last - first + 1) * 512))
EOF
python3 - "$W" <<'EOF'
import sys
def pattern(n, seed):
    x, out = seed, bytearray(n)
    for i in range(n):
        x = (x * 1103515245 + 12345) & 0xFFFFFFFF
        out[i] = (x >> 16) & 0xFF
    return out
w = sys.argv[1]
open(w + "/pattern.bin", "wb").write(pattern(1 << 20, 7))
m = pattern(3 * 4096 + 100, 1); m[4096:4101] = b"HELLO"; m[-1] = 0x5A
open(w + "/mapped.bin", "wb").write(m)
g = bytearray(b"g" * 10000) + pattern(1 << 20, 7)[:100000]
open(w + "/grow.bin", "wb").write(g)
i = bytearray(65536); i[1000:1016] = b"PORTALS WAS HERE"
open(w + "/inplace.bin", "wb").write(i)
EOF
printf 'Hello from Portals Core!\r\n' > "$W/hello.txt"

out=$(fsck.exfat -n "$W/exfat-out.img" 2>&1)
if [ $? = 0 ] && grep -q ": clean" <<<"$out"; then echo "PASS exFAT D: fsck.exfat -n: $(grep clean <<<"$out" | sed 's/^.*: //')"
else echo "FAIL exFAT D: fsck.exfat:"; echo "$out" | sed 's/^/     /'; fail=1; fi
l=$(losetup -f --show "$W/exfat-out.img" 2>/dev/null)
if mount.exfat-fuse -o ro "${l:-$W/exfat-out.img}" "$W/mnt" >/dev/null 2>&1; then
    if cmp -s "$W/mnt/Portals Wrote This/Sub Folder/pattern.bin" "$W/pattern.bin" &&
       cmp -s "$W/mnt/Portals Wrote This/Sub Folder/Hello Again.txt" "$W/hello.txt" &&
       cmp -s "$W/mnt/MAPTEST/mapped.bin" "$W/mapped.bin" && [ -d "$W/mnt/WATCH/sub" ] && [ ! -e "$W/mnt/temp.tmp" ]; then
        echo "PASS exFAT D: exfat-fuse reads what the programs wrote (1 MB file, mapped file, folders)"
    else echo "FAIL exFAT D: exfat-fuse read-back"; ls -laR "$W/mnt" | head -30 | sed 's/^/     /'; fail=1; fi
    umount "$W/mnt"
else echo "FAIL exFAT D: cannot mount the result"; fail=1; fi
[ -n "${l:-}" ] && losetup -d "$l"

out=$(ntfsfix -n "$W/ntfs-out.img" 2>&1)
if [ $? = 0 ] && ! grep -qiE "dirty|corrupt|error|fail|mismatch" <<<"$out"; then echo "PASS NTFS E: ntfsfix -n: clean (not dirty, \$MFTMirr matches)"
else echo "FAIL NTFS E: ntfsfix -n:"; echo "$out" | sed 's/^/     /'; fail=1; fi
out=$(python3 ntfscheck.py "$W/ntfs-out.img" --clean 2>&1)
if [ $? = 0 ]; then echo "PASS NTFS E: ntfscheck.py: $(head -n 1 <<<"$out" | sed 's/^ntfscheck: //')"
else echo "FAIL NTFS E: ntfscheck.py:"; echo "$out" | sed 's/^/     /'; fail=1; fi
if ntfs-3g -o ro "$W/ntfs-out.img" "$W/mnt" 2>/dev/null; then
    if cmp -s "$W/mnt/TestData/inplace.bin" "$W/inplace.bin" && cmp -s "$W/mnt/TestData/grow.bin" "$W/grow.bin" &&
       cmp -s "$W/mnt/Small/from portals.txt" "$W/hello.txt" && cmp -s "$W/mnt/Small/mapped.bin" "$W/mapped.bin" &&
       cmp -s "$W/mnt/New Folder From Portals/pattern.bin" "$W/pattern.bin" && cmp -s "$W/mnt/New Folder From Portals/moved.txt" "$W/hello.txt" &&
       [ "$(ls "$W/mnt/New Folder From Portals" | wc -l)" = 62 ] && cmp -s "$W/mnt/TestData/KNOWN.BIN" "$W/KNOWN.BIN"; then
        echo "PASS NTFS E: ntfs-3g reads what the programs wrote (in place, appended, mapped, new folder with 62 files)"
    else echo "FAIL NTFS E: ntfs-3g read-back"; ls -la "$W/mnt" "$W/mnt/Small" "$W/mnt/TestData" | sed 's/^/     /'; fail=1; fi
    umount "$W/mnt"
else echo "FAIL NTFS E: ntfs-3g cannot mount the result"; fail=1; fi

[ $fail = 0 ] && echo "== win32 storage tests passed" || echo "== win32 storage tests FAILED (log: $W/serial.log)"
exit $fail
