#!/bin/sh
# The clean Debian 13 build root that recipes are built in.
#
#   sudo sh base/tools/buildroot.sh create DIR [SUITE] [MIRROR]
#       debootstrap DIR (default: trixie from deb.debian.org) with the tools
#       every recipe needs (build-essential, python3, dpkg-dev, ca-certificates).
#   sudo sh base/tools/buildroot.sh build DIR RECIPE OUT_DIR [build.py options]
#       copy the builder and the recipe's repository folders into DIR/build
#       (a copy: the repository is never mounted into the root), install the
#       recipe's [build] needs with apt, build in the root, copy the .ppkg to OUT_DIR.
#
# CI does not need this: it runs build.py inside the debian:trixie container.
# Any Debian-like root works for trying it out; the published packages are
# built on Debian 13 only.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
cmd=${1:?usage: buildroot.sh create|build DIR ...}
root=${2:?usage: buildroot.sh create|build DIR ...}

case "$cmd" in
create)
	suite=${3:-trixie}
	mirror=${4:-https://deb.debian.org/debian}
	debootstrap --variant=minbase \
		--include=build-essential,python3,dpkg-dev,ca-certificates,xz-utils,binutils \
		"$suite" "$root" "$mirror"
	;;
build)
	recipe=${3:?usage: buildroot.sh build DIR RECIPE OUT_DIR}
	out=${4:?usage: buildroot.sh build DIR RECIPE OUT_DIR}
	shift 4
	recipe=$(cd "$recipe" && pwd)
	name=$(basename "$recipe")
	# What the recipe needs: [build] needs and [source] repo folders.
	needs=$(python3 -c 'import sys, tomllib; r = tomllib.load(open(sys.argv[1], "rb")); print(" ".join(r.get("build", {}).get("needs", [])))' "$recipe/recipe.toml")
	paths=$(python3 -c 'import sys, tomllib; r = tomllib.load(open(sys.argv[1], "rb")); p = r.get("source", {}).get("repo", []); print(" ".join([p] if isinstance(p, str) else p))' "$recipe/recipe.toml")
	if [ -n "$needs" ]; then
		# shellcheck disable=SC2086
		chroot "$root" sh -c "DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends $needs >/dev/null"
	fi
	work=$root/build
	rm -rf "$work"
	mkdir -p "$work/repo/base" "$work/repo/portals/lib/portals" "$work/out"
	cp -a "$repo/base/tools" "$work/repo/base/"
	mkdir -p "$work/repo/base/recipes"
	cp -a "$recipe" "$work/repo/base/recipes/"
	cp -a "$repo/portals/lib/portals/__init__.py" "$repo/portals/lib/portals/pkg" "$work/repo/portals/lib/portals/"
	for p in $paths; do
		mkdir -p "$work/repo/$(dirname "$p")"
		cp -a "$repo/$p" "$work/repo/$p"
	done
	mounted=
	cleanup() {
		for m in $mounted; do umount "$m" 2>/dev/null || true; done
	}
	trap cleanup EXIT
	for m in proc dev; do
		if ! mountpoint -q "$root/$m"; then
			if [ "$m" = proc ]; then mount -t proc proc "$root/proc"; else mount --bind /dev "$root/dev"; fi
			mounted="$root/$m $mounted"
		fi
	done
	chroot "$root" python3 /build/repo/base/tools/build.py "/build/repo/base/recipes/$name" \
		--out /build/out --sources /var/cache/ppkg-sources "$@"
	mkdir -p "$out"
	cp "$work"/out/*.ppkg "$out/"
	rm -rf "$work"
	;;
*)
	echo "usage: buildroot.sh create|build DIR ..." >&2
	exit 2
	;;
esac
