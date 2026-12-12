#!/bin/sh
# Check that the fast portals-run starts apps exactly like the Python one.
#
#   sh rust/launch/compare.sh [FAST [PYTHON...]]
#
# Defaults: /usr/bin/portals-run (fast) against /usr/bin/portals run (Python).
# A stand-in "wine" prints what it was started with, so nothing real runs.
set -eu
fast=${1:-/usr/bin/portals-run}
[ $# -gt 0 ] && shift
[ $# -gt 0 ] || set -- /usr/bin/portals run

t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
bin=$t/rt/wine-test-1/bin
mkdir -p "$bin" "$t/caps/demo"
cat > "$bin/wine" <<'W'
#!/bin/sh
echo "prog=$(basename "$0")"
for a in "$@"; do echo "arg=$a"; done
echo "WINEPREFIX=$WINEPREFIX"
echo "WINEDEBUG=$WINEDEBUG"
echo "WINEDLLOVERRIDES=$WINEDLLOVERRIDES"
echo "PATH1=${PATH%%:*}"
W
cp "$bin/wine" "$bin/wineserver"
chmod 755 "$bin/wine" "$bin/wineserver"
printf '{\n  "name": "demo",\n  "bundle": "wine-test-1",\n  "graphics": "dxvk"\n}\n' > "$t/caps/demo/capsule.json"
export PORTALS_RUNTIMES="$t/rt" PORTALS_CAPSULES="$t/caps"

fail=0
check() {
	a=$("$fast" "$@" 2>&1) || true
	b=$(command "$py0" "$@" 2>&1) || true
	if [ "$a" = "$b" ]; then
		printf 'same: %s\n' "$*"
	else
		printf 'DIFFERENT: %s\n' "$*"
		printf -- '--- fast:\n%s\n' "$a"
		printf -- '--- python:\n%s\n' "$b"
		fail=1
	fi
}
# The Python side as one command name for check(): a small wrapper.
py0=$t/python-run
{ echo '#!/bin/sh'; printf 'exec'; for w in "$@"; do printf ' %s' "$w"; done; echo ' "$@"'; } > "$py0"
chmod 755 "$py0"

check --capsule demo -- 'C:\Program Files\App\app.exe' /tmp plain
check --capsule=demo winecfg
check --capsule demo wineserver -k
WINEDEBUG=+loaddll WINEDLLOVERRIDES=foo=n check --capsule demo app.exe
# Not the fast path: the Python version answers.
check --capsule demo --path
check --capsule nosuch app.exe
[ "$fail" = 0 ] && echo "fast portals-run matches the Python one"
exit "$fail"
