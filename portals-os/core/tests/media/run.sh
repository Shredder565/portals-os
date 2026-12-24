#!/usr/bin/env bash
# run.sh [OUT_DIR] - sound + media milestone 2 tests of Portals Core
# (win32/mmdevapi, win32/dsound, win32/mf).
#   1. host unit tests (run-host.sh): MP3 decoder against ffmpeg's decode,
#      baseline JPEG decoder against Pillow, AVI/WAV parsing;
#   2. QEMU boot 1: intel-hda + hda-duplex, output recorded with -audiodev wav:
#      WASAPI event-driven 440 Hz float32 (endpoint volume halves it after
#      2 s), then winmm + DirectSound + WASAPI (polling, 44.1 kHz int16
#      converted) playing at the same time, then WASAPI capture;
#      analyze.py measures the WAV on the host;
#   3. QEMU boot 2: the media player (mplay.exe, Media Foundation source
#      reader + WASAPI + a DIB in a window) plays an MJPEG + MP3 AVI made by
#      ffmpeg with timecodes in the picture and beeps in the sound: a
#      screenshot of a frame (QMP screendump), the audio frequency, and A/V
#      sync within +-80 ms.
#   4. QEMU boot 3: WASAPI capture; boot 4: the same player with an MP4 file
#      (H.264 High profile with B-frames + AAC-LC), and mfmp4.exe: the source
#      reader's formats, seeking and the refusal of interlaced / 10-bit video.
# Work files, WAVs, screenshots and serial logs: $W (default /tmp/media-test).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
O=$(cd "${1:-$core/out}" && pwd)
W=${W:-/tmp/media-test}
CC=${CC:-x86_64-w64-mingw32-gcc}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
rc=0
if [ "${MEDIA_SKIP_HOST:-0}" != 1 ]; then "$here/run-host.sh" || rc=1; fi
for t in mformat mcopy qemu-system-x86_64 "$CC" python3; do
    command -v $t >/dev/null || { echo "SKIP media QEMU tests: missing $t"; exit $rc; }
done
if ! qemu-system-x86_64 -device help 2>/dev/null | grep -q '"intel-hda"'; then echo "SKIP media QEMU tests: QEMU has no intel-hda"; exit $rc; fi
[ -f "$O/BOOTX64.EFI" ] || { echo "FAIL media: $O/BOOTX64.EFI not found (run ./build.sh)"; exit 1; }
rm -rf "$W"; mkdir -p "$W/apps"

