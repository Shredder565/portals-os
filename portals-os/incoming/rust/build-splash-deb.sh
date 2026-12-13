#!/bin/sh
# Build portals-splash_<version>_amd64.deb: the Portals start-up, shut-down
# and update screen (Rust, draws on the Linux framebuffer).
#
#   sh rust/build-splash-deb.sh OUT_DIR VERSION
#
# Runs inside the Debian 13 build container of build-deb.sh (Debian's cargo);
# PORTALS_TERM_NO_DOCKER=1 sh rust/build-splash-deb.sh OUT VERSION also works
# with any cargo on PATH (to check the packaging).
#
# The package installs /usr/bin/portals-splash, its systemd units
# (portals-splash.service at start-up, portals-splash-reboot.service and
# portals-splash-shutdown.service when the computer restarts or turns off) and
# a drop-in that stops the splash before SDDM starts. The units do nothing
# while Plymouth is installed, so removing this package (or never installing
# it) leaves a plain boot.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build-splash-deb.sh OUT_DIR VERSION}
version=${2:?usage: build-splash-deb.sh OUT_DIR VERSION}
crate=$here/splash
units="portals-splash.service portals-splash-reboot.service portals-splash-shutdown.service"

cd "$crate"
cargo test --locked --release
cargo build --locked --release
bin=$crate/target/release/portals-splash
[ -x "$bin" ] || { echo "build-splash-deb.sh: $bin was not built" >&2; exit 1; }

# Smoke test of the built program: one frame into a PNG.
check=$(mktemp -d)
"$bin" --render-to "$check/boot.png" 1024x768
[ -s "$check/boot.png" ] || { echo "build-splash-deb.sh: --render-to wrote nothing" >&2; exit 1; }
rm -rf "$check"

glibc=2.34
if command -v objdump >/dev/null 2>&1; then
	need=$(objdump -T "$bin" | grep -o 'GLIBC_[0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -n 1)
	[ -n "$need" ] && glibc=$need
fi

root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
chmod 755 "$root"
install -D -m 755 "$bin" "$root/usr/bin/portals-splash"
for u in $units; do
	install -D -m 644 "$crate/systemd/$u" "$root/usr/lib/systemd/system/$u"
done
install -D -m 644 "$crate/systemd/sddm.service.d/portals-splash.conf" \
	"$root/usr/lib/systemd/system/sddm.service.d/portals-splash.conf"
install -D -m 644 /dev/stdin "$root/usr/share/doc/portals-splash/copyright" <<'DOC'
Portals start-up screen (Rust). Part of the Portals project.
The text is drawn with glyphs made from Noto Sans / Open Sans
(SIL Open Font License 1.1, https://openfontlicense.org).
DOC

mkdir -p "$root/DEBIAN"
# Enabling only makes links, so it works in the live-build chroot too; it
# never fails the install.
cat > "$root/DEBIAN/postinst" <<SH
#!/bin/sh
set -e
if [ "\$1" = configure ] && command -v systemctl >/dev/null 2>&1; then
	systemctl enable $units >/dev/null 2>&1 || true
	if [ -d /run/systemd/system ]; then
		systemctl daemon-reload >/dev/null 2>&1 || true
	fi
fi
exit 0
SH
cat > "$root/DEBIAN/prerm" <<SH
#!/bin/sh
set -e
if [ "\$1" = remove ] && command -v systemctl >/dev/null 2>&1; then
	systemctl disable $units >/dev/null 2>&1 || true
fi
exit 0
SH
cat > "$root/DEBIAN/postrm" <<SH
#!/bin/sh
set -e
case "\$1" in
remove | purge)
	if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
		systemctl daemon-reload >/dev/null 2>&1 || true
	fi
	rm -rf /run/portals-splash
	;;
esac
exit 0
SH
chmod 755 "$root/DEBIAN/postinst" "$root/DEBIAN/prerm" "$root/DEBIAN/postrm"
size=$(du -sk "$root/usr" | cut -f1)
cat > "$root/DEBIAN/control" <<CTL
Package: portals-splash
Version: $version
Architecture: amd64
Maintainer: Portals project <portals@example.invalid>
Depends: libc6 (>= $glibc)
Enhances: portals
Installed-Size: $size
Section: otherosfs
Priority: optional
Description: Portals start-up screen (Rust)
 Shows the Portals logo and a ring of spinning dots while the computer
 starts, "Restarting" or "Shutting down" while it stops, and "Working on
 updates N%" while Portals installs updates, like Windows does. A small
 program that draws straight on the Linux framebuffer; it replaces Plymouth
 in Portals and stays out of the way when Plymouth is installed.
CTL

mkdir -p "$out"
dpkg-deb --root-owner-group --build "$root" "$out/portals-splash_${version}_amd64.deb"
dpkg-deb --info "$out/portals-splash_${version}_amd64.deb" | sed -n '/Package:/,$p'
dpkg-deb --contents "$out/portals-splash_${version}_amd64.deb"
