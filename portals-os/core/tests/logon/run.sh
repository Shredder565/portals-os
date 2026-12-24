#!/usr/bin/env bash
# run.sh [OUT_DIR] - logon, sessions and the hardened access checks of Portals Core in QEMU,
# with the kernel build.sh made (OUT_DIR, default out/).
#   1. a disk booted twice in the text console (logontest.exe as the elevated shell, as the
#      standard users alice and bob): folder listing / attributes / execute / delete-child
#      checks, lpSecurityAttributes on files, folders, sections and keys, named sections,
#      privileges (shutdown, system time, base priority, load driver, symbolic links, Global\),
#      UIPI between a Medium process and a High window, message port names, COM access and
#      launch permissions; per-user profiles and HKCU hives that survive the restart; the
#      machine is powered off through ExitWindowsEx with the privilege enabled.
#   2. the desktop, booted twice on one disk (logon-test.py with the PS/2 keyboard and mouse):
#      first boot "create your account", the shell program started with the user's token,
#      Win+L lock and unlock, a wrong password, Ctrl+Alt+Del (change the password, sign out,
#      switch user), a second account, settings per user that survive the restart, shutting
#      down from the logon screen; meanwhile the shell program plays the spy (screen pixels,
#      clipboard, SendInput against the secure desktop) and the delay after wrong passwords
#      grows; boot 3: "secure_console on", the text console asks for an administrator on the
#      serial port. Screenshots: $W/logon-*.png.
# Work files and logs: $W (default /tmp/logon-test). LG_ONLY=sec|gui runs one part.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
O=$(cd "${1:-$core/out}" && pwd)
W=${W:-/tmp/logon-test}
CC=${CC:-x86_64-w64-mingw32-gcc}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
only=${LG_ONLY:-}
rc=0
for t in mformat mcopy qemu-system-x86_64 "$CC" python3; do
    command -v $t >/dev/null || { echo "SKIP logon tests: missing $t"; exit 0; }
done
[ -f "$O/BOOTX64.EFI" ] && [ -f "$O/apps/services.exe" ] || { echo "FAIL logon: $O/BOOTX64.EFI or services.exe not found (run ./build.sh)"; exit 1; }
rm -rf "$W"; mkdir -p "$W/apps"
echo "== logon: test program in $W"
"$CC" -O2 -s -Wall -Wno-unused-function -o "$W/apps/logontest.exe" "$here/logontest.c" -ladvapi32 -lole32 -loleaut32 -luuid -lshell32 -luserenv -luser32 -lgdi32 ||
    { echo "FAIL logon: building logontest.exe"; exit 1; }
