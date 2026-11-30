#!/bin/sh
# Build the runtime bundle inside a Debian 13 container with Wine's build dependencies.
set -eu

repo=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$repo/out"

docker run --rm \
	-v "$repo":/src \
	-w /src \
	debian:trixie sh -euc '
		apt-get update
		apt-get install -y --no-install-recommends \
			build-essential gcc-mingw-w64 flex bison gettext pkg-config curl ca-certificates \
			xz-utils zstd patch dpkg-dev file \
			libx11-dev libxext-dev libxrandr-dev libxi-dev libxcursor-dev libxinerama-dev \
			libxcomposite-dev libxfixes-dev libxrender-dev libxkbcommon-dev libxkbregistry-dev \
			libwayland-dev wayland-protocols libegl-dev libgl-dev libvulkan-dev \
			libfreetype-dev libfontconfig-dev libgnutls28-dev libpulse-dev libasound2-dev \
			libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libsdl2-dev \
			libusb-1.0-0-dev libudev-dev libcups2-dev libdbus-1-dev libkrb5-dev \
			libpcsclite-dev libv4l-dev libgphoto2-dev libsane-dev libunwind-dev
		runtime/build-bundle.sh
	'

ls -lh "$repo/out"/*.deb