echo "== media: test programs and boot images in $W"
for f in "$here"/apps/*.c; do
    n=$(basename "${f%.c}")
    flags=()
    case $n in mplay) flags=(-mwindows) ;; esac
    "$CC" -O2 -s -Wall "${flags[@]}" -o "$W/apps/$n.exe" "$f" -lole32 -luuid -ldsound -lwinmm -lmfplat -lmfreadwrite -lmfuuid -lgdi32 \
        || { echo "FAIL media: $f does not compile"; exit 1; }
done
# snooze.exe N: tests/audio's "wait N ms" program
"$CC" -O2 -s -o "$W/apps/snooze.exe" "$here/../audio/apps/snooze.c" || { echo "FAIL media: snooze.c"; exit 1; }
mkimg() {   # mkimg IMAGE STARTUP [EXTRA FILES...]
    local img=$1 st=$2; shift 2
    rm -f "$W/esp.img"; truncate -s 48M "$W/esp.img"
    mformat -i "$W/esp.img" -T 98304 -h 64 -s 32 -v PORTALS ::
    mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
    mcopy -i "$W/esp.img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
    mcopy -i "$W/esp.img" "$W"/apps/* ::/PORTALS/APPS/
    for x in "$@"; do mcopy -i "$W/esp.img" "$x" ::/PORTALS/APPS/; done
    mcopy -i "$W/esp.img" "$st" ::/PORTALS/STARTUP.TXT
    python3 "$core/tools/mkgpt.py" "$img" "$W/esp.img" >/dev/null
    rm -f "$W/esp.img"
}
lc() {      # lc N TEXT DESCRIPTION: a line in boot N's serial log
    if grep -qF -- "$2" "$W/clean$1.log"; then echo "PASS $3"; else echo "FAIL $3 (no \"$2\")"; rc=1; fi
}

ONLY=${MEDIA_ONLY:-1,2,3,4}
if [[ ,$ONLY, == *,1,* ]]; then
echo "== media boot 1: intel-hda + hda-duplex -> $W/out1.wav"
mkimg "$W/boot1.img" "$here/STARTUP-MEDIA1.TXT"
cp "$OVMF_VARS" "$W/vars1.fd"
start=$(date +%s)
timeout --kill-after=10 ${MEDIA_TIMEOUT:-900} qemu-system-x86_64 -machine q35 -m 256M \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" -drive if=pflash,format=raw,file="$W/vars1.fd" \
    -drive format=raw,file="$W/boot1.img" -serial file:"$W/serial1.log" -display none -net none -no-reboot \
    -audiodev wav,id=a,path="$W/out1.wav",out.frequency=48000 -device intel-hda -device hda-duplex,audiodev=a \
    ${QEMU_EXTRA:-} >"$W/qemu1.out" 2>&1
echo "   boot 1: QEMU ran $(( $(date +%s) - start ))s"
tr -d '\r' < "$W/serial1.log" > "$W/clean1.log"
lc 1 "RESULT wasapi OK" "WASAPI: MMDevAPI, formats, exclusive refused, AUTOCONVERTPCM, event-driven render 4 s, clock, volumes"
lc 1 "RESULT wasplay OK freq=2000" "WASAPI polling mode, 44.1 kHz int16 converted by the mixer"
lc 1 "RESULT dsplay OK" "DirectSound: primary/secondary buffers, Lock/Unlock, Play/Stop, cursors, notifications, volume, frequency, 3D"
lc 1 "RESULT wotone OK freq=1000" "winmm waveOut at the same time"
lc 1 "[portals] ACPI power off" "boot 1 finished"
if [ -s "$W/out1.wav" ]; then python3 "$here/analyze.py" "$W/out1.wav" --expect boot1 || rc=1
else echo "FAIL media boot 1: no WAV written"; rc=1; fi
fi

# player_boot N FILE STARTUP PNG WHAT EXTRA...: mplay.exe plays FILE; screenshots, the recorded sound, A/V sync
player_boot() {
    local n=$1 file=$2 st=$3 png=$4 what=$5; shift 5
    mkimg "$W/boot$n.img" "$st" "$file" "$@"
    cp "$OVMF_VARS" "$W/vars$n.fd"
    local start; start=$(date +%s)
    timeout --kill-after=10 ${MEDIA_TIMEOUT:-900} python3 "$here/player-test.py" --log "$W/serial$n.log" --shot "$W/$png" \
        --timeout ${MEDIA_TIMEOUT:-900} --qemu "-machine q35 -m 256M -drive if=pflash,format=raw,readonly=on,file=$OVMF_CODE \
        -drive if=pflash,format=raw,file=$W/vars$n.fd -drive format=raw,file=$W/boot$n.img -display none -net none -no-reboot \
        -audiodev wav,id=a,path=$W/out$n.wav,out.frequency=48000 -device intel-hda -device hda-duplex,audiodev=a ${QEMU_EXTRA:-}" > "$W/player$n.txt" 2>&1
    echo "   boot $n: QEMU ran $(( $(date +%s) - start ))s"
    sed 's/^/   /' "$W/player$n.txt"
    tr -d '\r' < "$W/serial$n.log" > "$W/clean$n.log"
    lc $n "mplay: 320x240 at 15/1 fps (stride 1280), audio 44100 Hz 2 ch" "Media Foundation: source reader on the $what"
    lc $n "RESULT mplay OK" "player: frames shown in a window (DIB section), sound through WASAPI, timecodes read back from the window"
    grep "RESULT mplay" "$W/clean$n.log" | sed 's/^/   /'
    local tc lags
    tc=$(grep -m1 -o "SCREEN timecode=[0-9]*" "$W/player$n.txt" | cut -d= -f2)
    lags=$(grep -o "SCREEN lag frames=[-0-9,]*" "$W/player$n.txt" | cut -d= -f2)
    if [ -n "$tc" ] && [ "$tc" -ge 30 ] && [ "$tc" -le 45 ]; then echo "PASS screenshot $W/$png shows frame $tc (asked at frame 30)"
    else echo "FAIL screenshot timecode \"$tc\" (expected 30..45)"; rc=1; fi
    if [ -n "$lags" ] && ! tr ',' '\n' <<<"$lags" | grep -qvE '^-?[01]$'; then
        echo "PASS the screen shows the frame the player presented last (5 screendumps, lag in frames: $lags)"
    else echo "FAIL screen lags behind the player (frames: $lags)"; rc=1; fi
    if [ -s "$W/out$n.wav" ]; then python3 "$here/analyze.py" "$W/out$n.wav" --expect player --log "$W/clean$n.log" || rc=1
    else echo "FAIL media boot $n: no WAV written"; rc=1; fi
}

if [[ ,$ONLY, == *,2,* ]]; then
echo "== media boot 2: the player: TEST.AVI (MJPEG 320x240 15 fps + MP3) -> $W/out2.wav, $W/player.png"
python3 "$here/mkmedia.py" "$W/TEST.AVI" 5 || { echo "FAIL media: mkmedia.py"; exit 1; }
player_boot 2 "$W/TEST.AVI" "$here/STARTUP-MEDIA2.TXT" player.png "AVI, MJPEG -> RGB32, MP3 -> PCM"
fi

if [[ ,$ONLY, == *,4,* ]]; then
echo "== media boot 4: TEST.MP4 (H.264 High 320x240 15 fps + AAC-LC): the source reader's API, then the player -> $W/out4.wav, $W/player4.png"
python3 "$here/mkmedia.py" "$W/TEST.MP4" 5 || { echo "FAIL media: mkmedia.py"; exit 1; }
ffmpeg -loglevel error -y -f lavfi -i testsrc2=s=64x64:r=25:d=0.4 -c:v libx264 -x264-params interlaced=1 "$W/INTER.MP4" &&
ffmpeg -loglevel error -y -f lavfi -i testsrc2=s=64x64:r=25:d=0.4 -c:v libx264 -pix_fmt yuv420p10le "$W/TENBIT.MP4" || { echo "FAIL media: ffmpeg"; exit 1; }
player_boot 4 "$W/TEST.MP4" "$here/STARTUP-MEDIA4.TXT" player4.png "MP4, H.264 -> RGB32, AAC -> PCM" "$W/INTER.MP4" "$W/TENBIT.MP4"
lc 4 "RESULT mfmp4 OK" "source reader on MP4: native types, H.264 -> NV12 and RGB32, AAC -> PCM and float, seeking, Annex B samples, interlaced and 10-bit refused"
grep "mfmp4" "$W/clean4.log" | sed 's/^/   /'
fi

if [[ ,$ONLY, == *,3,* ]]; then
echo "== media boot 3: intel-hda + hda-duplex, -audiodev none (silent input): WASAPI capture"
mkimg "$W/boot3.img" "$here/STARTUP-MEDIA3.TXT"
cp "$OVMF_VARS" "$W/vars3.fd"
start=$(date +%s)
timeout --kill-after=10 ${MEDIA_TIMEOUT:-900} qemu-system-x86_64 -machine q35 -m 256M \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" -drive if=pflash,format=raw,file="$W/vars3.fd" \
    -drive format=raw,file="$W/boot3.img" -serial file:"$W/serial3.log" -display none -net none -no-reboot \
    -audiodev none,id=c -device intel-hda -device hda-duplex,audiodev=c ${QEMU_EXTRA:-} >"$W/qemu3.out" 2>&1
echo "   boot 3: QEMU ran $(( $(date +%s) - start ))s"
tr -d '\r' < "$W/serial3.log" > "$W/clean3.log"
lc 3 "RESULT wascap OK" "WASAPI capture (event-driven) from hda-duplex: packets at the device rate, continuous positions"
grep "RESULT wascap" "$W/clean3.log" | sed 's/^/   /'
fi

[ $rc = 0 ] && echo "== media tests passed" || echo "== media tests FAILED"
exit $rc
