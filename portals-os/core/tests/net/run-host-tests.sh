#!/usr/bin/env bash
# run-host-tests.sh - the network stack's unit tests on the build machine
# (plain gcc, with AddressSanitizer/UBSan): golden packet bytes, TCP over a
# lossy fake link, Winsock through the system call layer. Exits non-zero
# on any failure.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
CORE=$(cd "$HERE/../.." && pwd)
OUT=${OUT:-$(mktemp -d)}
CC=${HOSTCC:-gcc}
FLAGS=(-std=gnu11 -O1 -g -Wall -Wextra -DNET_HOST -fsanitize=address,undefined -fno-sanitize-recover=all)
STACK=("$HERE/host_glue.c" "$CORE"/net/{net,eth,ip,udp,tcp,dhcp,dns}.c)

"$CC" "${FLAGS[@]}" -o "$OUT/test_packets" "$HERE/test_packets.c" "${STACK[@]}"
"$CC" "${FLAGS[@]}" -o "$OUT/test_tcp" "$HERE/test_tcp.c" "${STACK[@]}"
"$CC" "${FLAGS[@]}" -DWS2_HOST -o "$OUT/test_ws2" "$HERE/test_ws2.c" "$CORE"/net/{ws2_32,sock_sys,sock}.c "${STACK[@]}"
fail=0
for t in test_packets test_tcp test_ws2; do
    echo "== $t"
    "$OUT/$t" || fail=1
done
[ $fail = 0 ] && echo "== all host tests passed" || { echo "== host tests FAILED"; exit 1; }
