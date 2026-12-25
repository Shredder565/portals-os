#!/usr/bin/env bash
# run-host.sh - host unit tests of win32/mf's decoders and parsers (built with
# -DMF_HOST): the MP3 decoder against ffmpeg's decode of test files made with
# libmp3lame (MPEG-1/2/2.5, mono/stereo, joint stereo, CBR/VBR, transients
# with short blocks), the baseline JPEG decoder against Pillow (4:2:0, 4:2:2,
# 4:4:4, grey, restart markers, a frame without DHT), the AVI parser against
# ffprobe (streams, chunks; frames and the MP3 track decoded). h264_check.py:
# the H.264 decoder bit-exactly against ffmpeg (libx264 clips and random
# streams), AAC-LC, the MP4 demuxer, and fuzzing with damaged files under
# AddressSanitizer and UBSan (H264_FUZZ rounds per file, default 150). Needs gcc,
# ffmpeg with libmp3lame, python3 with Pillow and numpy; skips what is missing.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
B=${MB:-${W:-/tmp/media}-host}         # two runs at once must not share it
rm -rf "$B"; mkdir -p "$B"
command -v gcc >/dev/null || { echo "SKIP media host tests (no gcc)"; exit 0; }
SRC=("$here/test_host.c")
for f in mp3dec jpegdec riff h264dec h264mb h264dsp aacdec mp4 yuv; do SRC+=("$core/win32/mf/user/$f.c"); done
build() { gcc -O2 -fno-strict-aliasing -Wall -Wextra -DMF_HOST -I"$core/win32/mf/user" "$@" "${SRC[@]}" -lpthread 2>"$B/cc.txt"; }
if ! build -o "$B/test_host"; then cat "$B/cc.txt"; echo "FAIL media host tests: do not compile"; exit 1; fi
if [ -s "$B/cc.txt" ]; then cat "$B/cc.txt"; echo "FAIL media host tests: compiler warnings"; exit 1; fi
if ! command -v ffmpeg >/dev/null || ! python3 -c "import PIL, numpy" 2>/dev/null; then
    echo "SKIP media host tests (needs ffmpeg, Pillow and numpy)"; exit 0
fi
rc=0
python3 "$here/host_check.py" "$B" "$here" || rc=1
build -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -o "$B/test_asan" || { cat "$B/cc.txt"; echo "SKIP sanitizer build"; rm -f "$B/test_asan"; }
if ffmpeg -hide_banner -encoders 2>/dev/null | grep libx264 >/dev/null; then python3 "$here/h264_check.py" "$B" "$here" || rc=1
else echo "SKIP H.264 host tests (ffmpeg without libx264)"; fi
exit $rc
