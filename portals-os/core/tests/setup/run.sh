#!/usr/bin/env bash
# run.sh [OUT_DIR] - installing Portals Core to a disk with portals-setup.exe (setup-test.py has what each part checks):
#   host     disk tables, probing, formatters, power cuts after every write, fuzzing (host/run-host.sh)
#   refuse   disks setup must not touch
#   whole    an empty disk on virtio, AHCI and NVMe, with 1 and 4 processors
#   windows  free space next to "Windows"; boot menu; repair; remove
#   log      every write of an installation recorded and the power cut after each (replay)
#   cut      power cuts during the installation (CUTS=6)
# PARTS="host refuse ..." runs some of them; work files, logs, screenshots: $W (default /tmp/setup-test).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
O=$(cd "${1:-$core/out}" && pwd)
export W=${W:-/tmp/setup-test}
CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
PARTS=${PARTS:-host refuse whole windows log cut}
rc=0
mkdir -p "$W"
case " $PARTS " in *" host "*) "$here/host/run-host.sh" || rc=1 ;; esac
[ "$PARTS" = host ] && exit $rc
for t in qemu-system-x86_64 mformat mcopy mkntfs ntfs-3g parted fsck.fat x86_64-w64-mingw32-gcc; do command -v $t >/dev/null || { echo "SKIP setup tests in QEMU: missing $t"; exit $rc; }; done
[ -f "$O/apps/portals-setup.exe" ] && [ -f "$O/system/portalsboot.efi" ] || { echo "FAIL setup: portals-setup.exe or portalsboot.efi not in $O (run ./build.sh)"; exit 1; }
x86_64-w64-mingw32-gcc -O2 -s -Wall -Wextra -o "$W/suprobe.exe" "$here/apps/suprobe.c" || exit 1
# the installation stick: what build.sh puts on portals-core.img, starting the desktop
mb=$(( $(du -scm "$O/apps" "$O/system" "$O/fonts" "$O/syswow64" "$O/BOOTX64.EFI" 2>/dev/null | tail -1 | cut -f1) * 5 / 4 + 16 ))
[ $mb -lt 64 ] && mb=64                              # FAT32 needs 65525 clusters
rm -f "$W/stick.fat"; truncate -s ${mb}M "$W/stick.fat"
export MTOOLS_SKIP_CHECK=1
mformat -i "$W/stick.fat" -F -c 1 -v PORTALS :: && mmd -i "$W/stick.fat" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS ::/PORTALS/SYSTEM ::/PORTALS/FONTS &&
mcopy -i "$W/stick.fat" "$O/BOOTX64.EFI" ::/EFI/BOOT/ &&
mcopy -i "$W/stick.fat" $(find "$O/apps" -maxdepth 1 -type f) "$W/suprobe.exe" ::/PORTALS/APPS/ &&
mcopy -i "$W/stick.fat" $(find "$O/system" -maxdepth 1 -type f) ::/PORTALS/SYSTEM/ || { echo "FAIL setup: making the stick"; exit 1; }
[ -d "$O/fonts" ] && mcopy -i "$W/stick.fat" "$O"/fonts/* ::/PORTALS/FONTS/
[ -d "$O/syswow64" ] && mmd -i "$W/stick.fat" ::/PORTALS/SYSWOW64 && mcopy -i "$W/stick.fat" "$O"/syswow64/* ::/PORTALS/SYSWOW64/       # for 32-bit programs
printf 'desktop\r\n' > "$W/STARTUP.TXT"; mcopy -i "$W/stick.fat" "$W/STARTUP.TXT" ::/PORTALS/
python3 "$core/tools/mkgpt.py" "$W/stick.img" "$W/stick.fat"; rm -f "$W/stick.fat"
echo "== installation stick: $(stat -c %s "$W/stick.img") bytes"
t() { python3 "$here/setup-test.py" --stick "$W/stick.img" --code "$CODE" --vars "$VARS" --out "$W" "$@" || rc=1; }
for p in $PARTS; do
    case $p in
        refuse)
            cp "$W/stick.img" "$W/stick2.img"
            printf 'suprobe rules\r\nrunas /limited suprobe low\r\ndesktop\r\n' > "$W/STARTUP.TXT"
            mcopy -o -i "$W/stick2.img@@1M" "$W/STARTUP.TXT" ::/PORTALS/
            t --scenario refuse --stick "$W/stick2.img"; rm -f "$W/stick2.img" ;;
        whole) t --scenario whole --bus virtio --smp 1; t --scenario whole --bus ahci --smp 4; t --scenario whole --bus nvme --smp 4 ;;
        whole-*) IFS=- read -r _ b s <<<"$p"; t --scenario whole --bus "$b" --smp "$s" ;;
        windows) t --scenario windows --bus "${BUS:-ahci}" --smp 2 ;;
        log) t --scenario log ;;
        cut) t --scenario cut --cuts "${CUTS:-6}" --smp 2 ;;
    esac
done
[ $rc = 0 ] && echo "== setup tests: all passed" || echo "== setup tests: FAILED"
exit $rc
