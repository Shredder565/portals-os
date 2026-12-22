#!/usr/bin/env bash
# run-host.sh - host unit tests of the shared security code (src/secutil.c).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
mkdir -p /tmp/sec-host
gcc -O1 -g -Wall -Wextra -DSE_HOST -fsanitize=address,undefined -o /tmp/sec-host/test_secutil "$here/test_secutil.c" "$core/src/secutil.c"
/tmp/sec-host/test_secutil
# NTFS: descriptors from $Secure through our driver (needs mkntfs and ntfscp from ntfs-3g)
if command -v mkntfs >/dev/null && command -v ntfscp >/dev/null; then
    S="$core/tests/storage"
    gcc -std=gnu11 -O1 -g -Wall -Wextra -DKG_HOST -DSE_HOST -I"$core/drivers/storage" -o /tmp/sec-host/test_ntfssec "$here/test_ntfssec.c" "$S/host_glue.c" \
        "$core/drivers/storage/blk.c" "$core/drivers/storage/part.c" "$core/drivers/storage/bcache.c" "$core"/fs/*.c "$core/src/secutil.c"
    img=/tmp/sec-host/ntfs.img
    rm -f "$img"; truncate -s 16M "$img"; mkntfs -F -Q -q -L SECNT "$img" >/dev/null 2>&1
    echo hello > /tmp/sec-host/hello.txt
    ntfscp -q "$img" /tmp/sec-host/hello.txt HELLO.TXT >/dev/null 2>&1
    if command -v ntfs-3g >/dev/null && mkdir -p /tmp/sec-host/mnt && ntfs-3g -o rw "$img" /tmp/sec-host/mnt 2>/dev/null; then
        mkdir -p /tmp/sec-host/mnt/DIR && echo inner > /tmp/sec-host/mnt/DIR/INNER.TXT
        sync; fusermount -u /tmp/sec-host/mnt 2>/dev/null || umount /tmp/sec-host/mnt
        /tmp/sec-host/test_ntfssec "$img"
    else
        echo "SKIP ntfs security (no FUSE mount to make the test folder)"
    fi
else
    echo "SKIP ntfs security (mkntfs / ntfscp not installed)"
fi
