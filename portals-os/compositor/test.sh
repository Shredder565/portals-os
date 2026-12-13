#!/bin/sh
# Build portals-compositor and run its end-to-end tests on a virtual screen.
#
#   sh compositor/test.sh [BUILD_DIR]        (default: compositor/build)
#
# Needs (Debian 13): meson ninja-build pkg-config gcc libwlroots-0.18-dev
# wayland-protocols libwayland-dev libxkbcommon-dev libpixman-1-dev
# libcairo2-dev libpango1.0-dev libinput-dev libxcb1-dev libpam0g-dev
# libsystemd-dev python3 fonts-noto-core; for the Xwayland test also xwayland
# x11-apps; for the display/logind/protocol tests wlr-randr, dbus-daemon,
# libglib2.0-bin (gdbus) and wayland-utils (they are skipped without).
# Screenshots land in compositor/tests/screens/.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
build=${1:-$here/build}
if [ ! -f "$build/build.ninja" ]; then
	meson setup "$build" "$here"
fi
ninja -C "$build"
"$build/portals-compositor" --version
python3 "$here/tests/test_compositor.py" "$build"
