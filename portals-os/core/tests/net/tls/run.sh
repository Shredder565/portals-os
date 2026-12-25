#!/usr/bin/env bash
# run.sh [OUT_DIR] - TLS, X.509, crypto, HTTP, Schannel, WinHTTP/WinINet/urlmon,
# CNG and firewall tests of Portals Core:
#   host (gcc + AddressSanitizer/UBSan, the same sources as portals.dll):
#     test_crypto   official vectors (FIPS 180-4, RFC 4231, RFC 5869, FIPS 197, GCM spec,
#                   RFC 8439, RFC 7748, RFC 6979, RFC 6070, RFC 8448 key schedule) plus
#                   OpenSSL-made vectors (gen_vectors.py), AES-NI and portable code paths
#     test_x509     path validation cases (mkcerts.py) and Mozilla's root list
#     tlstool       our client against our server (every suite/group/key type, HRR,
#                   key update, refusals), then run-interop.sh against openssl s_server /
#                   s_client
#     test_pkcs12   PFX files written by OpenSSL (mkpfx.sh), and damaged ones
#     http2fuzz     HTTP/2 and HPACK: fixed cases, damaged conversations and header blocks
#     test_web      connection reuse, HTTP/2 against Node, proxies, revocation, client certificates
#                   (SKIP without node)
#     test_http     the HTTP client (chunked, gzip, deflate, redirects, POST, cert errors)
#                   against webserver.py
#   QEMU (run-qemu.py, SKIP_QEMU=1 leaves it out): the Windows programs in apps/.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
CORE=$(cd "$HERE/../../.." && pwd)
OUTDIR=${1:-$CORE/out}
W=${W:-/tmp/tls-host}
CC=${HOSTCC:-gcc}
rc=0
for t in "$CC" python3 openssl; do command -v $t >/dev/null || { echo "SKIP tls tests: missing $t"; exit 0; }; done
python3 -c "import cryptography" 2>/dev/null || { echo "SKIP tls host tests: python3-cryptography missing"; exit 0; }
rm -rf "$W"; mkdir -p "$W"
FLAGS=(-std=gnu11 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all)
LIB=("$HERE/host_port.c" "$CORE"/net/tls/{hash,aes,chacha,x25519,ec,rsa,x509,revoke,tls}.c)
WEB=("$HERE/netio_posix.c" "$CORE"/net/http/{http,conn,http2,revfetch,inflate}.c -pthread)
echo "== tls: host builds in $W"
"$CC" "${FLAGS[@]}" -o "$W/test_crypto" "$HERE/test_crypto.c" "${LIB[@]}" || exit 1
"$CC" "${FLAGS[@]}" -o "$W/test_x509" "$HERE/test_x509.c" "${LIB[@]}" || exit 1
"$CC" "${FLAGS[@]}" -o "$W/tlstool" "$HERE/tlstool.c" "${LIB[@]}" || exit 1
"$CC" "${FLAGS[@]}" -o "$W/test_http" "$HERE/test_http.c" "${WEB[@]}" "${LIB[@]}" || exit 1
"$CC" "${FLAGS[@]}" -o "$W/test_web" "$HERE/test_web.c" "${WEB[@]}" "${LIB[@]}" || exit 1
"$CC" "${FLAGS[@]}" -D_GNU_SOURCE -o "$W/http2fuzz" "$HERE/http2fuzz.c" "${WEB[@]}" "${LIB[@]}" || exit 1
"$CC" "${FLAGS[@]}" -DP12_TEST -DP12_MAX_ITER=20000 -o "$W/test_pkcs12" "$HERE/test_pkcs12.c" "$CORE/net/tls/pkcs12.c" "${LIB[@]}" || exit 1
P=$(( 21000 + RANDOM % 20000 ))
python3 "$HERE/gen_vectors.py" "$W/vectors.txt"
python3 "$HERE/mkcerts.py" "$W/pki" "http://127.0.0.1:$((P + 1))" >/dev/null
"$W/test_crypto" "$W/vectors.txt" > "$W/crypto.log"; x=$?
grep -E "^(FAIL|==|   vectors)" "$W/crypto.log"
[ $x = 0 ] && echo "PASS tls host: crypto vectors" || { echo "FAIL tls host: crypto vectors"; rc=1; }
MOZ=$(ls /usr/share/ca-certificates/mozilla/*.crt 2>/dev/null | head -1)
[ -n "$MOZ" ] && cat /usr/share/ca-certificates/mozilla/*.crt > "$W/mozilla.pem"
"$W/test_x509" "$W/pki" ${MOZ:+"$W/mozilla.pem"} > "$W/x509.log"; x=$?
grep -E "^(FAIL|==|   Mozilla)" "$W/x509.log"
[ $x = 0 ] && echo "PASS tls host: X.509 path validation ($(grep -c '^   ok ' "$W/x509.log") cases)" || { echo "FAIL tls host: X.509"; rc=1; }
"$W/tlstool" selftest "$W/pki" > "$W/selftest.log"; x=$?
grep -E "^(FAIL|==)" "$W/selftest.log"
[ $x = 0 ] && echo "PASS tls host: client/server selftest ($(grep -c '^   ok ' "$W/selftest.log") configurations)" || { echo "FAIL tls host: selftest"; rc=1; }
"$HERE/run-interop.sh" "$W/tlstool" "$W/pki" > "$W/interop.log" 2>&1; x=$?
grep -E "^(FAIL|==)" "$W/interop.log"
[ $x = 0 ] && echo "PASS tls host: OpenSSL interop ($(grep -c '^PASS' "$W/interop.log") connections)" || { echo "FAIL tls host: OpenSSL interop"; rc=1; }
"$HERE/mkpfx.sh" "$W/pki" "$W/pfx"
"$W/test_pkcs12" "$W/pfx" 500 > "$W/pkcs12.log"; x=$?
grep -E "^(FAIL|==)" "$W/pkcs12.log"
[ $x = 0 ] && echo "PASS tls host: PKCS #12" || { echo "FAIL tls host: PKCS #12"; rc=1; }
"$W/http2fuzz" > "$W/http2fuzz.log"; x=$?
grep -E "^(FAIL|==)" "$W/http2fuzz.log"
[ $x = 0 ] && echo "PASS tls host: HTTP/2 and HPACK, damaged" || { echo "FAIL tls host: http2fuzz (see $W/http2fuzz.log)"; rc=1; }
python3 "$HERE/webserver.py" --certdir "$W/pki" --https $P --http $((P + 1)) --extra-https $((P + 2)):expired --extra-https $((P + 3)):leaf-wild \
    --extra-https $((P + 4)):rev-ocsp --extra-https $((P + 5)):rev-crl --extra-https $((P + 6)):rev-good \
    --ready "$W/web.ready" > "$W/web.log" 2>&1 &
WEBPID=$!
for _ in $(seq 50); do [ -f "$W/web.ready" ] && break; sleep 0.1; done
"$W/test_http" "$W/pki" $P $((P + 1)) $((P + 2)) $((P + 3)) > "$W/http.log"; x=$?
grep -E "^(FAIL|==)" "$W/http.log"
[ $x = 0 ] && echo "PASS tls host: HTTP client" || { echo "FAIL tls host: HTTP client"; rc=1; }
if command -v node >/dev/null; then
    node "$HERE/h2server.js" "$W/pki" $((P + 7)) "$W/h2.ready" 2> "$W/h2.log" & H1=$!
    node "$HERE/h2server.js" "$W/pki" $((P + 8)) "$W/h2c.ready" "$W/pki/roots.pem" 2> "$W/h2c.log" & H2=$!
    python3 "$HERE/proxy.py" $((P + 9)) "$W/proxy.ready" > "$W/proxy.log" 2>&1 & H3=$!
    for _ in $(seq 100); do [ -f "$W/h2.ready" ] && [ -f "$W/h2c.ready" ] && [ -f "$W/proxy.ready" ] && break; sleep 0.1; done
    timeout 600 "$W/test_web" "$W/pki" $((P + 1)) $P $((P + 7)) $((P + 8)) $((P + 9)) $((P + 4)) $((P + 5)) $((P + 6)) > "$W/testweb.log" 2>&1; x=$?
    kill $H1 $H2 $H3 2>/dev/null; wait $H1 $H2 $H3 2>/dev/null
    grep -E "^(FAIL|==)" "$W/testweb.log"
    [ $x = 0 ] && echo "PASS tls host: HTTP/2, proxies, revocation, client certificates" || { echo "FAIL tls host: test_web (see $W/testweb.log)"; rc=1; }
else echo "SKIP tls host: HTTP/2 against a real server (no node)"; fi
kill $WEBPID 2>/dev/null; wait $WEBPID 2>/dev/null
if [ "${SKIP_QEMU:-0}" != 1 ]; then
    if [ -f "$OUTDIR/BOOTX64.EFI" ] && command -v qemu-system-x86_64 >/dev/null && command -v x86_64-w64-mingw32-gcc >/dev/null; then
        # twice: the default CPU (no AES-NI: the portable constant-time AES/GHASH) and -cpu max (AES-NI, PCLMULQDQ)
        timeout --kill-after=10 ${TLS_TIMEOUT:-2400} python3 "$HERE/run-qemu.py" --out "$OUTDIR" || rc=1
        if [ ! -w /dev/kvm ]; then
            timeout --kill-after=10 ${TLS_TIMEOUT:-2400} python3 "$HERE/run-qemu.py" --out "$OUTDIR" --cpu max --work /tmp/tls-test-max || rc=1
        fi
    else echo "SKIP tls QEMU tests (needs ./build.sh output, qemu and mingw-w64)"; fi
fi
exit $rc
