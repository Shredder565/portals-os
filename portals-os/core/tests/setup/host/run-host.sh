#!/usr/bin/env bash
# run-host.sh - drivers/setup on the build machine (ASan/UBSan): partition tables with the
# power cut after every write, the formatters, fuzzing (test_setup.c); then images made by
# our formatters judged by ntfsfix, ntfsinfo, ntfscheck.py, fsck.fat - and written to
# with ntfs-3g's ntfscp - and real file systems (mkfs.ext4, mkfs.btrfs, mkswap, mkntfs) told apart.
#   tests/setup/host/run-host.sh [FUZZ_ROUNDS]
set -u
HERE=$(cd "$(dirname "$0")" && pwd); C=$HERE/../../..
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
gcc -std=gnu11 -g -O1 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -DKG_HOST -o "$W/t" "$HERE/test_setup.c" \
    "$C"/drivers/setup/{disktab,probe,mkfs,upcase}.c || exit 1
fail=0
ok() { echo "PASS setup host: $1"; }
bad() { echo "FAIL setup host: $1"; fail=1; }
"$W/t" "${1:-100000}" || fail=1
for mb in 64 700 5000 3000000; do                      # 3 TB as a sparse file
    truncate -s ${mb}M "$W/n.img"
    "$W/t" ntfs "$W/n.img" 0 $((mb * 2048)) || { bad "mkfs_ntfs $mb MB"; continue; }
    r=""
    [ $mb -gt 1000 ] || python3 "$C/tests/storage/ntfscheck.py" "$W/n.img" --clean >"$W/log" 2>&1 || r="ntfscheck.py"
    if command -v ntfsfix >/dev/null; then ntfsfix -n "$W/n.img" >>"$W/log" 2>&1 || r="$r ntfsfix"; ntfsinfo -m "$W/n.img" >>"$W/log" 2>&1 || r="$r ntfsinfo"; fi
    if command -v ntfscp >/dev/null && [ $mb -lt 100000 ]; then           # ntfs-3g writes to it
        head -c 20000000 /dev/urandom >"$W/f"
        for i in 1 2 3; do ntfscp -q "$W/n.img" "$W/f" "file$i.bin" >>"$W/log" 2>&1 || r="$r ntfscp"; done
        ntfscat "$W/n.img" file2.bin 2>/dev/null | cmp -s - "$W/f" || r="$r ntfscat"
        [ $mb -gt 1000 ] || python3 "$C/tests/storage/ntfscheck.py" "$W/n.img" >>"$W/log" 2>&1 || r="$r ntfscheck-after"
    fi
    [ -z "$r" ] && ok "NTFS, $mb MB: ntfscheck.py (up to 1 GB), ntfsfix, ntfsinfo, ntfscp are content" || { bad "NTFS $mb MB: $r"; tail -5 "$W/log"; }
    rm -f "$W/n.img"
done
for mb in 40 100 1000; do
    truncate -s ${mb}M "$W/f.img"
    "$W/t" fat "$W/f.img" 0 $((mb * 2048)) && fsck.fat -n "$W/f.img" >"$W/log" 2>&1 && mcopy -i "$W/f.img" "$HERE/test_setup.c" ::/x.c && fsck.fat -n "$W/f.img" >"$W/log" 2>&1 \
        && ok "FAT32, $mb MB: fsck.fat and mcopy are content" || { bad "FAT32 $mb MB"; cat "$W/log"; }
    rm -f "$W/f.img"
done
# what is on a disk: made by the real tools
if command -v parted >/dev/null; then
    truncate -s 700M "$W/d.img"
    parted -s "$W/d.img" mklabel gpt mkpart ESP fat32 1MiB 101MiB set 1 esp on mkpart a 101MiB 201MiB mkpart b 201MiB 351MiB mkpart c 351MiB 361MiB mkpart d 361MiB 461MiB mkpart e 461MiB 471MiB mkpart f 471MiB 481MiB mkpart g 481MiB 491MiB
    part() { dd if="$1" of="$W/d.img" bs=1M seek="$2" conv=notrunc status=none; rm -f "$1"; }
    truncate -s 100M "$W/p"; mkfs.ext4 -q "$W/p"; part "$W/p" 101
    truncate -s 150M "$W/p"; mkfs.btrfs -q "$W/p" >/dev/null 2>&1; part "$W/p" 201
    truncate -s 10M "$W/p"; mkswap "$W/p" >/dev/null 2>&1; part "$W/p" 351
    truncate -s 100M "$W/p"; mkntfs -q -F "$W/p" >/dev/null 2>&1; part "$W/p" 361
    truncate -s 10M "$W/p"; printf 'LUKS\272\276\0\2' | dd of="$W/p" conv=notrunc status=none; part "$W/p" 461
    truncate -s 10M "$W/p"; printf '\353\130\220-FVE-FS-' | dd of="$W/p" conv=notrunc status=none; part "$W/p" 471
    truncate -s 10M "$W/p"; printf 'LABELONE' | dd of="$W/p" bs=1 seek=512 conv=notrunc status=none; printf 'LVM2 001' | dd of="$W/p" bs=1 seek=536 conv=notrunc status=none; part "$W/p" 481
    got=$("$W/t" what "$W/d.img")
    want='GPT; 1 EFI system partition (empty); 2 Linux files (ext4); 3 Linux files (Btrfs); 4 Linux swap space; 5 files (NTFS); 6 encrypted Linux (LUKS) [crypt]; 7 encrypted with BitLocker (Windows) [crypt]; 8 Linux LVM (may belong together with other disks) [raid]'
    [ "$got" = "$want" ] && ok "ext4, Btrfs, swap, NTFS, LUKS, BitLocker, LVM told apart; parted's GPT understood" || { bad "what is on the disk"; echo "  got  $got"; echo "  want $want"; }
fi
[ $fail = 0 ] && echo "== setup host tests: all passed" || echo "== setup host tests: FAILED"
exit $fail
