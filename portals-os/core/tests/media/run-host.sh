#!/usr/bin/env bash
# run-host.sh - host unit tests of win32/mf's decoders and parsers (built with
# -DMF_HOST): the MP3 decoder against ffmpeg's decode of test files made with
# libmp3lame (MPEG-1/2/2.5, mono/stereo, joint stereo, CBR/VBR, transients
# with short blocks), the baseline JPEG decoder against Pillow (4:2:0, 4:2:2,
# 4:4:4, grey, restart markers, a frame without DHT), the AVI parser against
# ffprobe (streams, chunks; frames and the MP3 track decoded). Needs gcc,
# ffmpeg with libmp3lame, python3 with Pillow and numpy; skips what is missing.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
B=${MB:-/tmp/media-host}
rm -rf "$B"; mkdir -p "$B"
command -v gcc >/dev/null || { echo "SKIP media host tests (no gcc)"; exit 0; }
if ! gcc -O2 -Wall -Wextra -DMF_HOST -I"$core/win32/mf/user" -o "$B/test_host" "$here/test_host.c" \
        "$core/win32/mf/user/mp3dec.c" "$core/win32/mf/user/jpegdec.c" "$core/win32/mf/user/riff.c" 2>"$B/cc.txt"; then
    cat "$B/cc.txt"; echo "FAIL media host tests: do not compile"; exit 1
fi
if ! command -v ffmpeg >/dev/null || ! python3 -c "import PIL, numpy" 2>/dev/null; then
    echo "SKIP media host tests (needs ffmpeg, Pillow and numpy)"; exit 0
fi
python3 "$here/host_check.py" "$B" "$here"
