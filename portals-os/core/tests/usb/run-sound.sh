#!/usr/bin/env bash
# run-sound.sh [OUT_DIR [MODE...]] - USB sound in QEMU (sound-test.py) on one kind of host controller per run: xhci
# (default), ehci-uhci, uhci, ohci. Work files: $W/sound-MODE (default /tmp/usb-test).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
O=$(cd "${1:-$core/out}" && pwd)
shift || true
MODES=("$@"); [ ${#MODES[@]} -gt 0 ] || MODES=(xhci)
WBASE=${W:-/tmp/usb-test}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
CC=${CC:-x86_64-w64-mingw32-gcc}
if ! qemu-system-x86_64 -device help 2>/dev/null | grep -q '"usb-redir"'; then echo "SKIP usb sound: this QEMU has no usb-redir (Ubuntu: qemu-system-modules-spice or qemu-system-x86 with usbredir)"; exit 0; fi
[ -f "$O/BOOTX64.EFI" ] || { echo "FAIL usb sound: $O/BOOTX64.EFI not found (run ./build.sh)"; exit 1; }
rc=0
for mode in "${MODES[@]}"; do
    W=$WBASE/sound-$mode
    rm -rf "$W"; mkdir -p "$W/out"
    "$CC" -O2 -s -Wall -o "$W/usbsnd.exe" "$here/apps/usbsnd.c" -lwinmm -lole32 -luuid || { echo "FAIL usb sound: usbsnd.exe does not build"; exit 1; }
    truncate -s 32M "$W/esp.img"
    mformat -i "$W/esp.img" -T 65536 -h 64 -s 32 -v PORTALS ::
    mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
    mcopy -i "$W/esp.img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
    mcopy -i "$W/esp.img" "$W/usbsnd.exe" ::/PORTALS/APPS/
    if [ -f "$O/apps/settings.exe" ]; then mcopy -i "$W/esp.img" "$O/apps/settings.exe" ::/PORTALS/APPS/; fi
    if ls "$O"/fonts/*.ttf >/dev/null 2>&1; then mmd -i "$W/esp.img" ::/PORTALS/FONTS; mcopy -i "$W/esp.img" "$O"/fonts/* ::/PORTALS/FONTS/; fi
    printf 'usb\r\nusbsnd 900\r\n' > "$W/startup.txt"
    mcopy -i "$W/esp.img" "$W/startup.txt" ::/PORTALS/STARTUP.TXT
    python3 "$core/tools/mkgpt.py" "$W/boot.img" "$W/esp.img" >/dev/null
    rm -f "$W/esp.img"
    cp "$OVMF_VARS" "$W/vars.fd"
    echo "== USB sound ($mode)"
    timeout --kill-after=10 900 python3 "$here/sound-test.py" --img "$W/boot.img" --code "$OVMF_CODE" --vars "$W/vars.fd" --out "$W/out" --mode "$mode" --settings "$O/apps/settings.exe" --timeout "${TIMEOUT:-600}" --extra "${QEMU_EXTRA:-}" || rc=1
done
exit $rc
