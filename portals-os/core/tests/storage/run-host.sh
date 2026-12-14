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
    "$CORE/fs/vfs.c" "$CORE/fs/fat.c" "$CORE/fs/ntfs.c" "$CORE/fs/fsutil.c" || exit 1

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
    "$CORE/fs/vfs.c" "$CORE/fs/fat.c" "$CORE/fs/ntfs.c" "$CORE/fs/fsutil.c" || exit 1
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
    truncate -s 64M "$img"; mkntfs -F -Q -q -L PORTALSNT "$img" >/dev/null
    head -c 3000000 /dev/urandom > "$W/big.bin"
    python3 -c "import zlib,sys; print('%08x' % zlib.crc32(open(sys.argv[1],'rb').read()))" "$W/big.bin" > "$W/big.crc"
    mkdir -p "$mnt"
    if ntfs-3g "$img" "$mnt" 2>/dev/null; then
        mkdir -p "$mnt/TestData" "$mnt/Many" "$mnt/Deep/A/B/C/D"
        cp "$W/KNOWN.BIN" "$mnt/TestData/KNOWN.BIN"; cp "$W/KNOWN.CRC" "$mnt/TestData/known.crc"
        cp "$W/lfn.txt" "$mnt/TestData/A long file name with spaces.txt"
        cp "$W/big.bin" "$W/big.crc" "$mnt/TestData/"
        for i in $(seq -w 0 299); do printf 'file %s\n' "$i" | head -c 9 > "$mnt/Many/File $i.txt"; done
        echo leaf > "$mnt/Deep/A/B/C/D/leaf.txt"
        umount "$mnt" || fusermount -u "$mnt"
        "$W/test_host" ntfs "$img" | sed "s/^/   /" | sed "s/^   PASS/PASS/; s/^   FAIL/FAIL/"
        [ "${PIPESTATUS[0]}" = 0 ] || fail=1
    else
        echo "SKIP ntfs: cannot mount with ntfs-3g (FUSE) here"
    fi
else
    echo "SKIP ntfs: mkntfs not installed (apt-get install ntfs-3g)"
fi

[ $fail = 0 ] && echo "== host storage tests passed" || echo "== host storage tests FAILED"
exit $fail
