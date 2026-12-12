#!/bin/sh
# Build portals-launch_<version>_amd64.deb: the fast portals-run (Rust).
#
#   sh rust/build-launch-deb.sh OUT_DIR VERSION
#
# Runs inside the Debian 13 build container of build-deb.sh (Debian's cargo).
# The package takes over /usr/bin/portals-run with dpkg-divert (the Python one
# moves to /usr/bin/portals-run.python) and hands everything except starting
# an app back to the Python version through `portals run`. Removing the
# package brings the Python portals-run back.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build-launch-deb.sh OUT_DIR VERSION}
version=${2:?usage: build-launch-deb.sh OUT_DIR VERSION}
crate=$here/launch

cd "$crate"
cargo test --locked --release
cargo build --locked --release
bin=$crate/target/release/portals-run
[ -x "$bin" ] || { echo "build-launch-deb.sh: $bin was not built" >&2; exit 1; }

glibc=2.34
if command -v objdump >/dev/null 2>&1; then
	need=$(objdump -T "$bin" | grep -o 'GLIBC_[0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -n 1)
	[ -n "$need" ] && glibc=$need
fi

root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
chmod 755 "$root"
install -D -m 755 "$bin" "$root/usr/bin/portals-run"
install -D -m 644 /dev/stdin "$root/usr/share/doc/portals-launch/copyright" <<'DOC'
Portals fast launcher (Rust). Part of the Portals project. No third-party code.
DOC

mkdir -p "$root/DEBIAN"
cat > "$root/DEBIAN/preinst" <<'SH'
#!/bin/sh
set -e
if [ "$1" = install ] || [ "$1" = upgrade ]; then
	dpkg-divert --package portals-launch --add --rename \
		--divert /usr/bin/portals-run.python /usr/bin/portals-run
fi
SH
cat > "$root/DEBIAN/postrm" <<'SH'
#!/bin/sh
set -e
if [ "$1" = remove ] || [ "$1" = abort-install ] || [ "$1" = disappear ]; then
	dpkg-divert --package portals-launch --remove --rename \
		--divert /usr/bin/portals-run.python /usr/bin/portals-run
fi
SH
chmod 755 "$root/DEBIAN/preinst" "$root/DEBIAN/postrm"
size=$(du -sk "$root/usr" | cut -f1)
cat > "$root/DEBIAN/control" <<CTL
Package: portals-launch
Version: $version
Architecture: amd64
Maintainer: Portals project <portals@example.invalid>
Depends: libc6 (>= $glibc), portals
Enhances: portals
Installed-Size: $size
Section: otherosfs
Priority: optional
Description: Portals: fast start for Windows apps (Rust)
 Replaces the start-up path of portals-run, which every Start menu entry of a
 Windows app runs, with a small native program: it finds the app's capsule,
 sets up Wine and hands over in about a millisecond instead of the ~40 ms
 Python needs to start. Everything else is still done by the Python
 portals-run.
CTL

mkdir -p "$out"
dpkg-deb --root-owner-group --build "$root" "$out/portals-launch_${version}_amd64.deb"
dpkg-deb --info "$out/portals-launch_${version}_amd64.deb" | sed -n '/Package:/,$p'
dpkg-deb --contents "$out/portals-launch_${version}_amd64.deb"
