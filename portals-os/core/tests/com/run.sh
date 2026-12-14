#!/usr/bin/env bash
# run.sh [OUT_DIR] - COM, OLE Automation and shell32 tests of Portals Core
# (win32/ole32, win32/shell32) in QEMU, with the kernel build.sh made:
#   regsvr32 registers comsrv.dll (an in-process server built here with
#   mingw-w64, DllRegisterServer writes HKCR\CLSID\{...}\InprocServer32);
#   comtest.exe creates its object with CoCreateInstance and calls it with
#   BSTR / VARIANT / SAFEARRAY arguments, plus apartments, GUIDs, IMalloc,
#   CoRegisterClassObject, BSTR/VARIANT/SAFEARRAY functions;
#   shtest.exe: SHGetKnownFolderPath(FOLDERID_Documents) and friends,
#   CommandLineToArgvW, SHCreateDirectoryExW, SHFileOperationW, and
#   ShellExecuteEx of a .txt that opens tnote.exe (a small notepad) through
#   the file type in HKEY_CLASSES_ROOT; regsvr32 /u, then the class is gone.
# Work files and the serial log: $W (default /tmp/com-test).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
O=$(cd "${1:-$core/out}" && pwd)
W=${W:-/tmp/com-test}
CC=${CC:-x86_64-w64-mingw32-gcc}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
rc=0
for t in mformat mcopy qemu-system-x86_64 "$CC" python3; do
    command -v $t >/dev/null || { echo "SKIP COM tests: missing $t"; exit 0; }
done
[ -f "$O/BOOTX64.EFI" ] && [ -f "$O/apps/regsvr32.exe" ] || { echo "FAIL COM: $O/BOOTX64.EFI or regsvr32.exe not found (run ./build.sh)"; exit 1; }
rm -rf "$W"; mkdir -p "$W/apps"
echo "== COM: test programs and boot image in $W"
"$CC" -O2 -s -shared -Wall -o "$W/apps/comsrv.dll" "$here/comsrv.c" -loleaut32 -luuid -ladvapi32 || { echo "FAIL COM: comsrv.dll"; exit 1; }
"$CC" -O2 -s -Wall -o "$W/apps/comtest.exe" "$here/comtest.c" -lole32 -loleaut32 -luuid -lshell32 || { echo "FAIL COM: comtest.exe"; exit 1; }
"$CC" -O2 -s -Wall -o "$W/apps/shtest.exe" "$here/shtest.c" -lole32 -luuid -lshell32 -ladvapi32 || { echo "FAIL COM: shtest.exe"; exit 1; }
"$CC" -O2 -s -Wall -mwindows -o "$W/apps/tnote.exe" "$here/tnote.c" -lshell32 || { echo "FAIL COM: tnote.exe"; exit 1; }
for f in "$W"/apps/*; do echo "   $(basename "$f"): $(stat -c %s "$f") bytes"; done
rm -f "$W/esp.img"; truncate -s 32M "$W/esp.img"
mformat -i "$W/esp.img" -T 65536 -h 64 -s 32 -v PORTALS ::
mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
mcopy -i "$W/esp.img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$W/esp.img" "$W"/apps/* "$O/apps/regsvr32.exe" "$O/apps/hello.exe" ::/PORTALS/APPS/
mcopy -i "$W/esp.img" "$here/STARTUP-COM.TXT" ::/PORTALS/STARTUP.TXT
python3 "$core/tools/mkgpt.py" "$W/com.img" "$W/esp.img" >/dev/null
rm -f "$W/esp.img"
cp "$OVMF_VARS" "$W/vars.fd"
echo "== COM: booting (QEMU, serial log $W/serial.log)"
start=$(date +%s)
timeout --kill-after=10 ${COM_TIMEOUT:-600} qemu-system-x86_64 -machine q35 -m 512M $( [ -w /dev/kvm ] && echo -enable-kvm -cpu host ) \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" -drive if=pflash,format=raw,file="$W/vars.fd" \
    -drive format=raw,file="$W/com.img" -serial file:"$W/serial.log" -display none -net none -no-reboot ${QEMU_EXTRA:-} >"$W/qemu.out" 2>&1
echo "   QEMU ran $(( $(date +%s) - start ))s"
tr -d '\r' < "$W/serial.log" > "$W/clean.log"
lc() { if grep -qF -- "$1" "$W/clean.log"; then echo "PASS $2"; else echo "FAIL $2 (no \"$1\")"; rc=1; fi; }
lc "comsrv: registered {6E1A5B0C-2D4F-4E8A-9C3B-5F7D1A2B3C4D}" "regsvr32: DllRegisterServer of comsrv.dll writes HKCR\\CLSID"
lc "regsvr32: DllRegisterServer in C:\\PORTALS\\APPS\\comsrv.dll succeeded." "regsvr32 shell command"
lc "[com] {6E1A5B0C-2D4F-4E8A-9C3B-5F7D1A2B3C4D}: InprocServer32 C:\\PORTALS\\APPS\\comsrv.dll (ThreadingModel Apartment), DllGetClassObject 0x00000000" "[com] class found through HKCR\\CLSID\\{...}\\InprocServer32"
grep "^check " "$W/clean.log" | grep -v " ok" | sed 's/^/   /'
lc "RESULT comtest OK" "comtest: ole32 + oleaut32 ($(grep -o 'RESULT comtest OK checks=[0-9]*' "$W/clean.log" | grep -o '[0-9]*$') checks: CoCreateInstance, BSTR, VARIANT, SAFEARRAY...)"
lc "[portals] comtest.exe exited with code 0 " "comtest exit code"
lc "RESULT tnote OK edit=[Opened by ShellExecute]" "ShellExecuteEx of a .txt starts tnote.exe with the file (HKCR file type)"
lc "RESULT shtest OK" "shtest: known folders, CommandLineToArgvW, SHFileOperation, ShellExecute ($(grep -o 'RESULT shtest OK checks=[0-9]*' "$W/clean.log" | grep -o '[0-9]*$') checks)"
lc "check SHGetKnownFolderPath(FOLDERID_Documents) ok C:\\Users\\User\\Documents" "SHGetKnownFolderPath(FOLDERID_Documents) = C:\\Users\\User\\Documents"
lc "comsrv: unregistered" "regsvr32 /u: DllUnregisterServer"
lc "RESULT comtest unreg OK" "after regsvr32 /u: REGDB_E_CLASSNOTREG"
lc "failed to load" "regsvr32 of a missing DLL reports the error"
lc "[portals] ACPI power off" "shutdown"
exit $rc
