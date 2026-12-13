#!/bin/sh
# Build portals-compositor_<version>_amd64.deb: the Portals Wayland
# compositor and the "Portals (preview)" sign-in session.
#
#   sh compositor/build-deb.sh OUT_DIR [VERSION]   (default: meson.build version)
#
# By default this runs in a debian:trixie container (Debian 13's
# libwlroots-0.18), builds, runs the end-to-end tests on a virtual screen
# (with Xwayland) and packages. PORTALS_COMPOSITOR_NO_DOCKER=1 does the same
# with the tools on this machine (it is what the container itself runs).
set -eu

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/.." && pwd)
out=${1:?usage: build-deb.sh OUT_DIR [VERSION]}
version=${2:-$(sed -n "s/^  version: '\(.*\)',$/\1/p" "$here/meson.build" | head -n 1)}

if [ "${PORTALS_COMPOSITOR_NO_DOCKER:-0}" != 1 ]; then
	mkdir -p "$out"
	out_abs=$(cd "$out" && pwd)
	docker run --rm \
		-v "$repo":/src \
		-v "$out_abs":/out \
		-w /src \
		-e PORTALS_COMPOSITOR_NO_DOCKER=1 \
		-e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" \
		debian:trixie sh -euc '
			apt-get update
			apt-get install -y --no-install-recommends \
				build-essential meson ninja-build pkg-config dpkg-dev \
				libwlroots-0.18-dev wayland-protocols libwayland-dev libxkbcommon-dev \
				libpixman-1-dev libcairo2-dev libpango1.0-dev libinput-dev libxcb1-dev \
				libpam0g-dev libsystemd-dev libglib2.0-dev \
				python3 fonts-noto-core xwayland x11-apps \
				wlr-randr wayland-utils dbus-daemon libglib2.0-bin
			sh compositor/build-deb.sh "$1" "$2"
			chown -R "$HOST_UID:$HOST_GID" compositor/build-deb compositor/tests/screens "$1"
		' sh /out "$version"
	ls -l "$out_abs"/portals-compositor_*_amd64.deb
	exit 0
fi

# ---------------------------------------------------------------- the build ---
build=$here/build-deb
rm -rf "$build"
meson setup "$build" "$here" --prefix=/usr --sysconfdir=/etc --libexecdir=libexec \
	--buildtype=release -Dxwayland=enabled -Dtests=true
ninja -C "$build"

# End-to-end tests on a virtual screen (they also save screenshots).
python3 "$here/tests/test_compositor.py" "$build"

# The package is built without the test seams (PORTALS_LOCK_TEST_PASSWORD).
meson configure "$build" -Dtests=false
ninja -C "$build"
if strings "$build/lockscreen/portals-lock" | grep -q PORTALS_LOCK_TEST_PASSWORD; then
	echo "portals-lock still has the test password seam" >&2
	exit 1
fi

root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
chmod 755 "$root"
DESTDIR="$root" meson install -C "$build" --no-rebuild >/dev/null
# the test programs are not installed; make sure
rm -f "$root/usr/bin/pc-test-client" "$root/usr/bin/pc-lock-auth-test"
rm -rf "$root/usr/lib/x86_64-linux-gnu/libpam.so"*
strip --strip-unneeded "$root/usr/bin/portals-compositor" "$root/usr/bin/portals-lock"
install -D -m 644 "$here/README.md" "$root/usr/share/doc/portals-compositor/README.md"
install -D -m 644 /dev/stdin "$root/usr/share/doc/portals-compositor/copyright" <<'DOC'
portals-compositor, part of the Portals project.
License: MIT.
Built on wlroots (MIT). Its structure follows wlroots' tinywl example.
The wlr protocol descriptions used at build time (compositor/protocols/)
carry their own permissive licences (see the files).
DOC

# Dependencies from the libraries the program links to.
depends=""
if command -v dpkg-shlibdeps >/dev/null 2>&1; then
	work=$(mktemp -d)
	mkdir -p "$work/debian"
	printf 'Source: portals-compositor\n\nPackage: portals-compositor\nArchitecture: any\n' \
		> "$work/debian/control"
	depends=$(cd "$work" && dpkg-shlibdeps -O "$root/usr/bin/portals-compositor" \
		"$root/usr/bin/portals-lock" 2>/dev/null \
		| sed -n 's/^shlibs:Depends=//p')
	rm -rf "$work"
fi
[ -n "$depends" ] || depends="libc6, libwlroots-0.18, libwayland-server0, libwayland-client0, libxkbcommon0, libcairo2, libpango-1.0-0, libpangocairo-1.0-0, libglib2.0-0t64, libinput10, libpixman-1-0, libpam0g, libsystemd0"
# /etc/pam.d/portals-lock includes common-auth
depends="$depends, libpam-runtime"

mkdir -p "$root/DEBIAN"
# compositor.conf and the PAM file are configuration files: dpkg keeps local changes.
printf '%s\n' /etc/portals/compositor.conf /etc/pam.d/portals-lock > "$root/DEBIAN/conffiles"
size=$(du -sk "$root/usr" "$root/etc" | awk '{s += $1} END {print s}')
cat > "$root/DEBIAN/control" <<CTL
Package: portals-compositor
Version: $version
Architecture: amd64
Maintainer: Portals project <portals@example.invalid>
Depends: $depends
Recommends: xwayland, dbus-user-session, fonts-noto-core, xdg-desktop-portal-wlr, xdg-desktop-portal-kde, wlr-randr
Enhances: portals
Installed-Size: $size
Section: x11
Priority: optional
Description: Portals compositor (preview)
 The Portals Wayland compositor and window manager, built on wlroots:
 Windows 11 style title bars in the Portals theme, Snap (drag to an edge,
 Win+arrows), Alt+Tab, Win+D, a taskbar protocol for the Portals shell,
 Xwayland for X11 and Wine programs. A lock screen (portals-lock, Win+L,
 loginctl lock-session, idle, before suspend) that stays locked if it
 crashes, screen off when idle, display settings for wlr-randr and
 Settings, night light, pointer lock for games, input methods.
 .
 Adds the "Portals (preview)" session to the sign-in screen. KDE Plasma
 stays the default session.
CTL

mkdir -p "$out"
dpkg-deb --root-owner-group --build "$root" "$out/portals-compositor_${version}_amd64.deb"
dpkg-deb --info "$out/portals-compositor_${version}_amd64.deb" | sed -n '/Package:/,$p'
dpkg-deb --contents "$out/portals-compositor_${version}_amd64.deb"
