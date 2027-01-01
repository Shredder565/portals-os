#!/usr/bin/env bash
# run-host-tests.sh - the network stack's unit tests on the build machine
# (plain gcc, with AddressSanitizer/UBSan): golden packet bytes (IPv4 and
# IPv6: test_ipv6.c, expected bytes from golden6.py), TCP over a lossy fake
# link (IPv4 and IPv6), Winsock through the system call layer. Exits non-zero
# on any failure. test_fw: the inbound packet filter (net/fw.c).
# tls/run-host.sh: the TLS / X.509 / crypto / HTTP code of WinHTTP and Schannel.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
CORE=$(cd "$HERE/../.." && pwd)
OUT=${OUT:-$(mktemp -d)}
CC=${HOSTCC:-gcc}
FLAGS=(-std=gnu11 -O1 -g -Wall -Wextra -DNET_HOST -fsanitize=address,undefined -fno-sanitize-recover=all)
STACK=("$HERE/host_glue.c" "$CORE"/net/{net,eth,ip,ip6,nd6,udp,tcp,dhcp,dhcp6,dns,fw}.c)

"$CC" "${FLAGS[@]}" -o "$OUT/test_packets" "$HERE/test_packets.c" "${STACK[@]}"
"$CC" "${FLAGS[@]}" -o "$OUT/test_tcp" "$HERE/test_tcp.c" "${STACK[@]}"
"$CC" "${FLAGS[@]}" -o "$OUT/test_ipv6" "$HERE/test_ipv6.c" "${STACK[@]}"
"$CC" "${FLAGS[@]}" -o "$OUT/test_fw" "$HERE/test_fw.c" "$CORE"/net/sock_sys.c "$CORE"/net/sock.c "${STACK[@]}"
"$CC" "${FLAGS[@]}" -DWS2_HOST -o "$OUT/test_ws2" "$HERE/test_ws2.c" "$CORE"/net/{ws2_32,sock_sys,sock}.c "${STACK[@]}"
"$CC" "${FLAGS[@]}" -Wno-unused-function -o "$OUT/test_rtl8125" "$HERE/test_rtl8125.c" "${STACK[@]}"
fail=0
for t in test_packets test_ipv6 test_tcp test_ws2 test_fw test_rtl8125; do
    echo "== $t"
    "$OUT/$t" || fail=1
done
[ $fail = 0 ] && echo "== all host tests passed" || { echo "== host tests FAILED"; exit 1; }
