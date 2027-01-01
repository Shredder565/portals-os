#!/usr/bin/env bash
# run-mice.sh [OUT_DIR] - wireless mouse receivers in QEMU (mouse-test.py, mice.py) and sleeping devices (sleepers.py). Work files: $W (default /tmp/usb-test/mice)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
O=$(cd "${1:-$core/out}" && pwd)
W=${W:-/tmp/usb-test}/mice
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
if ! qemu-system-x86_64 -device help 2>/dev/null | grep -q '"usb-redir"'; then echo "SKIP mice: this QEMU has no usb-redir"; exit 0; fi
[ -f "$O/BOOTX64.EFI" ] || { echo "FAIL mice: $O/BOOTX64.EFI not found (run ./build.sh)"; exit 1; }
rm -rf "$W"; mkdir -p "$W/out"
"${CC:-x86_64-w64-mingw32-gcc}" -O2 -s -Wall -o "$W/mousetest.exe" "$here/apps/mousetest.c" || { echo "FAIL mice: mousetest.exe does not build"; exit 1; }
truncate -s 32M "$W/esp.img"
mformat -i "$W/esp.img" -T 65536 -h 64 -s 32 -v PORTALS ::
mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
mcopy -i "$W/esp.img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$W/esp.img" "$W/mousetest.exe" ::/PORTALS/APPS/
printf 'mousetest 900\r\n' > "$W/startup.txt"
mcopy -i "$W/esp.img" "$W/startup.txt" ::/PORTALS/STARTUP.TXT
python3 "$core/tools/mkgpt.py" "$W/boot.img" "$W/esp.img" >/dev/null
rm -f "$W/esp.img"
cp "$OVMF_VARS" "$W/vars.fd"
echo "== wireless mice (xhci)"
timeout --kill-after=10 600 python3 "$here/mouse-test.py" --img "$W/boot.img" --code "$OVMF_CODE" --vars "$W/vars.fd" --out "$W/out" --timeout "${TIMEOUT:-300}"
rc=$?
echo "== sleeping devices"
cp "$OVMF_VARS" "$W/vars.fd"
timeout --kill-after=10 900 python3 "$here/sleepers.py" --img "$W/boot.img" --code "$OVMF_CODE" --vars "$W/vars.fd" --out "$W/out" --timeout "${TIMEOUT:-300}" || rc=1
exit $rc
