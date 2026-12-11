#!/bin/sh
# Build the Portals kernel: Debian's trixie-backports kernel (same source,
# same Debian patches, same config) plus the Portals config fragment.
#
# Runs as root on Debian 13 (normally inside debian:trixie via build-docker.sh).
#
#   build.sh [build]     prepare + compile; packages go to $OUT (default)
#   build.sh config      only download, merge the config and check it
#   build.sh build-id    print the build ID (Debian version + hash of our files)
#   build.sh version     print the Debian version that would be built
#
# Environment:
#   PORTALS_REV            Portals revision, a number (default 1). CI passes
#                          the run number, so packages are 7.x.y-portals<N>.
#   DEBIAN_KERNEL_VERSION  build this Debian version instead of the newest
#                          one in trixie-backports (e.g. 6.18.5-1~bpo13+1)
#   JOBS                   parallel jobs (default: nproc)
#   USE_CCACHE=1           compile through ccache ($CCACHE_DIR, default
#                          kernel/.ccache)
#   WORK, OUT              work and output directories (default kernel/work,
#                          kernel/out)
#   HOST_UID               chown the outputs to this user at the end
#
# Idempotent: each run re-extracts a clean tree (downloads are cached per
# Debian version in $WORK/dl) and replaces the packages in $OUT.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
mode=${1:-build}
WORK=${WORK:-$here/work}
OUT=${OUT:-$here/out}
PORTALS_REV=${PORTALS_REV:-1}
JOBS=${JOBS:-$(nproc)}
tree=$WORK/tree

case $PORTALS_REV in
	''|*[!0-9]*) echo "build.sh: PORTALS_REV must be a number, got '$PORTALS_REV'" >&2; exit 2 ;;
esac

log() { printf '\n=== %s\n' "$*"; }
die() { echo "build.sh: $*" >&2; exit 1; }

# LOCALVERSION set (even empty) stops setlocalversion from appending "+".
export DEBIAN_FRONTEND=noninteractive LC_ALL=C.UTF-8 LOCALVERSION=

# ------------------------------------------------------------------ apt ---
setup_apt() {
	if [ ! -e /etc/apt/sources.list.d/portals-kernel.sources ]; then
		cat > /etc/apt/sources.list.d/portals-kernel.sources <<-'EOF'
		# Debian's newest kernel for trixie lives in trixie-backports.
		Types: deb deb-src
		URIs: http://deb.debian.org/debian
		Suites: trixie-backports
		Components: main
		Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg
		EOF
	fi
	apt-get -q update >/dev/null
}

# Newest Debian kernel version in trixie-backports, and its image package.
select_version() {
	meta_ver=$(apt-cache madison linux-image-amd64 |
		awk -F'|' '$3 ~ /trixie-backports/ && $3 ~ /Packages/ { gsub(/ /, "", $2); print $2; exit }')
	[ -n "$meta_ver" ] || die "no linux-image-amd64 in trixie-backports"
	img=$(apt-cache show "linux-image-amd64=$meta_ver" | sed -n 's/^Depends: //p' | head -n 1 |
		tr ',' '\n' | sed 's/^ *//; s/ .*//' | grep -E '^linux-image-.*-amd64$' | head -n 1)
	[ -n "$img" ] || die "cannot find the kernel image package behind linux-image-amd64 $meta_ver"
	ver=${DEBIAN_KERNEL_VERSION:-$meta_ver}
}

build_id() {
	hash=$(cat "$here/portals.config" "$here/build.sh" "$here/check-config.sh" | sha256sum | cut -c1-12)
	echo "$ver+$hash"
}

# ------------------------------------------------------------- download ---
download() {
	dl=$WORK/dl/$ver
	if [ ! -e "$dl/.complete" ]; then
		log "Downloading Debian linux $ver (source and $img config)"
		rm -rf "$dl"
		mkdir -p "$dl"
		(
			cd "$dl"
			apt-get -q -o APT::Sandbox::User=root source --download-only "linux=$ver" ||
				die "source linux=$ver is not in trixie-backports (archive changed?); set DEBIAN_KERNEL_VERSION or retry later"
			# The -unsigned image carries the same /boot/config as the signed one.
			apt-get -q -o APT::Sandbox::User=root download "$img-unsigned=$ver" ||
				apt-get -q -o APT::Sandbox::User=root download "$img=$ver" ||
				die "no $img package at version $ver (source and binaries out of sync; retry later)"
		)
		touch "$dl/.complete"
	fi
	# The matching headers package carries the exact build .config too
	# (/usr/src/linux-headers-<release>/.config); newer image packages may not.
	# Fetched separately so older cached downloads pick it up as well.
	if ! ls "$dl"/linux-headers-*.deb >/dev/null 2>&1; then
		hdr=$(echo "$img" | sed 's/^linux-image-/linux-headers-/')
		(cd "$dl" && apt-get -q -o APT::Sandbox::User=root download "$hdr=$ver") ||
			log "note: no $hdr package at $ver; using the image package's config only"
	fi
	for dsc in "$dl"/linux_*.dsc; do :; done
	for imgdeb in "$dl"/linux-image-*.deb; do :; done
	if [ ! -f "$dsc" ] || [ ! -f "$imgdeb" ]; then die "incomplete download in $dl; delete it and retry"; fi
}

