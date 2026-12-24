#!/usr/bin/env bash
# run.sh [OUT_DIR] - the Portals desktop (core/apps) on Portals Core in QEMU, with the kernel
# and programs build.sh made (OUT_DIR, default out/):
#   explorer.exe as the shell (taskbar with pinning and right-click, Start menu from the Start
#   Menu folder's .lnk files, search, tray, Alt+Tab, Win+E / Win+I / Win+R / Ctrl+Shift+Esc,
#   desktop icons) and as the file manager (navigate, breadcrumbs, new folder, rename, copy and
#   paste, the Recycle Bin with restore, Shift+Delete, properties with the security summary,
#   views and sorting, a large copy with the progress window, live refresh, drag and drop
#   between two windows, the .txt file type), notepad.exe (UTF-8 and UTF-16 with non-ASCII
#   text, find, word wrap, Save as), terminal.exe + cmd.exe (a console program, selection and
#   clipboard, scrollback), taskmgr.exe (processes, end task, per-processor graphs, services
#   started and stopped through the consent prompt), settings.exe (resolution, volume,
#   wallpaper / accent / light mode applied live, time zone and clock format, default programs,
#   add a user, the firewall), shutting down from Start; second boot of the same disk: what
#   must have been kept, and the kernel's built-in taskbar coming back when explorer.exe ends.
#   Afterwards the files the programs wrote are read back from the image with mtools.
# desktop-test.py drives it like a person (PS/2 mouse and keyboard through the QEMU monitor)
# and reads the serial log. Screenshots: $W/shots/*.png, logs: $W/serial-*.log
# (W default /tmp/desktop-test). DESKTOP_ONLY=explorer,notepad runs only those parts (one part
# alone: no second boot); QEMU_EXTRA adds QEMU options; DESKTOP_TIMEOUT (seconds, default 3600).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
O=$(cd "${1:-$core/out}" && pwd)
W=${W:-/tmp/desktop-test}
CC=${CC:-x86_64-w64-mingw32-gcc}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
for t in mformat mcopy mdir mtype qemu-system-x86_64 python3 "$CC"; do
    command -v $t >/dev/null || { echo "SKIP desktop tests: missing $t"; exit 0; }
done
for f in BOOTX64.EFI system/explorer.exe apps/settings.exe apps/taskmgr.exe apps/notepad.exe apps/terminal.exe apps/run.exe apps/cmd.exe apps/hello.exe \
         apps/services.exe apps/sc.exe apps/firewall.exe; do
    [ -f "$O/$f" ] || { echo "FAIL desktop: $O/$f not found (run ./build.sh)"; exit 1; }
done
rm -rf "$W"; mkdir -p "$W/shots"
echo "== desktop: the Portals desktop programs in QEMU ($W)"
"$CC" -O2 -s -municode -o "$W/svcdemo.exe" "$core/tests/security/svcdemo.c" -ladvapi32 || { echo "FAIL desktop: svcdemo.exe does not build"; exit 1; }
"$CC" -O2 -s -o "$W/contest.exe" "$here/contest.c" || { echo "FAIL desktop: contest.exe does not build"; exit 1; }
img="$W/esp.img"
truncate -s 64M "$img"
mformat -i "$img" -T 131072 -h 64 -s 32 -v PORTALS ::
mmd -i "$img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS ::/PORTALS/SYSTEM
mcopy -i "$img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$img" "$O"/apps/settings.exe "$O"/apps/taskmgr.exe "$O"/apps/notepad.exe "$O"/apps/terminal.exe "$O"/apps/run.exe "$O"/apps/cmd.exe \
      "$O"/apps/hello.exe "$O"/apps/args.exe "$O"/apps/services.exe "$O"/apps/sc.exe "$O"/apps/firewall.exe "$W/svcdemo.exe" "$W/contest.exe" ::/PORTALS/APPS/
mcopy -i "$img" "$O/system/explorer.exe" ::/PORTALS/SYSTEM/
if ls "$O"/system/*.dll >/dev/null 2>&1; then mcopy -i "$img" "$O"/system/*.dll ::/PORTALS/SYSTEM/; fi
# a service for Task Manager, the accounts and firewall rules in the log (the second boot shows what was kept), then the desktop
printf '# the Portals desktop (tests/desktop/run.sh)\r\nver\r\nsc create portalsdemo binPath= C:\\PORTALS\\APPS\\svcdemo.exe start= demand DisplayName= PortalsDemo\r\nusers\r\nfirewall reload\r\nfirewall\r\ndesktop\r\n' > "$W/startup.txt"
mcopy -i "$img" "$W/startup.txt" ::/PORTALS/STARTUP.TXT
# a text file with non-ASCII text (UTF-8: umlauts, a check mark, kanji) and a long line; a 6 MB file for the copy with progress
printf 'Gr\xc3\xbc\xc3\x9fe aus Portals \xe2\x9c\x93 \xe6\x97\xa5\xe6\x9c\xac\r\nsecond line\r\nthe quick brown fox jumps over the lazy dog and keeps running along a very long line that must wrap at the window edge when word wrap is on\r\n' > "$W/note.txt"
mcopy -i "$img" "$W/note.txt" ::/NOTE.TXT
python3 -c "
import random, sys
random.seed(20261222)
sys.stdout.buffer.write(random.randbytes(6000000))" > "$W/big.bin"
mcopy -i "$img" "$W/big.bin" ::/BIG.BIN
# a picture for the wallpaper: a 64x48 24-bit BMP, the left half blue, the right half red
python3 -c "
import struct, sys
w, h = 64, 48
rows = b''.join((bytes([0xA0, 0x60, 0x20]) * (w // 2) + bytes([0x30, 0x30, 0xA0]) * (w // 2)) for _ in range(h))
sys.stdout.buffer.write(b'BM' + struct.pack('<IHHI', 54 + len(rows), 0, 0, 54) + struct.pack('<IiiHHIIiiII', 40, w, h, 1, 24, 0, len(rows), 2835, 2835, 0, 0) + rows)" > "$W/wall.bmp"
mcopy -i "$img" "$W/wall.bmp" ::/WALL.BMP
if ls "$O"/fonts/*.ttf >/dev/null 2>&1; then mmd -i "$img" ::/PORTALS/FONTS; mcopy -i "$img" "$O"/fonts/* ::/PORTALS/FONTS/; fi
python3 "$core/tools/mkgpt.py" "$W/desktop.img" "$img" >/dev/null
rm -f "$img" "$W/big.bin" "$W/svcdemo.exe" "$W/contest.exe"
cp "$OVMF_VARS" "$W/vars.fd"
audio=1; nic=1
qemu-system-x86_64 -device help 2>/dev/null | grep -q '"intel-hda"' || audio=0
qemu-system-x86_64 -device help 2>/dev/null | grep -q '"e1000"' || nic=0
start=$(date +%s)
rc=0
timeout --kill-after=10 ${DESKTOP_TIMEOUT:-3600} python3 "$here/desktop-test.py" --img "$W/desktop.img" --code "$OVMF_CODE" --vars "$W/vars.fd" \
    --work "$W" --guitest "$core/tests/gui/gui-test.py" --extra "${QEMU_EXTRA:-}" --only "${DESKTOP_ONLY:-}" --audio $audio --nic $nic || rc=$?
echo "   finished in $(( $(date +%s) - start ))s; screenshots in $W/shots, serial logs $W/serial-1.log and serial-2.log"
[ $rc = 0 ] && rm -f "$W/desktop.img"
exit $rc
