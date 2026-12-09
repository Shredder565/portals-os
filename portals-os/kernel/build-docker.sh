#!/bin/sh
# Run build.sh inside a Debian 13 container. Works on any Linux host with
# Docker, on GitHub Actions, and in WSL2 with Docker.
#
#   sh kernel/build-docker.sh [build|config|build-id|version]
#
# Output: kernel/out/ (linux-image-*-portals, linux-headers-*-portals and the
# linux-image-portals / linux-headers-portals meta-packages).
# Passes PORTALS_REV, DEBIAN_KERNEL_VERSION, JOBS and USE_CCACHE through.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$here/out" "$here/work" "$here/.ccache"

exec docker run --rm \
	-v "$here":/kernel \
	-e HOST_UID="$(id -u):$(id -g)" \
	-e PORTALS_REV -e DEBIAN_KERNEL_VERSION -e JOBS -e USE_CCACHE \
	-e CCACHE_DIR=/kernel/.ccache \
	debian:trixie sh /kernel/build.sh "$@"
