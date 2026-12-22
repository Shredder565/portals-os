#!/usr/bin/env bash
# mkroots.sh OUT.pem - the trust anchors Portals ships as C:\PORTALS\SYSTEM\certs.pem:
# Mozilla's CA list (MPL-2.0 data) as packaged by the build host's ca-certificates
# (/usr/share/ca-certificates/mozilla/*.crt, one file per root).
#
# Deliberately NOT /etc/ssl/certs/ca-certificates.crt: that bundle also holds
# whatever the build machine's administrator added (/usr/local/share/ca-certificates:
# company or proxy interception CAs), which must never become trusted on every
# Portals installation. Without the mozilla directory nothing is written (a warning;
# crypt32 then only trusts the registry Root store).
set -euo pipefail
OUT=$1
DIR=${MOZILLA_CERTS:-/usr/share/ca-certificates/mozilla}
mkdir -p "$(dirname "$OUT")"
if ! ls "$DIR"/*.crt >/dev/null 2>&1; then
    echo "   (no $DIR: certs.pem not made; install ca-certificates)" >&2
    rm -f "$OUT"
    exit 0
fi
{
    echo "# Portals trust anchors: Mozilla's CA list (https://wiki.mozilla.org/CA), MPL-2.0."
    echo "# Made by core/net/tls/mkroots.sh from $DIR on the build machine."
    for f in "$DIR"/*.crt; do
        echo "# $(basename "$f" .crt)"
        cat "$f"
    done
} > "$OUT"
echo "   $(basename "$OUT"): $(grep -c 'BEGIN CERTIFICATE' "$OUT") Mozilla roots, $(stat -c %s "$OUT") bytes"
