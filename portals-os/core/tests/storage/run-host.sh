#!/usr/bin/env bash
# run-host.sh - unit tests of the partition code and the file systems on the
# build machine (gcc), against images made with mkfs.fat / mtools / mkntfs.
# After the FAT tests, fsck.fat must find the volume clean and mtools must
# read back what Portals wrote. Prints PASS/FAIL lines; exits 1 on failure.
#
# Needs: gcc, dosfstools (mkfs.fat, fsck.fat), mtools, python3;
#        for NTFS: ntfs-3g (mkntfs + a FUSE mount, else ntfscp) - skipped if missing.
set -uo pipefail
cd "$(dirname "$0")"
CORE=../..
W=${W:-/tmp/portals-storage-host}
rm -rf "$W"; mkdir -p "$W"
fail=0

echo "== building test_host"
gcc -std=gnu11 -O1 -g -Wall -Wextra -DKG_HOST -I"$CORE/drivers/storage" -o "$W/test_host" test_host.c host_glue.c \
    "$CORE/drivers/storage/blk.c" "$CORE/drivers/storage/part.c" "$CORE/drivers/storage/bcache.c" \
    "$CORE"/fs/*.c || exit 1

# Test data: a random binary with its crc32, and a long-named text file.
head -c 150000 /dev/urandom > "$W/KNOWN.BIN"
python3 -c "import zlib,sys; print('%08x' % zlib.crc32(open(sys.argv[1],'rb').read()))" "$W/KNOWN.BIN" > "$W/KNOWN.CRC"
printf 'long name contents\n' > "$W/lfn.txt"

populate() {   # populate IMAGE[@@OFFSET]
    mmd -i "$1" ::/TESTDATA
    mcopy -i "$1" "$W/KNOWN.BIN" "$W/KNOWN.CRC" ::/TESTDATA/
    mcopy -i "$1" "$W/lfn.txt" "::/TESTDATA/A long file name with spaces.txt"
}

fat_case() {   # fat_case NAME MKFS_ARGS SIZE_KB
    local name=$1 args=$2 size=$3 img="$W/$1.img" exp="$W/$1.expect"
    echo "== $name"
    rm -f "$img"; mkfs.fat -C $args -n PORTALSTST "$img" "$size" >/dev/null || { echo "FAIL mkfs $name"; fail=1; return; }
    populate "$img"
    mkdir -p "$exp"
    "$W/test_host" fat "$img" "$exp" | sed "s/^/   /" | sed "s/^   PASS/PASS/; s/^   FAIL/FAIL/"
    [ "${PIPESTATUS[0]}" = 0 ] || fail=1
    local out; out=$(fsck.fat -n -V "$img" 2>&1); local rc=$?
    if [ $rc = 0 ] && ! grep -qiE "differ|wrong|invalid|lost|bad|orphan|free cluster summary" <<<"$out"; then
        echo "PASS $name: fsck.fat -n reports the volume clean"
    else echo "FAIL $name: fsck.fat:"; echo "$out" | sed 's/^/     /'; fail=1; fi
    if mtype -i "$img" "::/New Folder/Sub Dir/deeper/deepest/Hello World.txt" | cmp -s - "$exp/hello.txt" &&
       mdir -b -i "$img" "::/New Folder" | grep -q "/MOVED.TXT$" &&
       mtype -i "$img" "::/keep this big file.bin" | cmp -s - "$exp/big.bin"; then
        echo "PASS $name: mtools reads the file Portals wrote (long names, deep dirs)"
    else echo "FAIL $name: mtools could not read back Portals' files"; fail=1; fi
}

fat_case fat32 "-F 32 -s 1" 70000
fat_case fat16 "-F 16" 20000
fat_case fat12 "-F 12" 3000
fat_case fat32-4k "-F 32 -s 8" 300000

echo "== block cache: write order and power cuts"
gcc -std=gnu11 -O1 -g -Wall -Wextra -DKG_HOST -I"$CORE/drivers/storage" -o "$W/test_cache" test_cache.c host_glue.c \
    "$CORE/drivers/storage/blk.c" "$CORE/drivers/storage/part.c" "$CORE/drivers/storage/bcache.c" \
    "$CORE"/fs/*.c || exit 1
for t in "fat16 -F 16 -s 1 8000" "fat32 -F 32 -s 1 40000" "fat12 -F 12 -s 2 3000"; do
    set -- $t
    img="$W/cache-$1.img"; rm -f "$img"
    mkfs.fat -C $2 $3 $4 $5 -n CACHETST "$img" $6 >/dev/null
    "$W/test_cache" "$img" "$W" | grep -vE "^\[(storage|vfs)\]" | sed "s/^\(PASS\|FAIL\) /\1 cache $1: /; s/^\([^PF]\)/   \1/"
    [ "${PIPESTATUS[0]}" = 0 ] || fail=1
    out=$(fsck.fat -n "$img" 2>&1)
    if [ $? = 0 ] && ! grep -qiE "differ|wrong|invalid|lost|bad|orphan|free cluster summary" <<<"$out"; then echo "PASS cache $1: final image clean"
    else echo "FAIL cache $1: fsck.fat:"; echo "$out" | sed 's/^/     /'; fail=1; fi
done

# ---- exFAT: mkfs.exfat + exfat-fuse put known files on; Portals writes; then
# fsck.exfat must find the volume clean and a FUSE mount must read back exactly
# the tree the shadow model expects.
# exfat-fuse refuses image files when run as root ("block device required"): use a loop device then.
exmount() {   # exmount IMG MNT [ro]
    local opt=() l; [ "${3:-}" = ro ] && opt=(-o ro)
    mount.exfat-fuse "${opt[@]}" "$1" "$2" 2>/dev/null && return 0
    l=$(losetup -f --show "$1" 2>/dev/null) || return 1
    if mount.exfat-fuse "${opt[@]}" "$l" "$2" >/dev/null 2>&1; then echo "$l" > "$2.loop"; return 0; fi
    losetup -d "$l"; return 1
}
exumount() {
    umount "$1" 2>/dev/null || fusermount -u "$1" 2>/dev/null
    if [ -f "$1.loop" ]; then losetup -d "$(cat "$1.loop")" 2>/dev/null; rm -f "$1.loop"; fi
}
exfat_case() {   # exfat_case NAME SIZE CLUSTER FUZZ_OPS
    local name=$1 img="$W/$1.img" exp="$W/$1.expect" mnt="$W/$1.mnt"
    echo "== $name (cluster $3)"
    rm -rf "$img" "$exp"; mkdir -p "$exp" "$mnt"
    truncate -s "$2" "$img"; mkfs.exfat -c "$3" -L PORTALSX "$img" >/dev/null || { echo "FAIL mkfs.exfat $name"; fail=1; return; }
    if exmount "$img" "$mnt"; then
        mkdir -p "$mnt/TESTDATA"; cp "$W/KNOWN.BIN" "$W/KNOWN.CRC" "$mnt/TESTDATA/"
        cp "$W/lfn.txt" "$mnt/TESTDATA/A long file name with spaces.txt"
        exumount "$mnt"
    else echo "SKIP $name: no FUSE (exfat-fuse) to put known files on"; return; fi
    "$W/test_host" exfat "$img" "$exp" "$4" | sed "s/^/   /" | sed "s/^   PASS/PASS $name:/; s/^   FAIL/FAIL $name:/"
    [ "${PIPESTATUS[0]}" = 0 ] || fail=1
    local out; out=$(fsck.exfat -n "$img" 2>&1); local rc=$?
    if [ $rc = 0 ] && grep -q "clean" <<<"$out"; then echo "PASS $name: fsck.exfat -n: $(grep clean <<<"$out" | sed 's/^.*: //')"
    else echo "FAIL $name: fsck.exfat (rc $rc):"; echo "$out" | sed 's/^/     /'; fail=1; fi
    if exmount "$img" "$mnt" ro; then
        if cmp -s "$mnt/New Folder/Sub Dir/deeper/Hello World.txt" "$exp/hello.txt" && cmp -s "$mnt/big.bin" "$exp/big.bin" &&
           [ -f "$mnt/New Folder/MOVED.TXT" ]; then echo "PASS $name: exfat-fuse reads Portals' files (deep dirs, fragmented file)"
        else echo "FAIL $name: exfat-fuse read-back"; fail=1; fi
        if [ "$4" != 0 ]; then
            if diff -r "$mnt/FUZZ" "$exp/tree/FUZZ" >"$W/$1.diff" 2>&1; then echo "PASS $name: exfat-fuse sees exactly the fuzz model's tree"
            else echo "FAIL $name: fuzz tree differs:"; head -n 10 "$W/$1.diff" | sed 's/^/     /'; fail=1; fi
        fi
        exumount "$mnt"
    else echo "SKIP $name: cannot mount for read-back"; fi
}
if command -v mkfs.exfat >/dev/null && command -v mount.exfat-fuse >/dev/null; then
    exfat_case exfat 96M 4K 1500
    exfat_case exfat-512 24M 512 600
    exfat_case exfat-64k 200M 64K 600
else echo "SKIP exfat: needs exfatprogs and exfat-fuse"; fi

if command -v mkfs.exfat >/dev/null; then
    for t in "512 16M" "4K 24M"; do
        set -- $t
        img="$W/cache-exfat-$1.img"; rm -f "$img"; truncate -s "$2" "$img"; mkfs.exfat -c "$1" -L CACHETST "$img" >/dev/null
        "$W/test_cache" "$img" "$W" exfat | grep -vE "^\[(storage|vfs)\]" | sed "s/^\(PASS\|FAIL\) /\1 cache exfat-$1: /; s/^\([^PF]\)/   \1/; s/fsck.fat/fsck.exfat/"
        [ "${PIPESTATUS[0]}" = 0 ] || fail=1
        out=$(fsck.exfat -n "$img" 2>&1)
        if [ $? = 0 ] && grep -q ": clean" <<<"$out"; then echo "PASS cache exfat-$1: final image clean"
        else echo "FAIL cache exfat-$1: fsck.exfat:"; echo "$out" | sed 's/^/     /'; fail=1; fi
    done
fi

echo "== partitions"
for i in 1 2 3 4 5; do
    rm -f "$W/p$i.img"; mkfs.fat -C -n "PART$i" "$W/p$i.img" 8000 >/dev/null; populate "$W/p$i.img"
done
python3 mkdisk.py gpt "$W/gpt.img" "$W/p1.img" "$W/p2.img"
"$W/test_host" parts "$W/gpt.img" 2 | grep -E "^(PASS|FAIL)" | sed 's/^\(....\) /\1 GPT: /'; [ "${PIPESTATUS[0]}" = 0 ] || fail=1
python3 mkdisk.py mbr "$W/mbr.img" "$W"/p{1,2,3,4,5}.img
"$W/test_host" parts "$W/mbr.img" 5 | grep -E "^(PASS|FAIL)" | sed 's/^\(....\) /\1 MBR+EBR: /'; [ "${PIPESTATUS[0]}" = 0 ] || fail=1
cp "$W/fat32.img" "$W/whole.img"
"$W/test_host" parts "$W/whole.img" 1 | grep -E "^(PASS|FAIL)" | sed 's/^\(....\) /\1 no table: /'; [ "${PIPESTATUS[0]}" = 0 ] || fail=1

echo "== ntfs"
if command -v mkntfs >/dev/null; then
    img="$W/ntfs.img"; mnt="$W/mnt"
    truncate -s 64M "$img"; mkntfs -F -Q -q -L PORTALSNT "$img" >/dev/null 2>&1
    head -c 3000000 /dev/urandom > "$W/big.bin"
    python3 -c "import zlib,sys; print('%08x' % zlib.crc32(open(sys.argv[1],'rb').read()))" "$W/big.bin" > "$W/big.crc"
    mkdir -p "$mnt"
    if ntfs-3g "$img" "$mnt" 2>/dev/null; then
        mkdir -p "$mnt/TestData" "$mnt/Many" "$mnt/Deep/A/B/C/D" "$mnt/Small"
        cp "$W/KNOWN.BIN" "$mnt/TestData/KNOWN.BIN"; cp "$W/KNOWN.CRC" "$mnt/TestData/known.crc"
        cp "$W/lfn.txt" "$mnt/TestData/A long file name with spaces.txt"
        cp "$W/big.bin" "$W/big.crc" "$mnt/TestData/"
        for i in $(seq -w 0 299); do printf 'file %s\n' "$i" | head -c 9 > "$mnt/Many/File $i.txt"; done
        echo leaf > "$mnt/Deep/A/B/C/D/leaf.txt"
        printf '0123456789abcdefghij' > "$mnt/Small/res.txt"; echo one > "$mnt/Small/one.txt"
        dd if=/dev/zero of="$mnt/TestData/sparse.bin" bs=1 count=0 seek=1048576 2>/dev/null; printf 'tail\n' >> "$mnt/TestData/sparse.bin"
        touch "$mnt/TestData/xattrs.bin"      # named streams until the record overflows: an $ATTRIBUTE_LIST
        python3 -c "import os,sys; [os.setxattr(sys.argv[1], 'user.stream%02d' % i, bytes([65 + i % 26]) * 300) for i in range(40)]" "$mnt/TestData/xattrs.bin" 2>/dev/null
        umount "$mnt" || fusermount -u "$mnt"
        "$W/test_host" ntfs "$img" | sed "s/^/   /" | sed "s/^   PASS/PASS/; s/^   FAIL/FAIL/"
        [ "${PIPESTATUS[0]}" = 0 ] || fail=1
        # writing: safe and full modes; then ntfsfix, our own structure check and ntfs-3g must agree
        for mode in safe full; do
            echo "== ntfs write ($mode)"
            cp "$img" "$W/ntfs-$mode.img"; rm -rf "$W/ntfs-$mode.expect"; mkdir -p "$W/ntfs-$mode.expect"
            "$W/test_host" ntfsw "$W/ntfs-$mode.img" "$W/ntfs-$mode.expect" $mode 1500 | grep -vE "^\[(storage|vfs)\]" | sed "s/^/   /" | sed "s/^   PASS/PASS ntfs $mode:/; s/^   FAIL/FAIL ntfs $mode:/"
            [ "${PIPESTATUS[0]}" = 0 ] || fail=1
            out=$(ntfsfix -n "$W/ntfs-$mode.img" 2>&1)
            if [ $? = 0 ] && ! grep -qiE "dirty|corrupt|error|fail|mismatch" <<<"$out"; then echo "PASS ntfs $mode: ntfsfix -n: clean (not dirty, \$MFTMirr matches)"
            else echo "FAIL ntfs $mode: ntfsfix -n:"; echo "$out" | sed 's/^/     /'; fail=1; fi
            out=$(python3 ntfscheck.py "$W/ntfs-$mode.img" --clean 2>&1)
            if [ $? = 0 ]; then echo "PASS ntfs $mode: ntfscheck.py: $(head -n 1 <<<"$out" | sed 's/^ntfscheck: //')"
            else echo "FAIL ntfs $mode: ntfscheck.py:"; echo "$out" | sed 's/^/     /'; fail=1; fi
            if ntfs-3g -o ro "$W/ntfs-$mode.img" "$mnt" 2>/dev/null; then
                bad=$(cd "$W/ntfs-$mode.expect/tree" && find . -type f | while read -r f; do cmp -s "$f" "$mnt/$f" || echo "$f"; done | head -n 5)
                n=$(cd "$W/ntfs-$mode.expect/tree" && find . -type f | wc -l)
                if [ -z "$bad" ]; then echo "PASS ntfs $mode: ntfs-3g reads all $n files Portals wrote, byte for byte"
                else echo "FAIL ntfs $mode: ntfs-3g read-back differs: $bad"; fail=1; fi
                if [ $mode = full ]; then
                    if diff -r "$mnt/FUZZ" "$W/ntfs-$mode.expect/fuzz/FUZZ" >"$W/ntfs-fuzz.diff" 2>&1; then echo "PASS ntfs $mode: ntfs-3g sees exactly the fuzz model's tree"
                    else echo "FAIL ntfs $mode: fuzz tree differs:"; head -n 10 "$W/ntfs-fuzz.diff" | sed 's/^/     /'; fail=1; fi
                fi
                umount "$mnt" || fusermount -u "$mnt"
            else echo "FAIL ntfs $mode: ntfs-3g cannot mount the result"; fail=1; fi
        done
        # refusals: volumes Portals must not write
        echo "== ntfs refusals"
        cp "$img" "$W/ntfs-dirty.img"; python3 ntfsprep.py dirty "$W/ntfs-dirty.img"
        cp "$img" "$W/ntfs-log.img"; python3 ntfsprep.py logfile "$W/ntfs-log.img"
        cp "$img" "$W/ntfs-hiber.img"
        if ntfs-3g "$W/ntfs-hiber.img" "$mnt" 2>/dev/null; then
            { printf 'HIBR'; head -c 65532 /dev/zero; } > "$mnt/hiberfil.sys"; umount "$mnt" || fusermount -u "$mnt"
        fi
        for t in "dirty:the volume is dirty" "log:\$LogFile is not clean" "hiber:hibernated (hiberfil.sys HIBR)"; do
            f=${t%%:*}; why=${t#*:}
            sum=$(md5sum < "$W/ntfs-$f.img")
            "$W/test_host" ntfsro "$W/ntfs-$f.img" "$why" | grep -E "^(PASS|FAIL)" | sed "s/^\(PASS\|FAIL\) /\1 ntfs refuse: /"
            [ "${PIPESTATUS[0]}" = 0 ] || fail=1
            if [ "$sum" = "$(md5sum < "$W/ntfs-$f.img")" ]; then echo "PASS ntfs refuse: $why: not one byte of the image changed"
            else echo "FAIL ntfs refuse: $why: the image was modified"; fail=1; fi
        done
        # power cuts while writing NTFS (test_ntfscut.c), and volumes others touched after one
        echo "== ntfs: power cuts, recovery"
        gcc -D_GNU_SOURCE -std=gnu11 -O2 -g -Wall -Wextra -DKG_HOST -I"$CORE/drivers/storage" -o "$W/test_ntfscut" test_ntfscut.c host_glue.c \
            "$CORE/drivers/storage/blk.c" "$CORE/drivers/storage/part.c" "$CORE/drivers/storage/bcache.c" \
            "$CORE"/fs/*.c || exit 1
        for t in "safe 4096 1" "full 4096 1" "full 512 2"; do
            set -- $t
            d="$W/cut-$1-$2"; mkdir -p "$d"; truncate -s 16M "$d/v.img"
            mkntfs -F -Q -q -c "$2" -L CUTS "$d/v.img" >/dev/null 2>&1
            ntfs-3g "$d/v.img" "$mnt" 2>/dev/null && mkdir "$mnt/Dir"; umount "$mnt" 2>/dev/null || fusermount -u "$mnt"
            "$W/test_ntfscut" "$d/v.img" "$d" "$1" "$3" | grep -vE "^\[(storage|vfs|ntfs)\]" | sed "s/^\(PASS\|FAIL\) /\1 ntfs cuts $1-$2: /; s/^\([^PF]\)/   \1/"
            [ "${PIPESTATUS[0]}" = 0 ] || fail=1
        done
        p="$W/cut-full-4096/pending.img"
        for t in "3g:changed by ntfs-3g after our power cut" "win:Windows' restart page in \$LogFile after our power cut" "jnl:our journal damaged"; do
            f=${t%%:*}; why=${t#*:}; c="$W/pending-$f.img"
            cp "$p" "$c" || { fail=1; break; }
            case $f in
                3g) ntfs-3g "$c" "$mnt" 2>/dev/null && { for i in 1 2 3 4 5; do echo "foreign $i" > "$mnt/Dir/foreign$i.txt"; done; umount "$mnt" 2>/dev/null || fusermount -u "$mnt"; } ;;
                win) python3 ntfsprep.py logfile "$c" ;;
                jnl) python3 ntfsprep.py journal "$c" ;;
            esac
            sum=$(md5sum < "$c")
            "$W/test_host" ntfsro "$c" "$why" nofiles | grep -E "^(PASS|FAIL)" | sed "s/^\(PASS\|FAIL\) /\1 ntfs refuse: /"
            [ "${PIPESTATUS[0]}" = 0 ] || fail=1
            if [ "$sum" = "$(md5sum < "$c")" ]; then echo "PASS ntfs refuse: $why: not one byte of the image changed"
            else echo "FAIL ntfs refuse: $why: the image was modified"; fail=1; fi
        done
    else
        echo "SKIP ntfs: cannot mount with ntfs-3g (FUSE) here"
    fi
else
    echo "SKIP ntfs: mkntfs not installed (apt-get install ntfs-3g)"
fi

[ $fail = 0 ] && echo "== host storage tests passed" || echo "== host storage tests FAILED"
exit $fail
