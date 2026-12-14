#!/usr/bin/env bash
# run-host.sh - host-side unit tests of the sound code: mixer maths,
# resampler, HD Audio codec widget-graph parsing (models + verb dumps
# captured from QEMU's codecs with "sound dump"). Needs gcc. Exit 1 on failure.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
B=${B:-/tmp/audio-host}
mkdir -p "$B"
command -v gcc >/dev/null || { echo "SKIP audio host tests (no gcc)"; exit 0; }
if ! gcc -O2 -Wall -Wextra -DAUDIO_HOST -I"$core/drivers/audio" -o "$B/test_host" "$here/test_host.c" \
        "$core/drivers/audio/dsp.c" "$core/drivers/audio/hda_codec.c" -lm 2>"$B/cc.txt"; then
    cat "$B/cc.txt"; echo "FAIL audio host tests: do not compile"; exit 1
fi
F=$here/fixtures
"$B/test_host" \
    "$F/qemu-hda-duplex.verbs" --expect "QEMU codec 0022: out=line out:03<-02 in=line in:05->04" \
    "$F/qemu-hda-output.verbs" --expect "QEMU codec 0012: out=line out:03<-02" \
    "$F/qemu-hda-micro.verbs"  --expect "QEMU codec 0032: out=speaker:03<-02 in=mic:05->04" "$@"
