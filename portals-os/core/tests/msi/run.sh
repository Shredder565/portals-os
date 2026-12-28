#!/usr/bin/env bash
# run.sh [OUT_DIR] - setup programs on Portals Core in QEMU, with the kernel and programs build.sh made (OUT_DIR, default out/):
#   1. host: the cabinet, compound-file and table readers (win32/msi/{cab,cfb,msidb}.h) against cabinets made here and
#      against cabextract, and damaged files under ASan / UBSan (msitest.py);
#   2. packages made with msitools (wixl, msibuild) and 64-bit NSIS installers (makensis) without windows: installed, repaired,
#      features added and removed, upgraded, rolled back, refused, removed (msitest.c), as an administrator and as a user;
#   3. the same through their windows on the desktop, the consent prompt and Settings > Apps (gui-test.py).
# Nothing of it runs on the host but our own readers. MSI_REAL=FILE.msi also installs a real package in step 3
# (per-user, x64). MSI_NSIS=FILE.exe takes that installer made from setup.nsi for the windows (a 32-bit one: tests/wow64). MSI_ONLY=host|silent|gui runs one part (MSI_GUI=msi|nsis: half of the last). Work files: $W (default /tmp/msi-test).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd); core=$(cd "$here/../.." && pwd); O=$(cd "${1:-$core/out}" && pwd); W=${W:-/tmp/msi-test}; only=${MSI_ONLY:-}
CC=${CC:-x86_64-w64-mingw32-gcc}; CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}; VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}; rc=0
for t in mformat mcopy qemu-system-x86_64 "$CC" python3 wixl msibuild; do command -v $t >/dev/null || { echo "SKIP setup program tests: missing $t"; exit 0; }; done
for f in BOOTX64.EFI system/msi.dll system/msiexec.exe system/explorer.exe apps/settings.exe apps/run.exe; do [ -f "$O/$f" ] || { echo "FAIL msi: $O/$f not found (run ./build.sh)"; exit 1; }; done
rm -rf "$W"; mkdir -p "$W/p" "$W/shots"
"$CC" -O2 -s -shared -o "$W/p/ca.dll" "$here/ca.c" -lmsi && "$CC" -DCA_EXE -O2 -s -o "$W/p/ca.exe" "$here/ca.c" && "$CC" -O2 -s -Wall -o "$W/p/msitest.exe" "$here/msitest.c" -lmsi -lshell32 -ladvapi32 || { echo "FAIL msi: the test programs do not build"; exit 1; }
python3 "$here/mkpkg.py" "$W/p" > "$W/mkpkg.log" 2>&1 || { cat "$W/mkpkg.log"; echo "FAIL msi: the test packages"; exit 1; }
grep -E "^(packages|SKIP)" "$W/mkpkg.log"; rm -rf "$W/p/src"
if [ -z "$only" ] || [ "$only" = host ]; then echo "== setup files: the readers (host)"; python3 "$here/msitest.py" "$W" "$W"/p/*.msi "$W"/p/*.cab ${MSI_REAL:+"$MSI_REAL"} || rc=1; fi
image() {   # image NAME STARTUP FILES...
    local img="$W/esp.img" n=$1 s=$2; shift 2; rm -f "$img"; local mb=96; [ -n "${MSI_REAL:-}" ] && mb=320; truncate -s ${mb}M "$img"
    mformat -i "$img" -T $((mb * 2048)) -h 64 -s 32 -v PORTALS ::; mmd -i "$img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS ::/PORTALS/SYSTEM ::/T
    mcopy -i "$img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI; mcopy -i "$img" "$O"/apps/{settings,run,cmd,notepad,terminal}.exe ::/PORTALS/APPS/; mcopy -i "$img" "$O"/system/*.dll "$O"/system/*.exe ::/PORTALS/SYSTEM/
    if ls "$O"/fonts/*.ttf >/dev/null 2>&1; then mmd -i "$img" ::/PORTALS/FONTS; mcopy -i "$img" "$O"/fonts/* ::/PORTALS/FONTS/; fi
    if ls "$O"/syswow64/* >/dev/null 2>&1; then mmd -i "$img" ::/PORTALS/SYSWOW64; mcopy -i "$img" "$O"/syswow64/* ::/PORTALS/SYSWOW64/; fi
    mcopy -i "$img" "$@" ::/T/; printf "$s" > "$W/startup.txt"; mcopy -i "$img" "$W/startup.txt" ::/PORTALS/STARTUP.TXT
    python3 "$core/tools/mkgpt.py" "$W/$n.img" "$img" >/dev/null; rm -f "$img"; cp "$VARS" "$W/vars.fd"
}
if [ -z "$only" ] || [ "$only" = silent ]; then
    echo "== setup programs without windows (QEMU)"
    image silent 'C:\\T\\msitest.exe machine C:\\T\r\nrunas /limited C:\\T\\msitest.exe user C:\\T\r\nshutdown\r\n' "$W"/p/*
    s=$(date +%s); timeout --kill-after=10 ${TIMEOUT:-600} qemu-system-x86_64 -machine q35 -m 512M -smp 2 $( [ -w /dev/kvm ] && echo -enable-kvm -cpu host ) -drive if=pflash,format=raw,readonly=on,file="$CODE" -drive if=pflash,format=raw,file="$W/vars.fd" \
        -drive format=raw,file="$W/silent.img" -serial file:"$W/serial-silent.log" -display none -net none -no-reboot >"$W/qemu.out" 2>&1
    echo "   QEMU ran $(( $(date +%s) - s ))s"; tr -d '\r' < "$W/serial-silent.log" > "$W/silent.clean"
    grep -E "^FAIL" "$W/silent.clean"
    for m in machine user; do l=$(grep "^msitest $m: " "$W/silent.clean"); if [[ "$l" == *", 0 failed" ]]; then echo "PASS $l"; else echo "FAIL msitest $m (${l:-did not finish})"; rc=1; fi; done
    rm -f "$W/silent.img"
fi
if [ -z "$only" ] || [ "$only" = gui ]; then
    echo "== setup programs with their windows (QEMU)"
    [ -n "${MSI_NSIS:-}" ] && cp "$MSI_NSIS" "$W/p/nsis-lzma.exe"
    n=0; f=("$W/p/v1.msi"); [ -f "$W/p/nsis-lzma.exe" ] && { n=1; f+=("$W/p/nsis-lzma.exe"); }; [ -n "${MSI_REAL:-}" ] && { cp "$MSI_REAL" "$W/real.msi"; f+=("$W/real.msi"); }
    image gui 'desktop\r\n' "${f[@]}"
    timeout --kill-after=10 1500 python3 "$here/gui-test.py" --img "$W/gui.img" --code "$CODE" --vars "$W/vars.fd" --work "$W" --core "$core" --nsis $n --real "${MSI_REAL:-}" --only "${MSI_GUI:-}" || rc=1
    rm -f "$W/gui.img" "$W/real.msi"
fi
[ $rc = 0 ] && echo "== setup programs: OK" || echo "== setup programs: FAILED (work files in $W)"
exit $rc
