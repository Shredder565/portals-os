#!/bin/sh
# Build the Portals ISO inside a privileged Debian 13 container.
# Works on any Linux host with Docker, on GitHub Actions, and in WSL2 with Docker.
# Output: ./out/portals-amd64.hybrid.iso
set -eu

repo=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$repo/out"

docker run --rm --privileged \
	-v "$repo":/src:ro \
	-v "$repo/out":/out \
	debian:trixie sh -euc '
		apt-get update
		apt-get install -y --no-install-recommends live-build ca-certificates
		cp -a /src /build
		cd /build
		lb clean
		lb config
		export MKSQUASHFS_OPTIONS="-b 256K"
		lb build
		cp ./*.iso /out/
		cp build.log /out/ 2>/dev/null || true
	'

ls -lh "$repo/out"