install_build_deps() {
	log "Installing build dependencies"
	apt-get -q install -y --no-install-recommends \
		build-essential bc bison flex kmod cpio rsync python3 \
		libelf-dev libdw-dev libssl-dev dwarves debhelper dpkg-dev \
		zstd xz-utils lz4 ca-certificates ${USE_CCACHE:+ccache} >/dev/null
	# Everything Debian's own kernel build needs (gcc, rustc/bindgen if the
	# config uses Rust, pahole, ...), resolved against trixie first and
	# trixie-backports if a newer tool is required.
	apt-get -q build-dep -y --arch-only "linux=$ver" >/dev/null ||
		apt-get -q build-dep -y --arch-only -t trixie-backports "linux=$ver" >/dev/null
}

# --------------------------------------------------------------- config ---
prepare() {
	download
	install_build_deps

	log "Extracting $dsc"
	rm -rf "$tree" "$WORK/debian-packaging"
	dpkg-source -x "$dsc" "$tree"
	# Debian's packaging (already applied as patches) is not used for the
	# build; keep it aside for reference. bindeb-pkg writes its own debian/.
	mv "$tree/debian" "$WORK/debian-packaging"
	rm -rf "$tree/.pc"

	log "Applying the Portals config to Debian's config"
	# Debian keeps the kernel config at /boot/config-<release> in the image
	# package; the headers package has it as /usr/src/linux-headers-*/.config.
	# Use whichever package has it.
	cfgdeb=""
	cfgpath=""
	for deb in "$dl"/linux-image-*.deb "$dl"/linux-headers-*.deb; do
		[ -f "$deb" ] || continue
		cfgpath=$(dpkg-deb -c "$deb" | awk '{print $NF}' |
			grep -E '(^|/)boot/config-[0-9]|/usr/src/linux-headers-[^/]+/\.config$|^\./usr/lib/linux[^/]*/([^/]+/)?config(-[0-9][^/]*)?$' |
			head -n 1 || true)
		if [ -n "$cfgpath" ]; then
			cfgdeb=$deb
			break
		fi
	done
	if [ -z "$cfgdeb" ]; then
		for deb in "$dl"/*.deb; do
			echo "Contents of $(basename "$deb"):" >&2
			dpkg-deb -c "$deb" | awk '{print $NF}' | grep -vE '/lib/modules/.*\.ko' | head -n 40 >&2
		done
		die "no kernel config found in Debian's kernel packages"
	fi
	log "Debian config: $cfgpath (from $(basename "$cfgdeb"))"
	unpack=$WORK/cfgdeb
	rm -rf "$unpack"
	mkdir -p "$unpack"
	dpkg-deb -x "$cfgdeb" "$unpack"
	cp "$unpack/$cfgpath" "$WORK/debian.config"
	rm -rf "$unpack"
	[ -s "$WORK/debian.config" ] || die "empty kernel config in $cfgdeb"
	cp "$WORK/debian.config" "$tree/.config"
	(
		cd "$tree"
		scripts/kconfig/merge_config.sh -m .config "$here/portals.config"
		make -s olddefconfig
	)
	# Rust is off (portals.config), so modules that exist only in Rust go too.
	rustonly=$(cd "$tree" && find . -name 'Kconfig*' -exec awk '
		/^(menu)?config / { s = $2 }
		/^[ \t]*depends on.*[^A-Za-z0-9_]RUST/ && s != "" { print s }' {} + | sort -u | paste -sd'|' -)
	KCHECK_ALLOW_LOST=${rustonly:+^CONFIG_($rustonly)\$} \
		sh "$here/check-config.sh" "$tree/.config" "$here/portals.config" "$WORK/debian.config"

	# kernelrelease reads include/config/auto.conf, which syncconfig writes.
	make -s -C "$tree" syncconfig >/dev/null
	krel=$(make -s -C "$tree" kernelrelease)
	case $krel in
		*-portals) ;;
		*) die "unexpected kernel release '$krel' (should end in -portals)" ;;
	esac
	build_id > "$tree/.portals-build-id"
}

# ---------------------------------------------------------------- build ---
mkmeta() { # name depends description
	d=$(mktemp -d)
	mkdir -p "$d/DEBIAN" "$d/usr/share/doc/$1"
	cat > "$d/DEBIAN/control" <<-EOF
	Package: $1
	Version: $pkgver
	Architecture: amd64
	Section: kernel
	Priority: optional
	Maintainer: Portals project <portals@users.noreply.github.com>
	Depends: $2
	Description: $3
	 Depends on the newest Portals kernel build. Installing this package keeps
	 the Portals kernel up to date; remove it to stop following Portals kernels.
	EOF
	echo "Portals kernel $krel ($pkgver), built from Debian linux $ver." > "$d/usr/share/doc/$1/README"
	dpkg-deb --root-owner-group -Zxz --build "$d" "$OUT/$1_${pkgver}_amd64.deb" >/dev/null
	rm -rf "$d"
}

compile() {
	upstream=$(make -s -C "$tree" kernelversion)
	krel=$(make -s -C "$tree" kernelrelease)
	pkgver=$upstream-portals$PORTALS_REV
	epoch=$(dpkg-parsechangelog -l "$WORK/debian-packaging/changelog" -S Timestamp)

	log "Building linux-image-$krel $pkgver with $JOBS jobs"
	if [ -n "${USE_CCACHE:-}" ]; then
		export PATH="/usr/lib/ccache:$PATH" CCACHE_DIR="${CCACHE_DIR:-$here/.ccache}"
		export CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-5G}" CCACHE_COMPRESS=1
		ccache -z >/dev/null
	fi
	# Ephemeral module-signing key: generated by the build, never published.
	trap 'rm -f "$tree/certs/signing_key.pem"' EXIT INT TERM
	rm -f "$WORK"/*.deb "$WORK"/*.buildinfo "$WORK"/*.changes
	(
		cd "$tree"
		# uname -v: "#<rev>-Portals SMP PREEMPT_DYNAMIC <Debian release date>"
		# /proc/version: "Linux version 7.x.y-portals (portals@portals-os) ..."
		KBUILD_BUILD_USER=portals KBUILD_BUILD_HOST=portals-os \
		KBUILD_BUILD_VERSION="$PORTALS_REV-Portals" \
		KBUILD_BUILD_TIMESTAMP="$(date -u -d "@$epoch" '+%a %b %e %H:%M:%S UTC %Y')" \
		SOURCE_DATE_EPOCH="$epoch" \
		KDEB_PKGVERSION="$pkgver" KDEB_SOURCENAME=linux-portals KDEB_CHANGELOG_DIST=trixie \
		DEBEMAIL=portals@users.noreply.github.com DEBFULLNAME="Portals project" \
		DEB_BUILD_PROFILES="pkg.linux-portals.nokerneldbg" \
			make -j"$JOBS" bindeb-pkg
	)
	rm -f "$tree/certs/signing_key.pem"
	[ -z "${USE_CCACHE:-}" ] || ccache -s

	log "Collecting packages"
	mkdir -p "$OUT"
	rm -f "$OUT"/*.deb "$OUT"/config-* "$OUT"/portals-kernel.info "$OUT"/SHA256SUMS
	cp "$WORK/linux-image-${krel}_${pkgver}_amd64.deb" "$WORK/linux-headers-${krel}_${pkgver}_amd64.deb" "$OUT/"
	mkmeta linux-image-portals "linux-image-$krel (= $pkgver)" "Portals kernel (meta-package)"
	mkmeta linux-headers-portals "linux-headers-$krel (= $pkgver), linux-image-portals (= $pkgver)" \
		"Header files for the Portals kernel (meta-package)"
	cp "$tree/.config" "$OUT/config-$krel"
	cat > "$OUT/portals-kernel.info" <<-EOF
	kernel_release=$krel
	package_version=$pkgver
	debian_version=$ver
	build_id=$(cat "$tree/.portals-build-id")
	EOF
	(cd "$OUT" && sha256sum ./*.deb "config-$krel" > SHA256SUMS)
	ls -l "$OUT"
}

# Files written from a root container should belong to the calling user.
finish() {
	[ -z "${HOST_UID:-}" ] || chown -R "$HOST_UID" "$WORK" "$OUT" ${USE_CCACHE:+"${CCACHE_DIR:-$here/.ccache}"} 2>/dev/null || true
}

# ----------------------------------------------------------------- main ---
case $mode in
	version)  setup_apt; select_version; echo "$ver" ;;
	build-id) setup_apt; select_version; build_id ;;
	config)   setup_apt; select_version; prepare; finish ;;
	build)
		setup_apt
		select_version
		mkdir -p "$WORK"
		# Reuse a tree that "build.sh config" just prepared for this exact
		# build ID; anything else (other version, half-built tree) starts clean.
		if [ "$(cat "$tree/.portals-build-id" 2>/dev/null)" = "$(build_id)" ] && [ ! -e "$tree/vmlinux" ]; then
			download
			install_build_deps
		else
			prepare
		fi
		compile
		finish
		;;
	*) echo "usage: $0 [build|config|build-id|version]" >&2; exit 2 ;;
esac
