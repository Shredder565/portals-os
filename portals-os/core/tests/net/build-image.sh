#!/usr/bin/env bash
# build-image.sh [SCRATCH] - build Portals Core WITH networking without
# touching core/: copy core/ to SCRATCH (default /tmp/net-build/core), apply
# the hookup there (integrate.py), add the Winsock test program (wsget.exe),
# and build with core's own build.sh. Result: SCRATCH/out/portals-core.img,
# whose STARTUP.TXT runs no programs (tests/net/net-test.py types the
# network commands over the serial port).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
CORE=$(cd "$HERE/../.." && pwd)
DST=${1:-/tmp/net-build/core}

rm -rf "$DST"
mkdir -p "$DST"
for d in src tools tests drivers fs win32 net build.sh; do
    [ -e "$CORE/$d" ] && cp -r "$CORE/$d" "$DST/"
done
python3 "$HERE/integrate.py" "$DST"
cp "$HERE/apps/wsget.c" "$DST/tests/apps/"
printf 'ver\nnet\n' > "$DST/tests/STARTUP.TXT"
(cd "$DST" && ./build.sh)
