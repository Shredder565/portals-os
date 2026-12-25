#!/bin/bash
# mkpfx.sh PKI_DIR OUT_DIR - PKCS #12 files for test_pkcs12 and the QEMU tests, written by OpenSSL, and list.txt: file, password, keys, certificates, result
set -u
P=$1 O=$2
mkdir -p "$O"
: > "$O/list.txt"
mk() { # name password expected-keys expected-certs result, then the arguments of openssl pkcs12
    local n=$1 pw=$2 k=$3 c=$4 r=$5; shift 5
    if openssl pkcs12 -export -out "$O/$n.pfx" -passout "pass:$pw" "$@" 2>/dev/null; then echo "$n.pfx|$pw|$k|$c|$r" >> "$O/list.txt"; else echo "mkpfx: this OpenSSL cannot write $n"; fi
}
RSA=(-inkey "$P/client-rsa.key" -in "$P/client-rsa.pem") EC=(-inkey "$P/client-ec.key" -in "$P/client-ec.pem")
mk rsa secret 1 1 0 "${RSA[@]}" -name "Client RSA"
mk ec "p@ss w0rd" 1 1 0 "${EC[@]}" -name "Client EC"
mk chain secret 1 2 0 "${RSA[@]}" -certfile "$P/int-ec.pem"
mk umlaut "gr$(printf '\xc3\xbc')n$(printf '\xe2\x82\xac')" 1 1 0 "${EC[@]}"
mk empty "" 1 1 0 "${EC[@]}"
mk aes128 secret 1 1 0 "${RSA[@]}" -keypbe AES-128-CBC -certpbe AES-192-CBC -macalg sha384
mk sha512 secret 1 1 0 "${EC[@]}" -macalg sha512 -iter 5000
mk des3 secret 1 1 0 "${RSA[@]}" -keypbe PBE-SHA1-3DES -certpbe PBE-SHA1-3DES -macalg sha1
mk plain secret 1 1 0 "${RSA[@]}" -keypbe NONE -certpbe NONE
mk certonly secret 0 1 0 -nokeys -in "$P/client-rsa.pem"
mk rc2 secret 0 0 -3 -legacy "${RSA[@]}" -keypbe PBE-SHA1-3DES -certpbe PBE-SHA1-RC2-40 -macalg sha1
mk nomac secret 0 0 -1 "${RSA[@]}" -nomac
mk server secret 1 2 0 -inkey "$P/leaf-rsa.key" -in "$P/leaf-rsa.pem" -certfile "$P/int-rsa.pem"
