#!/usr/bin/env bash
# run.sh [OUT_DIR] - Portals Core from a CD (out/portals-core.iso): C: is made in memory (drivers/setup/live.c), the desktop,
# the fonts and the registry are there; a disk with \PORTALS\APPS on it never becomes C: and is not written; with little
# memory it still starts. (The live ISO's own menu: scripts/test-core-iso.py.)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd); core=$(cd "$here/../.." && pwd); O=$(cd "${1:-$core/out}" && pwd); W=${W:-/tmp/live-test}
for t in qemu-system-x86_64 mformat mcopy; do command -v $t >/dev/null || { echo "SKIP live tests: missing $t"; exit 0; }; done
rm -rf "$W"; mkdir -p "$W"; rc=0
CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}; VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
[ -w /dev/kvm ] && K="-enable-kvm -cpu host" || K="-cpu max"
ck() { if [ "$1" = 0 ]; then echo "PASS live $2"; else echo "FAIL live $2: $(tail -n 4 "$W/log" | tr -d '\r' | tr '\n' '~' | cut -c1-300)"; rc=1; fi; }
has() { tr -d '\r' < "$W/log" | grep -aqF -- "$1"; }
# boot NAME UNTIL QEMU-OPTIONS...: until the text (or 240 s), then "desktop" is typed over the serial port
boot() {
    local until=$1; shift
    cp "$VARS" "$W/vars.fd"; rm -f "$W/log" "$W/in" "$W/ser.in" "$W/ser.out"; mkfifo "$W/ser.in" "$W/ser.out"
    cat "$W/ser.out" > "$W/log" & local c=$!
    qemu-system-x86_64 -machine q35 $K -smp 2 -drive if=pflash,format=raw,readonly=on,file="$CODE" -drive if=pflash,format=raw,file="$W/vars.fd" \
        -display none -net none -no-reboot -serial pipe:"$W/ser" "$@" 2>"$W/err" & local q=$!
    exec 7> "$W/ser.in"
    local typed=0
    for i in $(seq 480); do
        sleep 0.5; kill -0 $q 2>/dev/null || break
        if [ $typed = 0 ] && has 'Type "help" for commands.'; then typed=1; sleep 1; printf 'C:\\PORTALS\\SYSWOW64\\regsvr32.exe /s nothere.dll\r' >&7; sleep 6; printf 'desktop\r' >&7; fi
        [ $typed = 1 ] && has "$until" && break
    done
    sleep 1; exec 7>&-; kill $q 2>/dev/null; wait $q 2>/dev/null; wait $c 2>/dev/null
}
# somebody's disk: FAT32 with a \PORTALS\APPS folder
truncate -s 64M "$W/other.img"; mformat -i "$W/other.img" -F -v OTHER ::; mmd -i "$W/other.img" ::/PORTALS ::/PORTALS/APPS; echo mine > "$W/mine.txt"; mcopy -i "$W/other.img" "$W/mine.txt" ::/PORTALS/APPS/; before=$(sha256sum < "$W/other.img")
boot "shell ready" -m 1024 -cdrom "$O/portals-core.iso" -drive if=none,id=o,format=raw,file="$W/other.img" -device virtio-blk-pci,drive=o
has "[live] C: is in memory" && ! has "SOME COULD NOT"; ck $? "CD: C: is made in memory and filled"
has "default hives created in C:"; ck $? "CD: the registry is on it"
has "TrueType faces from"; ck $? "CD: the fonts are found"
if [ -f "$O/syswow64/portals32.dll" ]; then has "regsvr32.exe exited with code"; ck $? "CD: a 32-bit program runs"; fi
has "shell ready"; ck $? "CD: the desktop starts (explorer.exe)"
has "D: is fat/exfat/ntfs on vblk0"; ck $? "CD: somebody's disk with a \\PORTALS\\APPS folder is D:, not C:"
[ "$(sha256sum < "$W/other.img")" = "$before" ]; ck $? "CD: and not a byte of it has changed"
# what is on the live ISO: the core with its files inside, on a stick that has nothing else; more memory and processors than
# most virtual machines have. The firmware offers no file but the core itself.
if command -v python3 >/dev/null; then
    mkdir -p "$W/d/PORTALS"
    for s in apps:APPS system:SYSTEM fonts:FONTS syswow64:SYSWOW64; do [ -d "$O/${s%%:*}" ] && mkdir "$W/d/PORTALS/${s#*:}" && find "$O/${s%%:*}" -maxdepth 1 -type f -exec cp -t "$W/d/PORTALS/${s#*:}" {} +; done
    printf 'ver\r\n' > "$W/d/PORTALS/STARTUP.TXT"
    python3 "$core/tools/mklive.py" "$O/BOOTX64.EFI" "$W/d" "$W/live.efi" >/dev/null; ck $? "live ISO: the core with its files inside is made"
    truncate -s 64M "$W/stick.img"; mformat -i "$W/stick.img" -F ::; mmd -i "$W/stick.img" ::/EFI ::/EFI/BOOT; mcopy -i "$W/stick.img" "$W/live.efi" ::/EFI/BOOT/BOOTX64.EFI
    boot "shell ready" -m 4096 -smp 8 -device qemu-xhci -drive if=none,id=s,format=raw,file="$W/stick.img" -device usb-storage,drive=s
    has "shell ready" && ! has "SOME COULD NOT"; ck $? "live ISO: the desktop starts from the core's file alone, from a USB stick, with 8 CPUs"
    rm -rf "$W/d" "$W/stick.img" "$W/live.efi"
fi
boot "desktop ready" -m 192 -cdrom "$O/portals-core.iso"
has "desktop ready" || has "shell ready"; ck $? "CD with 192 MB of memory: starts"
[ $rc = 0 ] && echo "== live: all passed" || echo "== live: FAILED (last log: $W/log)"
exit $rc