echo "   logontest.exe: $(stat -c %s "$W/apps/logontest.exe") bytes"
mkimg() {   # mkimg NAME STARTUP
    rm -f "$W/esp.img"; truncate -s 32M "$W/esp.img"
    mformat -i "$W/esp.img" -T 65536 -h 64 -s 32 -v PORTALS ::
    mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
    mcopy -i "$W/esp.img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
    mcopy -i "$W/esp.img" "$W"/apps/* "$O/apps/services.exe" "$O/apps/sc.exe" "$O/apps/hello.exe" ::/PORTALS/APPS/
    mcopy -i "$W/esp.img" "$2" ::/PORTALS/STARTUP.TXT
    if ls "$O"/fonts/*.ttf >/dev/null 2>&1; then mmd -i "$W/esp.img" ::/PORTALS/FONTS; mcopy -i "$W/esp.img" "$O"/fonts/* ::/PORTALS/FONTS/; fi
    python3 "$core/tools/mkgpt.py" "$W/$1.img" "$W/esp.img" >/dev/null
    rm -f "$W/esp.img"
}
startup() { mcopy -o -i "$1@@1M" "$2" ::/PORTALS/STARTUP.TXT; }   # another STARTUP.TXT for the next boot of the same disk
boot() {    # boot IMAGE LOG
    cp "$OVMF_VARS" "$W/vars.fd"
    local start=$(date +%s)
    timeout --kill-after=10 ${LG_TIMEOUT:-600} qemu-system-x86_64 -machine q35 -m 512M -smp 2 $( [ -w /dev/kvm ] && echo -enable-kvm -cpu host ) \
        -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" -drive if=pflash,format=raw,file="$W/vars.fd" \
        -drive format=raw,file="$1" -serial file:"$2" -display none -net none -no-reboot ${QEMU_EXTRA:-} >"$W/qemu.out" 2>&1
    echo "   QEMU ran $(( $(date +%s) - start ))s"
    tr -d '\r' < "$2" > "$2.clean"
}
lc() { if grep -qF -- "$2" "$1.clean"; then echo "PASS $3"; else echo "FAIL $3 (no \"$2\")"; rc=1; fi; }
nc() { if grep -qF -- "$2" "$1.clean"; then echo "FAIL $3 (found \"$2\")"; rc=1; else echo "PASS $3"; fi; }
n() { grep -o "RESULT logontest $2 OK checks=[0-9]*" "$1.clean" | grep -o '[0-9]*$'; }

if [ -z "$only" ] || [ "$only" = sec ]; then
    mkimg lgsec "$here/STARTUP-LGSEC.TXT"
    echo "== logon/security: boot 1"; boot "$W/lgsec.img" "$W/serial-lgsec1.log"
    startup "$W/lgsec.img" "$here/STARTUP-LGSEC2.TXT"
    echo "== logon/security: boot 2 of the same disk"; boot "$W/lgsec.img" "$W/serial-lgsec2.log"
    L1="$W/serial-lgsec1.log"; L2="$W/serial-lgsec2.log"
    grep -h "^check .* FAILED" "$L1.clean" "$L2.clean" | sed 's/^/   /'
    lc $L1 "[registry] default profile: C:\\Users\\Default\\NTUSER.DAT written" "first boot: the default profile's hive (the template of new users)"
    lc $L1 "RESULT logontest setup OK" "setup: CreateFile / CreateDirectory / RegCreateKeyEx honour lpSecurityAttributes ($(n $L1 setup) checks)"
    lc $L1 "[registry] first logon of alice: profile C:\\Users\\alice made" "runas /user: the user's profile and hive are made on the first logon"
    lc $L1 "RESULT logontest user OK" "a standard user: profile + environment + known folders + HKCU; listing, attributes, execute, delete-child, sections, privileges, port names, UIPI ($(n $L1 user) checks)"
    lc $L1 "RESULT logontest other OK" "a second user: the first one's profile, files and hive are closed; its own HKCU is empty ($(n $L1 other) checks)"
    lc $L1 "holder: got WM_USER+2 wparam=7" "UIPI: the message the High window opted in arrived"
    nc $L1 "holder: UNEXPECTED" "UIPI: nothing else reached the High window"
    lc $L1 "holder: leaving, title=high-secret-title" "UIPI: its title was not changed"
    lc $L1 "[gui] UIPI: process" "UIPI: the kernel logged what it blocked"
    lc $L1 "may not create the well-known port name \\PORTALS\\scm-impostor" "port names: the refusal is in the security log"
    lc $L1 "RESULT logontest comcli OK" "COM: default access permission, AppID AccessPermission, LaunchPermission, CoQueryClientBlanket / CoImpersonateClient ($(n $L1 comcli) checks)"
    lc $L1 "[com] {4C470003-1111-4A6B-8C7D-9E0F1A2B3C4D}: the caller has no launch permission" "COM: the launch refusal is logged"
    nc $L1 "comsrv c: class registered" "COM: the server without launch permission was never started"
    lc $L1 "RESULT logontest admin OK" "the elevated administrator: privileges held but to be enabled, SetSystemTime, the real COM server ($(n $L1 admin) checks)"
    nc $L1 "squat: GOT A REQUEST" "port names: a user sitting on a COM class's port name gets nobody else's calls"
    lc $L1 "refused for alice" "privileges: refused shutdowns are in the security log"
    lc $L1 "the system time was changed by User" "privileges: the clock change is logged"
    lc $L1 "RESULT logontest shutdown OK" "ExitWindowsEx with SeShutdownPrivilege enabled"
    lc $L1 "[portals] ACPI power off" "... powers the machine off"
    nc $L1 "crashed" "boot 1: no crash"
    lc $L2 "[registry] alice: hive loaded from C:\\Users\\alice\\NTUSER.DAT" "boot 2: the user's hive is loaded from the profile"
    lc $L2 "RESULT logontest user2 OK" "boot 2: alice's HKCU setting survived the restart ($(n $L2 user2) checks)"
    lc $L2 "RESULT logontest other2 OK" "boot 2: bob's too, and the others' hives are still closed ($(n $L2 other2) checks)"
    nc $L2 "crashed" "boot 2: no crash"
    lc $L2 "[portals] ACPI power off" "boot 2: shutdown"
    if command -v fsck.fat >/dev/null; then
        python3 - "$W/lgsec.img" "$W/lgsec-esp.img" <<'PYEOF'
import struct, sys
d = open(sys.argv[1], "rb")
d.seek(1024); e = d.read(128)
first, last = struct.unpack_from("<QQ", e, 32)
d.seek(first * 512); open(sys.argv[2], "wb").write(d.read((last - first + 1) * 512))
PYEOF
        out=$(fsck.fat -n -V "$W/lgsec-esp.img" 2>&1); frc=$?
        if [ $frc = 0 ] && ! grep -qiE "differ|wrong|invalid|lost|bad|orphan|free cluster summary" <<<"$out"; then echo "PASS fsck.fat -n: the disk is clean after both boots"
        else echo "FAIL fsck.fat:"; echo "$out" | sed 's/^/     /' | head -12; rc=1; fi
        if mdir -i "$W/lgsec-esp.img" ::/Users/alice 2>/dev/null | grep -q NTUSER; then echo "PASS C:\\Users\\alice\\NTUSER.DAT is on the disk (mtools)"; else echo "FAIL no NTUSER.DAT in C:\\Users\\alice"; rc=1; fi
        rm -f "$W/lgsec-esp.img"
    fi
fi
if [ -z "$only" ] || [ "$only" = gui ]; then
    mkimg logon "$here/STARTUP-LOGON1.TXT"
    echo "== logon: the desktop, boot 1 (no accounts)"
    cp "$OVMF_VARS" "$W/vars.fd"
    python3 "$here/logon-test.py" --phase 1 --img "$W/logon.img" --code "$OVMF_CODE" --vars "$W/vars.fd" --log "$W/serial-logon1.log" --out "$W" --gui "$core/tests/gui/gui-test.py" || rc=1
    startup "$W/logon.img" "$here/STARTUP-LOGON2.TXT"
    echo "== logon: the desktop, boot 2 of the same disk (two accounts)"
    cp "$OVMF_VARS" "$W/vars.fd"
    python3 "$here/logon-test.py" --phase 2 --img "$W/logon.img" --code "$OVMF_CODE" --vars "$W/vars.fd" --log "$W/serial-logon2.log" --out "$W" --gui "$core/tests/gui/gui-test.py" || rc=1
    startup "$W/logon.img" "$here/STARTUP-LOGON3.TXT"
    echo "== logon: boot 3 of the same disk (secure_console: the text console asks for an administrator)"
    cp "$OVMF_VARS" "$W/vars.fd"
    python3 "$here/logon-test.py" --phase 3 --img "$W/logon.img" --code "$OVMF_CODE" --vars "$W/vars.fd" --log "$W/serial-logon3.log" --out "$W" --gui "$core/tests/gui/gui-test.py" || rc=1
fi
pkill -f "qemu-system-x86_64.*$W/" 2>/dev/null
[ $rc = 0 ] && echo "== logon: all passed" || echo "== logon: FAILED (logs and screenshots in $W)"
exit $rc
