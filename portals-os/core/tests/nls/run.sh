#!/usr/bin/env bash
# run.sh [OUT_DIR] - time and keyboards of Portals Core: the SNTP client's parser on the host (ASan, UBSan, 3 million
# packets), then in QEMU the keyboard layouts on the first-start and sign-in screens and in a window, SNTP against a server
# with hostile replies, the board's clock in local time (nls-test.py). Locales, code pages, time zones and the layouts
# themselves: tests/compat/{locales,tzone,keys}.c in ./test.sh. Work files: $W (default /tmp/nls-test).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd); core=$(cd "$here/../.." && pwd); O=$(cd "${1:-$core/out}" && pwd); W=${W:-/tmp/nls-test}
CC=${CC:-x86_64-w64-mingw32-gcc}; OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}; OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
for t in mformat mcopy qemu-system-x86_64 gcc "$CC" python3; do command -v $t >/dev/null || { echo "SKIP nls tests: missing $t"; exit 0; }; done
[ -f "$O/BOOTX64.EFI" ] || { echo "FAIL nls: run ./build.sh"; exit 1; }
rm -rf "$W"; mkdir -p "$W"; rc=0
gcc -g -O1 -fsanitize=address,undefined -fno-sanitize-recover -Wall -Wextra -o "$W/sntpfuzz" "$here/sntpfuzz.c" && "$W/sntpfuzz" || { echo "FAIL sntp parser"; rc=1; }
"$CC" -O2 -s -o "$W/kbdtest.exe" "$here/kbdtest.c" -luser32 -lgdi32 -ladvapi32 || { echo "FAIL nls: building kbdtest.exe"; exit 1; }
port=$(python3 -c 'import socket; s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
printf 'clock rtc local\nclock zone W. Europe Standard Time\nclock server 10.0.2.2:%s\nusers reset\nreg add "HKLM\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon" /v Shell /t REG_SZ /d "kbdtest"\ndesktop\n' "$port" > "$W/s1"
printf 'kbdtest time\nclock zone Eastern Standard Time\nkbdtest time\nshutdown\n' > "$W/s2"
truncate -s 32M "$W/esp.img"; mformat -i "$W/esp.img" -T 65536 -h 64 -s 32 -v PORTALS ::
mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
mcopy -i "$W/esp.img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI; mcopy -i "$W/esp.img" "$W/kbdtest.exe" ::/PORTALS/APPS/; mcopy -i "$W/esp.img" "$W/s1" ::/PORTALS/STARTUP.TXT
python3 "$core/tools/mkgpt.py" "$W/disk.img" "$W/esp.img" >/dev/null; rm -f "$W/esp.img"
for p in 1 2; do
    cp "$OVMF_VARS" "$W/vars.fd"
    [ $p = 2 ] && mcopy -o -i "$W/disk.img@@1M" "$W/s2" ::/PORTALS/STARTUP.TXT
    echo "== nls: boot $p"
    python3 "$here/nls-test.py" --phase $p --port "$port" --img "$W/disk.img" --code "$OVMF_CODE" --vars "$W/vars.fd" --log "$W/serial-$p.log" --out "$W" --gui "$core/tests/gui/gui-test.py" || rc=1
done
[ $rc = 0 ] && echo "== nls: all passed" || echo "== nls: FAILED (logs and screenshots in $W)"
exit $rc
