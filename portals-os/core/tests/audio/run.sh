#!/usr/bin/env bash
# run.sh [OUT_DIR] - sound tests of Portals Core (drivers/audio, win32/winmm).
#   1. host unit tests (run-host.sh): mixer, resampler, codec graph parsing;
#   2. four QEMU boots (OVMF, no KVM needed) with the kernel build.sh made:
#      boot 1: intel-hda + hda-duplex, output recorded with -audiodev wav:
#              PlaySound of a WAV (sndwav, in the background) and a waveOut
#              sine (sndtone) at the same time, Beep + MessageBeep (sndbeep),
#              "sound test" at master volume 100% and 50%, the winmm API
#              checks (sndapi); analyze.py then measures the WAV on the host:
#              both tones present and mixed, levels, waveOutSetVolume halves
#              the amplitude, durations, no dropouts;
#      boot 2: ich9-intel-hda + hda-output (output-only codec), the device
#              switched to 44.1 kHz ("sound rate 44100"), checked the same way;
#      boot 3: intel-hda + hda-micro with -audiodev none, whose input is
#              silence in real time: capture through waveIn (sndrec). The wav
#              audiodev cannot record, so captured content is not compared.
#      boot 4: intel-hda + hda-duplex: XAudio2, X3DAudio and XInput (xa2), the
#              WAV's segments measured by frequency.
#   3. the codec verb dumps ("sound dump") of the first three boots are parsed by
#      the host test again.
# Work files, WAVs and serial logs: $W (default /tmp/audio-test).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
O=$(cd "${1:-$core/out}" && pwd)
W=${W:-/tmp/audio-test}
CC=${CC:-x86_64-w64-mingw32-gcc}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
rc=0
"$here/run-host.sh" || rc=1
for t in mformat mcopy qemu-system-x86_64 "$CC" python3; do
    command -v $t >/dev/null || { echo "SKIP audio QEMU tests: missing $t"; exit $rc; }
done
if ! qemu-system-x86_64 -device help 2>/dev/null | grep -q '"intel-hda"'; then echo "SKIP audio QEMU tests: QEMU has no intel-hda"; exit $rc; fi
[ -f "$O/BOOTX64.EFI" ] || { echo "FAIL audio: $O/BOOTX64.EFI not found (run ./build.sh)"; exit 1; }
rm -rf "$W"; mkdir -p "$W/apps"

echo "== audio: test programs and boot images in $W"
for f in "$here"/apps/*.c; do
    "$CC" -O2 -s -Wall -o "$W/apps/$(basename "${f%.c}").exe" "$f" -lwinmm -lole32 || { echo "FAIL audio: $f does not compile"; exit 1; }
done
python3 "$here/mkwav.py" "$W/apps/TONE1K.WAV" 1000 3 22050 1 16 12000
mkimg() {   # mkimg IMAGE STARTUP
    rm -f "$W/esp.img"; truncate -s 32M "$W/esp.img"
    mformat -i "$W/esp.img" -T 65536 -h 64 -s 32 -v PORTALS ::
    mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
    mcopy -i "$W/esp.img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
    mcopy -i "$W/esp.img" "$W"/apps/* ::/PORTALS/APPS/
    mcopy -i "$W/esp.img" "$2" ::/PORTALS/STARTUP.TXT
    python3 "$core/tools/mkgpt.py" "$1" "$W/esp.img" >/dev/null
    rm -f "$W/esp.img"
}
boot() {    # boot N STARTUP AUDIO-ARGS: runs until Portals powers off (STARTUP ends with shutdown)
    local n=$1
    mkimg "$W/boot$n.img" "$2"
    cp "$OVMF_VARS" "$W/vars$n.fd"
    local start=$(date +%s)
    timeout --kill-after=10 ${AUDIO_TIMEOUT:-900} qemu-system-x86_64 -machine q35 -m 256M \
        -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" -drive if=pflash,format=raw,file="$W/vars$n.fd" \
        -drive format=raw,file="$W/boot$n.img" -serial file:"$W/serial$n.log" -display none -net none -no-reboot \
        $3 ${QEMU_EXTRA:-} >"$W/qemu$n.out" 2>&1
    echo "   boot $n: QEMU ran $(( $(date +%s) - start ))s (exit code $?)"
    tr -d '\r' < "$W/serial$n.log" > "$W/clean$n.log"
    grep "^VERB \|^# codec" "$W/clean$n.log" > "$W/dump$n.verbs" || true
}
lc() {      # lc N TEXT DESCRIPTION: a line in boot N's serial log
    if grep -qF -- "$2" "$W/clean$1.log"; then echo "PASS $3"; else echo "FAIL $3 (no \"$2\")"; rc=1; fi
}

ONLY=${AUDIO_ONLY:-1,2,3,4}
if [[ ,$ONLY, == *,1,* ]]; then
echo "== audio boot 1: intel-hda + hda-duplex -> $W/out1.wav"
boot 1 "$here/STARTUP-AUDIO.TXT" "-audiodev wav,id=a,path=$W/out1.wav,out.frequency=48000 -device intel-hda -device hda-duplex,audiodev=a"
lc 1 "codec 0: QEMU codec 0022, 1 outputs, 1 inputs" "hda: controller reset, CORB/RIRB, codec found and parsed"
lc 1 "MSI, CORB/RIRB commands" "hda: MSI interrupts, commands through the CORB/RIRB rings"
lc 1 "output 0: line out (jack): 0x03 pin <- 0x02 DAC" "hda: output path line out <- DAC"
lc 1 "RESULT sndtone OK order=1" "waveOut: 4 s of 440 Hz, callbacks in order, timing, positions"
lc 1 "RESULT sndwav OK" "PlaySound(SND_FILENAME | SND_SYNC) of a WAV file, at the same time"
lc 1 "RESULT sndbeep OK" "Beep(1500, 500) blocks 500 ms; MessageBeep"
lc 1 "RESULT sndapi OK" "winmm API: caps, formats, CALLBACK_EVENT, reset, loops, errors, PlaySound memory/async/purge, timers"
lc 1 "sound: master volume 50%" "shell: sound vol"
if grep -A8 "snooze 4500" "$W/clean1.log" | grep -q "output stopped" && grep -A8 "snooze 4500" "$W/clean1.log" | grep -q "codec D3"; then
    echo "PASS idle: output stopped and codec in D3 after 3 s without sound (then powered up again for sound test)"
else echo "FAIL idle: no stop / D3 after snooze"; rc=1; fi
lc 1 "[portals] ACPI power off" "boot 1 finished"
grep -E "xruns|interrupts" "$W/clean1.log" | tail -1 | sed 's/^ */   /'
if [ -s "$W/out1.wav" ]; then python3 "$here/analyze.py" "$W/out1.wav" --expect boot1 || rc=1
else echo "FAIL audio boot 1: no WAV written"; rc=1; fi
fi

