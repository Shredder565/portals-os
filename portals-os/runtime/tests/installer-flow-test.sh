#!/bin/sh
# Offline Phase 2 test: a real NSIS installer goes through the whole flow.
#   1. create a capsule on the given bundle
#   2. silent-install a 64-bit NSIS installer (built here from the bundle's own notepad.exe)
#   3. check the files and the Start Menu shortcut the installer made
#   4. create the menu entry, launch it the way the desktop does with a file,
#      type into the app and save
#   5. a failed capsule setup leaves nothing behind
#
# Needs: portals-run, a runtime bundle, makensis (nsis), Xvfb, xdotool, gio (libglib2.0-bin).
# Run as:  xvfb-run -a sh runtime/tests/installer-flow-test.sh [BUNDLE_ID]
set -eu

here=$(cd "$(dirname "$0")" && pwd)
runtimes=${PORTALS_RUNTIMES:-/usr/lib/portals/runtimes}
bundle=${1:-$(find "$runtimes" -mindepth 1 -maxdepth 1 -type d -printf '%f\n' | sort | tail -n1)}
capsule=installer-flow-$$
work=$(mktemp -d)
wineserver="$runtimes/$bundle/bin/wineserver"
fail() { echo "FAIL: $*" >&2; exit 1; }
cleanup() {
	[ -n "${prefix:-}" ] && WINEPREFIX="$prefix" "$wineserver" -k 2>/dev/null
	[ -n "${prefix:-}" ] && WINEPREFIX="$prefix" "$wineserver" -w 2>/dev/null
	[ -n "${prefix:-}" ] && rm -rf "$prefix"
	rm -rf "$work"
}
trap cleanup EXIT

echo "1. capsule on bundle $bundle"
portals-run --capsule "$capsule" --init --bundle "$bundle"
prefix=$(portals-run --capsule "$capsule" --path)
[ -d "$prefix/drive_c" ] || fail "capsule prefix not found"

echo "2. build and silently install a 64-bit NSIS installer"
notepad=$(find "$runtimes/$bundle" "$prefix/drive_c/windows/system32" -iname notepad.exe 2>/dev/null | head -n1)
[ -n "$notepad" ] || fail "no notepad.exe to package"
cp "$notepad" "$work/PortalsPad.exe"
cp "$here/portalspad.nsi" "$work/"
(cd "$work" && makensis -V2 portalspad.nsi)
portals-run --capsule "$capsule" -- "$work/PortalsPad-Setup.exe" /S
WINEPREFIX="$prefix" "$wineserver" -w 2>/dev/null || true

echo "3. installed files and shortcut"
[ -f "$prefix/drive_c/Program Files/PortalsPad/PortalsPad.exe" ] || fail "app not installed"
[ -f "$prefix/drive_c/Program Files/PortalsPad/Uninstall.exe" ] || fail "uninstaller missing"
lnk=$(find "$prefix/drive_c" -iname 'PortalsPad.lnk' | head -n1)
[ -n "$lnk" ] || fail "Start Menu shortcut missing"
echo "   shortcut: ${lnk#"$prefix"/}"

echo "4. menu entry, launch with a file, edit, save"
entry=$(portals-run --capsule "$capsule" --desktop-entry "PortalsPad" --exe 'C:\Program Files\PortalsPad\PortalsPad.exe')
printf 'hello\n' > "$work/letter.txt"
gio launch "$entry" "$work/letter.txt" >/dev/null 2>&1 &
win=""
for _ in $(seq 1 30); do
	win=$(xdotool search --name 'letter\.txt' 2>/dev/null | head -n1 || true)
	[ -n "$win" ] && break
	sleep 2
done
[ -n "$win" ] || fail "app window did not appear"
xdotool type --window "$win" "portals"
xdotool key --window "$win" ctrl+s
sleep 3
grep -q portals "$work/letter.txt" || fail "edit was not saved"
rm -f "$entry"

echo "5. rollback of a failed setup"
broken="$work/runtimes/broken/bin"
mkdir -p "$broken"
printf '#!/bin/sh\nexit 1\n' > "$broken/wine"
cp "$wineserver" "$broken/wineserver"
chmod +x "$broken/wine"
if PORTALS_RUNTIMES="$work/runtimes" portals-run --capsule "broken-$$" --init --bundle broken >/dev/null 2>&1; then
	fail "setup on a broken bundle should fail"
fi
if [ -e "$(portals-run --capsule "broken-$$" --path)" ]; then
	fail "half-made capsule left behind"
fi

echo "PASS: installer flow on bundle $bundle"
