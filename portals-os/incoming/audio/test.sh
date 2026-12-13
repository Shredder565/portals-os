#!/bin/sh
# Build portals-audiod and run all its tests: the C unit tests (mixer,
# resampler, volume, protocol encoding, flow control), the Python unit tests
# and the integration tests with real PulseAudio clients.
#
#   sh audio/test.sh [BUILD_DIR]        (default: audio/build)
#
# Needs (Debian 13): meson ninja-build pkg-config gcc libasound2-dev python3
# pulseaudio-utils; aplay (alsa-utils + libasound2-plugins), mpv and
# libpulse-dev (for tests/pulse_client.c) are used when installed. No sound
# card needed.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/.." && pwd)
build=${1:-$here/build}
if [ ! -f "$build/build.ninja" ]; then
	meson setup "$build" "$here"
fi
ninja -C "$build"
"$build/portals-audiod" --version
meson test -C "$build" --print-errorlogs
python3 "$repo/portals/tests/audio/test_audio.py"
PORTALS_AUDIOD="$build/portals-audiod" python3 "$repo/portals/tests/audio/test_integration.py"
