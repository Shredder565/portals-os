#!/bin/sh
# Phase 2 exit test: Notepad++ installs into a capsule, launches from its Start
# menu entry, opens a file, and saves an edit to it.
#
# Needs: an installed runtime bundle, portals-run, Xvfb (xvfb-run), xdotool, gio, curl, jq.
# Run as:  xvfb-run -a sh runtime/tests/notepadpp-exit-test.sh
set -eu

capsule=${CAPSULE:-npp-exit-test}
work=$(mktemp -d)
trap 'wineserver -k 2>/dev/null || true; rm -rf "$work"' EXIT

echo "1. Fetch the latest Notepad++ x64 installer"
# In CI, GH_TOKEN avoids GitHub's low rate limit for anonymous API calls.
auth=""
[ -n "${GH_TOKEN:-}" ] && auth="Authorization: Bearer $GH_TOKEN"
url=$(curl -fsSL ${auth:+-H "$auth"} https://api.github.com/repos/notepad-plus-plus/notepad-plus-plus/releases/latest |
	jq -r '.assets[] | select(.name | test("Installer\\.x64\\.exe$")) | .browser_download_url' | head -n1)
[ -n "$url" ] || { echo "no installer found in the latest release" >&2; exit 1; }
curl -fL -o "$work/npp-installer.exe" "$url"

echo "2. Create the capsule"
portals-run --capsule "$capsule" --init

echo "3. Silent install (NSIS /S)"
portals-run --capsule "$capsule" -- "$work/npp-installer.exe" /S
exe='C:\Program Files\Notepad++\notepad++.exe'

echo "4. Start menu entry"
entry=$(portals-run --capsule "$capsule" --desktop-entry "Notepad++" --exe "$exe")
grep -q '^Exec=portals-run --capsule' "$entry"

echo "5. Launch through the desktop entry with a test file (as the desktop would), edit and save"
printf 'hello\n' > "$work/note.txt"
gio launch "$entry" "$work/note.txt" >/dev/null 2>&1 &

win=""
for _ in $(seq 1 30); do
	win=$(xdotool search --name 'note\.txt - Notepad\+\+' 2>/dev/null | head -n1 || true)
	[ -n "$win" ] && break
	sleep 2
done
[ -n "$win" ] || { echo "FAIL: Notepad++ window did not appear" >&2; exit 1; }

# No window manager under Xvfb, so send keys to the window directly.
xdotool type --window "$win" "portals"
xdotool key --window "$win" ctrl+s
sleep 3

if grep -q portals "$work/note.txt"; then
	echo "PASS: Notepad++ launched from the Start menu entry and saved the file"
else
	echo "FAIL: the edit was not saved" >&2
	exit 1
fi
