#!/usr/bin/env bash
# run.sh [OUT_DIR] - users/security, services and out-of-process COM tests of
# Portals Core in QEMU, with the kernel build.sh made (OUT_DIR, default out/).
#   1. host unit tests of src/secutil.c (run-host.sh);
#   2. a disk booted twice (no snapshot): sectest (tokens, accounts, ACLs on
#      files / registry keys / events, a standard user denied and then let in,
#      impersonation), svctest + svcdemo (services: create, start with a
#      dependency, controls, failure restart, sc.exe; boot 2: auto-start in
#      dependency order, LocalService, accounts and ACLs still there);
#   3. a disk with the COM tests (comlocal.exe + comlsrv.exe: LocalServer32,
#      IDispatch across processes, callbacks, server exit; STA marshaling);
#   4. the User Account Control prompt on the desktop (uac-test.py, screenshots);
#   5. logon and the hardened access checks (tests/logon/run.sh, work files in $W/logon): the
#      sign-in / lock / Ctrl+Alt+Del screens answered over the PS/2 keyboard and mouse (a wrong
#      password and its growing delay, lock and unlock, sign out, a second user with their own
#      profile, HKCU and Desktop that survive a restart, a program that cannot read the logon
#      screen, type into it or use the clipboard meanwhile), the text console behind the accounts
#      (secure_console), and as standard users: folder listing, sections, execute access,
#      lpSecurityAttributes, port names, COM launch / access permissions, privileges, UIPI.
# Work files and logs: $W (default /tmp/sec-test). SEC_ONLY=sec|com|uac|logon runs one part.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
O=$(cd "${1:-$core/out}" && pwd)
W=${W:-/tmp/sec-test}
CC=${CC:-x86_64-w64-mingw32-gcc}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
only=${SEC_ONLY:-}
rc=0
for t in mformat mcopy qemu-system-x86_64 "$CC" python3; do
    command -v $t >/dev/null || { echo "SKIP security tests: missing $t"; exit 0; }
