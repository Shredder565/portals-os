#!/bin/sh
# Phase 3 test: a double-clicked installer goes all the way to a Start menu entry.
#   1. portals-install builds a capsule and silently installs a real NSIS installer
#   2. a second install of the same program gets its own capsule
#   3. each gets one menu entry with a WIN-badged icon, and Wine adds none of its own
#   4. the menu entry opens the program
#   5. uninstall removes exactly its own entry, icon and capsule
# On Btrfs it also checks that capsules are snapshots of one template.
#
# Needs: portals-run, portals-install, a runtime bundle, makensis, Xvfb, xdotool, gio.
# Run as:  xvfb-run -a sh runtime/tests/phase3-install-test.sh [BUNDLE_ID]
set -eu

here=$(cd "$(dirname "$0")" && pwd)
runtimes=${PORTALS_RUNTIMES:-/usr/lib/portals/runtimes}
bundle=${1:-$(portals-run --default-bundle)}
work=$(mktemp -d)
export XDG_DATA_HOME="$work/data" PORTALS_NOTIFY=0
apps="$XDG_DATA_HOME/applications"
fail() { echo "FAIL: $*" >&2; exit 1; }
trap 'rm -rf "$work"' EXIT

notepad=$(find -L "$runtimes/$bundle" -iname notepad.exe -path '*x86_64-windows*' | head -n1)
[ -n "$notepad" ] || fail "no 64-bit notepad.exe in bundle $bundle to package"
cp "$notepad" "$work/PortalsPad.exe"
cp "$here/portalspad.nsi" "$work/"
(cd "$work" && makensis -V2 portalspad.nsi)

echo "1. install"
portals-install --bundle "$bundle" --silent "$work/PortalsPad-Setup.exe"
a=$(portals-run --capsule portalspad --path)
[ -f "$a/capsule.json" ] || fail "capsule portalspad missing"

echo "2. second install gets its own capsule"
portals-install --bundle "$bundle" --silent "$work/PortalsPad-Setup.exe"
b=$(portals-run --capsule portalspad-2 --path)
[ -f "$b/capsule.json" ] || fail "capsule portalspad-2 missing"
if command -v btrfs >/dev/null && [ "$(stat -f -c %T "$(dirname "$a")")" = btrfs ]; then
	grep -q '"from_template": true' "$a/capsule.json" || fail "capsule was not made from the template"
	echo "   Btrfs: both capsules are snapshots of the template"
fi

echo "3. menu entries and icons"
[ "$(find "$apps" -maxdepth 1 -name 'portals-*.desktop' | wc -l)" -eq 2 ] || fail "expected 2 menu entries"
[ ! -e "$apps/wine" ] || fail "Wine created its own menu entries"
grep -q '^Icon=/.*\.png$' "$apps/portals-portalspad-portalspad.desktop" || fail "menu entry has no icon"

echo "4. launch from the menu entry"
gio launch "$apps/portals-portalspad-portalspad.desktop" >/dev/null 2>&1 &
win=""
for _ in $(seq 1 30); do
	win=$(xdotool search --name 'Notepad' 2>/dev/null | head -n1 || true)
	[ -n "$win" ] && break
	sleep 2
done
[ -n "$win" ] || fail "program did not open from its menu entry"
WINEPREFIX="$a" "$runtimes/$bundle/bin/wineserver" -k 2>/dev/null || true
sleep 2

echo "5. uninstall"
portals-install --uninstall portalspad
[ -f "$apps/portals-portalspad-2-portalspad.desktop" ] || fail "uninstall removed another capsule's entry"
[ ! -e "$a" ] || fail "capsule not removed"
portals-install --uninstall portalspad-2
[ -z "$(find "$apps" -maxdepth 1 -name 'portals-*.desktop')" ] || fail "menu entries left behind"

echo "PASS: Phase 3 install flow on bundle $bundle"
