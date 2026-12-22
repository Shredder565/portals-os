#!/usr/bin/env bash
# run-interop.sh TLSTOOL CERTDIR - the Portals TLS engine against OpenSSL on
# the build machine (loopback TCP):
#   our client -> openssl s_server: TLS 1.3 x every suite x RSA / ECDSA P-256 /
#     P-384 / RSA-4096 certificates; TLS 1.2 x the six ECDHE suites; groups
#     x25519, P-256 (HelloRetryRequest), P-384; ALPN; refusals (untrusted
#     root, wrong host name, expired, missing intermediate);
#   openssl s_client -> our server: TLS 1.2 and 1.3, RSA and ECDSA, chain
#     verified by OpenSSL against the test root.
set -uo pipefail
T=$1 D=$2
fail=0 n=0
port=$(( 20000 + RANDOM % 20000 ))
pkill_server() { [ -n "${spid:-}" ] && kill $spid 2>/dev/null; wait $spid 2>/dev/null; spid=; }

# client CASE-NAME "s_server args" "tlstool client args" [expected error]
c() {
    local name=$1 sargs=$2 cargs=$3 expect=${4:-}
    port=$((port + 1)); n=$((n + 1))
    (cd "$D" && exec timeout 30 openssl s_server -quiet -accept $port -naccept 1 -rev $sargs) >/tmp/interop-s.log 2>&1 &
    spid=$!
    out=$(timeout 60 "$T" client 127.0.0.1 $port "$D/roots.pem" --name portals-tls.example $cargs ${expect:+--expect $expect} 2>&1 | grep RESULT)
    pkill_server
    if [ -z "$expect" ] && [[ "$out" == "RESULT ok"* ]]; then echo "PASS interop client $name: ${out#RESULT ok }"
    elif [ -n "$expect" ] && [[ "$out" == "RESULT fail"* ]] && [[ "$out" == *"$expect"* ]]; then echo "PASS interop client $name: refused (${out#RESULT fail })"
    else echo "FAIL interop client $name: $out"; tail -3 /tmp/interop-s.log | sed 's/^/     /'; fail=1; fi
}
EC="-cert leaf-ec.pem -key leaf-ec.key -cert_chain int-ec.pem"
RSA="-cert leaf-rsa.pem -key leaf-rsa.key -cert_chain int-rsa.pem"
P384="-cert leaf-p384.pem -key leaf-p384.key"
R4096="-cert leaf-rsa4096.pem -key leaf-rsa4096.key -cert_chain int-rsa.pem"
for suite in TLS_AES_128_GCM_SHA256 TLS_AES_256_GCM_SHA384 TLS_CHACHA20_POLY1305_SHA256; do
    for cert in EC RSA P384 R4096; do
        c "TLS1.3 $suite $cert" "${!cert} -tls1_3 -ciphersuites $suite" ""
    done
done
c "TLS1.3 server wants P-256 (HelloRetryRequest)" "$EC -tls1_3 -groups P-256" ""
c "TLS1.3 server wants P-384 (HelloRetryRequest)" "$RSA -tls1_3 -groups P-384" ""
c "TLS1.3 client offers only P-256" "$EC -tls1_3" "--group p256"
c "TLS1.3 ALPN http/1.1" "$EC -tls1_3 -alpn http/1.1" "--alpn http/1.1"
for s in ECDHE-ECDSA-AES128-GCM-SHA256 ECDHE-ECDSA-AES256-GCM-SHA384 ECDHE-ECDSA-CHACHA20-POLY1305; do
    c "TLS1.2 $s P-256" "$EC -tls1_2 -cipher $s" ""
    c "TLS1.2 $s P-384 cert" "$P384 -tls1_2 -cipher $s" ""
done
for s in ECDHE-RSA-AES128-GCM-SHA256 ECDHE-RSA-AES256-GCM-SHA384 ECDHE-RSA-CHACHA20-POLY1305; do
    c "TLS1.2 $s RSA-2048" "$RSA -tls1_2 -cipher $s" ""
    c "TLS1.2 $s RSA-4096" "$R4096 -tls1_2 -cipher $s" ""