if [[ ,$ONLY, == *,2,* ]]; then
echo "== audio boot 2: ich9-intel-hda + hda-output at 44.1 kHz -> $W/out2.wav"
boot 2 "$here/STARTUP-AUDIO2.TXT" "-audiodev wav,id=b,path=$W/out2.wav,out.frequency=44100 -device ich9-intel-hda -device hda-output,audiodev=b"
lc 2 "sound: device rate 44100 Hz" "sound rate 44100: device switched to 44.1 kHz"
lc 2 "fmt 4011" "stream format 44.1 kHz 16-bit stereo"
lc 2 "RESULT sndwav OK" "PlaySound on the 44.1 kHz device"
lc 2 "RESULT sndrec NODEV" "waveInGetNumDevs is 0 on an output-only codec"
if [ -s "$W/out2.wav" ]; then python3 "$here/analyze.py" "$W/out2.wav" --expect boot2 || rc=1
else echo "FAIL audio boot 2: no WAV written"; rc=1; fi
fi

if [[ ,$ONLY, == *,3,* ]]; then
echo "== audio boot 3: intel-hda + hda-micro, -audiodev none (silent input): capture"
boot 3 "$here/STARTUP-AUDIO3.TXT" "-audiodev none,id=c -device intel-hda -device hda-micro,audiodev=c"
lc 3 "input 0: mic (jack), recording: 0x04 ADC <- 0x05 pin" "hda: input path mic -> ADC"
lc 3 "RESULT sndrec OK buffers=4 bytes=32000" "waveIn: 1 s at 16 kHz mono captured (resampled from 48 kHz) into 4 buffers"
fi

if [[ ,$ONLY, == *,4,* ]]; then
echo "== audio boot 4: XAudio2, X3DAudio and XInput -> $W/out4.wav"
boot 4 "$here/STARTUP-AUDIO4.TXT" "-audiodev wav,id=a,path=$W/out4.wav,out.frequency=48000 -device intel-hda -device hda-duplex,audiodev=a"
lc 4 "RESULT xa2 OK" "XAudio2 2.9 and 2.7: voices, loops, callbacks, SamplesPlayed, operation sets, volume meter, ADPCM; X3DAudioCalculate; XInput without a pad"
grep "xa2: " "$W/clean4.log" | sed 's/^/   /'
if [ -s "$W/out4.wav" ]; then python3 "$here/analyze.py" "$W/out4.wav" --expect xaudio2 || rc=1
else echo "FAIL audio boot 4: no WAV written"; rc=1; fi
fi

if [ "$ONLY" = 1,2,3,4 ]; then
echo "== audio: codec verb dumps of the three boots, parsed on the host"
B=${B:-/tmp/audio-host}
if [ -x "$B/test_host" ]; then
    "$B/test_host" "$W/dump1.verbs" --expect "QEMU codec 0022: out=line out:03<-02 in=line in:05->04" \
        "$W/dump2.verbs" --expect "QEMU codec 0012: out=line out:03<-02" \
        "$W/dump3.verbs" --expect "QEMU codec 0032: out=speaker:03<-02 in=mic:05->04" > "$W/dumps.txt"
    r=$?
    grep -E "verbs ->|FAIL" "$W/dumps.txt" | sed 's/^ */   /'
    if [ $r = 0 ]; then echo "PASS codec dumps captured in QEMU parse to the same paths on the host"; else echo "FAIL codec dumps"; rc=1; fi
fi
fi
[ $rc = 0 ] && echo "== audio tests passed" || echo "== audio tests FAILED"
exit $rc
