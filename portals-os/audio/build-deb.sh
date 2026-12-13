#!/bin/sh
# Build portals-audio_<version>_amd64.deb: the Portals sound service
# (portals-audiod), its systemd user units and the ALSA default that sends
# ALSA programs to it.
#
#   sh audio/build-deb.sh OUT_DIR [VERSION]     (default: meson.build version)
#
# By default this runs in a debian:trixie container (Debian 13's alsa-lib
# and libpulse), builds, runs the unit tests and the integration tests with
# real PulseAudio clients (pactl, paplay, parecord, aplay, mpv), and
# packages. PORTALS_AUDIO_NO_DOCKER=1 does the same with the tools on this
# machine (it is what the container itself runs).
#
# The package installs the service switched off: PipeWire stays the sound
# service until `sudo portals audio use portals`.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/.." && pwd)
out=${1:?usage: build-deb.sh OUT_DIR [VERSION]}
version=${2:-$(sed -n "s/^  version: '\(.*\)',$/\1/p" "$here/meson.build" | head -n 1)}

if [ "${PORTALS_AUDIO_NO_DOCKER:-0}" != 1 ]; then
	mkdir -p "$out"
	out_abs=$(cd "$out" && pwd)
	docker run --rm \
		-v "$repo":/src \
		-v "$out_abs":/out \
		-w /src \
		-e PORTALS_AUDIO_NO_DOCKER=1 \
		-e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" \
		debian:trixie sh -euc '
			apt-get update
			apt-get install -y --no-install-recommends \
				build-essential meson ninja-build pkg-config dpkg-dev libasound2-dev libpulse-dev \
				python3 pulseaudio-utils libpulse0 alsa-utils libasound2-plugins mpv
			sh audio/build-deb.sh "$1" "$2"
			chown -R "$HOST_UID:$HOST_GID" audio/build-deb "$1"
		' sh /out "$version"
	ls -l "$out_abs"/portals-audio_*_amd64.deb
	exit 0
fi

# ---------------------------------------------------------------- the build ---
build=$here/build-deb
if [ -d "$build" ]; then
	rm -r "$build"
fi
meson setup "$build" "$here" --prefix=/usr --buildtype=release -Dtests=true
ninja -C "$build"
meson test -C "$build" --print-errorlogs

# Integration tests: the daemon with real PulseAudio clients, output to a WAV.
PORTALS_AUDIOD="$build/portals-audiod" python3 "$repo/portals/tests/audio/test_integration.py"
python3 "$repo/portals/tests/audio/test_audio.py"

root=$(mktemp -d)
trap 'rm -r "$root"' EXIT
chmod 755 "$root"
DESTDIR="$root" meson install -C "$build" --no-rebuild >/dev/null
strip --strip-unneeded "$root/usr/bin/portals-audiod"
install -D -m 644 "$here/README.md" "$root/usr/share/doc/portals-audio/README.md"
install -D -m 644 /dev/stdin "$root/usr/share/doc/portals-audio/copyright" <<'DOC'
portals-audio, part of the Portals project.
License: MIT.
Speaks the PulseAudio native protocol (as documented by libpulse) for
compatibility; contains no PulseAudio or PipeWire code.
DOC

# Dependencies from the libraries the program links to.
depends=""
if command -v dpkg-shlibdeps >/dev/null 2>&1; then
	work=$(mktemp -d)
	mkdir -p "$work/debian"
	printf 'Source: portals-audio\n\nPackage: portals-audio\nArchitecture: any\n' \
		> "$work/debian/control"
	depends=$(cd "$work" && dpkg-shlibdeps -O "$root/usr/bin/portals-audiod" 2>/dev/null \
		| sed -n 's/^shlibs:Depends=//p')
	rm -r "$work"
fi
[ -n "$depends" ] || depends="libc6 (>= 2.34), libasound2t64 (>= 1.2.6)"

mkdir -p "$root/DEBIAN"
# Removing the package while it is the sound service: give sound back to
# PipeWire for everyone first.
cat > "$root/DEBIAN/prerm" <<'SH'
#!/bin/sh
set -e
if [ "$1" = remove ] && command -v systemctl >/dev/null 2>&1 &&
	systemctl --global -q is-enabled portals-audio.socket 2>/dev/null; then
	systemctl --global disable portals-audio.socket portals-audio.service >/dev/null 2>&1 || true
	systemctl --global unmask pipewire-pulse.socket pipewire-pulse.service wireplumber.service >/dev/null 2>&1 || true
	systemctl --global enable pipewire.socket pipewire-pulse.socket wireplumber.service >/dev/null 2>&1 || true
	rm -f /etc/alsa/conf.d/99-portals-audio.conf
fi
exit 0
SH
chmod 755 "$root/DEBIAN/prerm"
size=$(du -sk "$root/usr" | awk '{print $1}')
cat > "$root/DEBIAN/control" <<CTL
Package: portals-audio
Version: $version
Architecture: amd64
Maintainer: Portals project <portals@example.invalid>
Depends: $depends
Recommends: libasound2-plugins, pulseaudio-utils
Enhances: portals
Installed-Size: $size
Section: sound
Priority: optional
Description: Portals sound service (preview)
 A small sound server for Portals: mixes the sound of all programs and
 plays it on the sound card (ALSA), with per-program and master volume,
 headphone and HDMI detection, USB headsets plugged in and out, and
 suspend/resume. Programs reach it through the PulseAudio protocol, so
 pactl, Firefox, Wine and ALSA programs (with libasound2-plugins) work
 unchanged.
 .
 Installed switched off: PipeWire stays the sound service until
 "sudo portals audio use portals" (back: "sudo portals audio use pipewire").
CTL

mkdir -p "$out"
dpkg-deb --root-owner-group --build "$root" "$out/portals-audio_${version}_amd64.deb"
dpkg-deb --info "$out/portals-audio_${version}_amd64.deb" | sed -n '/Package:/,$p'
dpkg-deb --contents "$out/portals-audio_${version}_amd64.deb"