done
[ -f "$O/BOOTX64.EFI" ] && [ -f "$O/apps/services.exe" ] || { echo "FAIL security: $O/BOOTX64.EFI or services.exe not found (run ./build.sh)"; exit 1; }
"$here/run-host.sh" || rc=1
rm -rf "$W"; mkdir -p "$W/apps"
echo "== security: test programs in $W"
b() { local out=$1; shift; "$CC" -O2 -s -Wall -o "$W/apps/$out" "$@" || { echo "FAIL security: building $out"; exit 1; }; }
b sectest.exe "$here/sectest.c" -ladvapi32 -lnetapi32 -lshell32
b svcdemo.exe -municode "$here/svcdemo.c" -ladvapi32
b svctest.exe "$here/svctest.c" -ladvapi32
b elevated.exe "$here/elevated.c" -ladvapi32
${WINDRES:-x86_64-w64-mingw32-windres} -I "$here" "$here/needadmin.rc" -O coff -o "$W/needadmin.res.o" || { echo "FAIL security: windres"; exit 1; }
b needadmin.exe "$here/elevated.c" "$W/needadmin.res.o" -ladvapi32
b uacdemo.exe "$here/uacdemo.c" -lshell32 -ladvapi32
b comlsrv.exe "$here/comlsrv.c" -lole32 -loleaut32 -luuid -ladvapi32
b comlocal.exe "$here/comlocal.c" -lole32 -loleaut32 -luuid -ladvapi32
for f in "$W"/apps/*; do echo "   $(basename "$f"): $(stat -c %s "$f") bytes"; done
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
boot() {    # boot IMAGE LOG
    cp "$OVMF_VARS" "$W/vars.fd"
    local start=$(date +%s)
    timeout --kill-after=10 ${SEC_TIMEOUT:-900} qemu-system-x86_64 -machine q35 -m 512M -smp 2 $( [ -w /dev/kvm ] && echo -enable-kvm -cpu host ) \
        -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" -drive if=pflash,format=raw,file="$W/vars.fd" \
        -drive format=raw,file="$1" -serial file:"$2" -display none -net none -no-reboot ${QEMU_EXTRA:-} >"$W/qemu.out" 2>&1
    echo "   QEMU ran $(( $(date +%s) - start ))s"
    tr -d '\r' < "$2" > "$2.clean"
}
lc() { if grep -qF -- "$2" "$1.clean"; then echo "PASS $3"; else echo "FAIL $3 (no \"$2\")"; rc=1; fi; }
nc() { if grep -qF -- "$2" "$1.clean"; then echo "FAIL $3 (found \"$2\")"; rc=1; else echo "PASS $3"; fi; }
order() {   # order LOG FIRST SECOND DESCRIPTION
    local a b
    a=$(grep -nF -- "$2" "$1.clean" | head -1 | cut -d: -f1); b=$(grep -nF -- "$3" "$1.clean" | head -1 | cut -d: -f1)
    if [ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ]; then echo "PASS $4"; else echo "FAIL $4 (lines ${a:-none} / ${b:-none})"; rc=1; fi
}

if [ -z "$only" ] || [ "$only" = sec ]; then
    mkimg sec "$here/STARTUP-SEC.TXT"
    for n in 1 2; do echo "== security + services: boot $n of the same disk"; boot "$W/sec.img" "$W/serial-sec$n.log"; done
    L1="$W/serial-sec1.log"; L2="$W/serial-sec2.log"
    grep -h "^check .* FAILED" "$L1.clean" "$L2.clean" | sed 's/^/   /'
    lc $L1 "[security] logon: PORTALS\\User (administrator); the shell is elevated" "boot: logon session, the shell's elevated token"
    lc $L1 "[debug] [scm] service control manager ready (0 auto-start service(s))" "boot: services.exe (the service control manager) started"
    lc $L1 "integrity: High (S-1-16-12288), elevated (full token)" "shell: whoami"
    lc $L1 "RESULT sectest user1 OK" "a standard user (LogonUser + CreateProcessAsUser): protected file, registry key, event, process, SAM all denied"
    lc $L1 "RESULT sectest user2 OK" "the same user after the ACL changes: allowed"
    lc $L1 "RESULT sectest OK phase=1" "sectest: tokens, privileges, SIDs, SDDL, ACLs, accounts, impersonation ($(grep -o 'RESULT sectest OK phase=1 checks=[0-9]*' "$L1.clean" | grep -o '[0-9]*$') checks)"
    lc $L1 "RESULT sectest limited OK" "the filtered administrator token (runas /limited): deny-only Administrators, HKLM closed, ERROR_ELEVATION_REQUIRED"
    lc $L1 "RESULT svctest OK phase=1" "svctest: create/start/pause/continue/stop/delete, dependency, failure restart ($(grep -o 'RESULT svctest OK phase=1 checks=[0-9]*' "$L1.clean" | grep -o '[0-9]*$') checks)"
    order $L1 "[scm] starting demo1 " "[scm] starting demo2 " "StartService(demo2) starts its dependency demo1 first"
    lc $L1 "[svcdemo] demo2: running as SYSTEM (integrity 0x4000)" "a service runs as LocalSystem at System integrity, with its start arguments"
    lc $L1 "[scm] service crashy terminated unexpectedly" "failure: the service control manager notices a service that died"
    lc $L1 "[scm] restarting crashy after a failure" "failure: FailureActions restart"
    lc $L1 "RESULT svctest denied OK" "a standard user may ask the service control manager but not create, start, stop or delete"
    lc $L1 "[SC] CreateService SUCCESS" "sc create"
    lc $L1 "        STATE              : 4  RUNNING" "sc start / sc query: STATE 4 RUNNING"
    lc $L1 "        BINARY_PATH_NAME   : C:\\PORTALS\\APPS\\svcdemo.exe" "sc qc"
    lc $L1 "        STATE              : 1  STOPPED" "sc stop"
    lc $L1 "[SC] DeleteService SUCCESS" "sc delete"
    lc $L1 "Service Control Manager" "eventlog: the service control manager's entries in C:\\PORTALS\\LOGS\\events.log"
    lc $L1 "the demo service started" "eventlog: ReportEvent from a service"
    lc $L1 "standard user  set       alice" "shell: users"
    lc $L1 "[portals] ACPI power off" "boot 1: shutdown"
    lc $L2 "[debug] [scm] service control manager ready (3 auto-start service(s))" "boot 2: three auto-start services"
    order $L2 "[scm] starting autoA " "[scm] starting autoB " "boot 2: auto-start in dependency order (autoA before autoB)"
    order $L2 "[scm] starting autoB " "[scm] starting autoLS " "boot 2: ... and autoLS after autoB"
    lc $L2 "[svcdemo] autoLS: running as LOCAL SERVICE" "boot 2: a service with ObjectName NT AUTHORITY\\LocalService"
    lc $L2 "RESULT sectest OK phase=2" "boot 2: accounts (password hashes in the SAM hive) and file/registry ACLs survived the restart"
    lc $L2 "RESULT svctest denied OK" "boot 2: standard user against running services"
    lc $L2 "RESULT svctest OK phase=2" "boot 2: auto-started services running; demand/disabled ones not; stop + delete"
    nc $L2 "crashed" "boot 2: no crash"
    nc $L1 "crashed" "boot 1: no crash"
fi
if [ -z "$only" ] || [ "$only" = com ]; then
    mkimg com "$here/STARTUP-COMLOCAL.TXT"
    echo "== out-of-process COM"; boot "$W/com.img" "$W/serial-com.log"
    L="$W/serial-com.log"
    grep "^check .* FAILED" "$L.clean" | sed 's/^/   /'
    lc $L "comlsrv: registered" "comlsrv /RegServer writes HKCR\\CLSID\\{...}\\LocalServer32"
    lc $L "[com] {7A1B2C3D-4E5F-4A6B-8C7D-9E0F1A2B3C4D}: starting the local server" "CoCreateInstance(CLSCTX_LOCAL_SERVER) starts the server program"
    lc $L "RESULT comlocal OK" "comlocal: IDispatch across processes: numbers, strings, booleans, doubles, callbacks, object arguments ($(grep -o 'RESULT comlocal OK checks=[0-9]*' "$L.clean" | grep -o '[0-9]*$') checks)"
    lc $L "comlsrv: last object released, leaving" "the server ends when the last reference is released"
    lc $L "[portals] comlsrv.exe exited with code 0 " "... with exit code 0"
    lc $L "RESULT comlocal sta OK" "STA: an interface marshaled to another thread calls back into the apartment's thread"
    lc $L "RESULT comlocal kill OK" "a client that dies: the server drops its references and ends"
    nc $L "crashed" "COM run: no crash"
    lc $L "[portals] ACPI power off" "COM run: shutdown"
fi
if [ -z "$only" ] || [ "$only" = uac ]; then
    mkimg uac "$here/STARTUP-UAC.TXT"
    echo "== User Account Control: the consent prompt on the desktop"
    cp "$OVMF_VARS" "$W/vars.fd"
    python3 "$here/uac-test.py" --img "$W/uac.img" --code "$OVMF_CODE" --vars "$W/vars.fd" --log "$W/serial-uac.log" --out "$W" --gui "$core/tests/gui/gui-test.py" || rc=1
fi
if [ -z "$only" ] || [ "$only" = logon ]; then
    W="$W/logon" "$core/tests/logon/run.sh" "$O" || rc=1
fi
pkill -f "qemu-system-x86_64.*$W/" 2>/dev/null
[ $rc = 0 ] && echo "== security, services, COM, logon: all passed" || echo "== security, services, COM, logon: FAILED (logs in $W)"
exit $rc