done
c "TLS1.2 ECDHE over P-256" "$RSA -tls1_2 -groups P-256" ""
c "TLS1.2 ECDHE over P-384" "$EC -tls1_2 -groups P-384" ""
c "TLS1.2 with ALPN" "$RSA -tls1_2 -alpn http/1.1" "--alpn http/1.1"
c "TLS1.2 only client vs 1.3-capable server" "$EC" "--v12"
c "untrusted root" "-cert evil-leaf.pem -key evil-leaf.key -cert_chain evil-root.pem" "" "untrusted"
c "wrong host name" "$EC" "--name other.example" "host name mismatch"
c "expired certificate" "-cert expired.pem -key expired.key -cert_chain int-ec.pem" "" "expired"
c "missing intermediate" "-cert leaf-rsa.pem -key leaf-rsa.key" "" "missing intermediate"
c "TLS1.3 only client vs TLS1.2 only server" "$EC -tls1_2" "--v13" "alert"

# openssl s_client -> our server
s() {
    local name=$1 targs=$2 oargs=$3 chain=$4 key=$5
    port=$((port + 1)); n=$((n + 1))
    "$T" server $port "$D/$chain" "$D/$key" $targs >/tmp/interop-t.log 2>&1 &
    spid=$!
    sleep 0.3
    out=$(echo "hello-portals" | timeout 30 openssl s_client -connect 127.0.0.1:$port -CAfile "$D/roots.pem" -verify_return_error \
          -servername portals-tls.example -verify_hostname portals-tls.example -ign_eof $oargs 2>&1)
    wait $spid 2>/dev/null; spid=
    if grep -q "pong hello-portals" <<<"$out" && grep -q "Verify return code: 0 (ok)" <<<"$out"; then
        echo "PASS interop server $name: $(grep -o 'RESULT server ok [A-Za-z0-9_.]* [A-Za-z0-9_]* [a-z0-9]*' /tmp/interop-t.log | cut -d' ' -f4-)$(grep -o ' (HRR)' /tmp/interop-t.log)"
    else echo "FAIL interop server $name"; grep -E "error|Verify|alert|RESULT|handshake" <<<"$out$(cat /tmp/interop-t.log)" | head -5 | sed 's/^/     /'; fail=1; fi
}
s "TLS1.3 ECDSA P-256" "" "-tls1_3" leaf-ec-chain.pem leaf-ec.key
s "TLS1.3 RSA (PSS)" "" "-tls1_3" leaf-rsa-chain.pem leaf-rsa.key
s "TLS1.3 ECDSA P-384, ChaCha20" "" "-tls1_3 -ciphersuites TLS_CHACHA20_POLY1305_SHA256" leaf-p384-chain.pem leaf-p384.key
s "TLS1.3 client shares P-384" "" "-tls1_3 -groups P-384:X25519" leaf-ec-chain.pem leaf-ec.key
s "TLS1.3 our HelloRetryRequest (x25519 refused)" "--groups-off 1" "-tls1_3" leaf-ec-chain.pem leaf-ec.key
s "TLS1.2 ECDHE-ECDSA-AES256-GCM" "" "-tls1_2 -cipher ECDHE-ECDSA-AES256-GCM-SHA384" leaf-ec-chain.pem leaf-ec.key
s "TLS1.2 ECDHE-RSA-CHACHA20" "" "-tls1_2 -cipher ECDHE-RSA-CHACHA20-POLY1305" leaf-rsa-chain.pem leaf-rsa.key
s "TLS1.2 ECDHE-RSA-AES128-GCM, RSA-4096" "" "-tls1_2 -cipher ECDHE-RSA-AES128-GCM-SHA256" leaf-rsa4096-chain.pem leaf-rsa4096.key
s "TLS1.3 ALPN" "--alpn http/1.1" "-tls1_3 -alpn h2,http/1.1" leaf-ec-chain.pem leaf-ec.key
pkill_server
echo "== interop: $n connections, $( [ $fail = 0 ] && echo "all passed" || echo "FAILURES" )"
exit $fail
