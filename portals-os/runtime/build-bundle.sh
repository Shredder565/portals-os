#!/bin/sh
# Build a Portals runtime bundle as a Debian package.
# Runs on Debian 13 (directly or via runtime/build-docker.sh).
#
#   runtime/build-bundle.sh [--fetch-only]
#
# Steps: fetch pinned sources (checked against runtime/bundle.lock), build Wine in
# WoW64 mode with the Portals patch queue, add DXVK, VKD3D-Proton, Wine Mono and
# Wine Gecko, write the manifest, and package portals-runtime-<BUNDLE_ID>.deb.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=runtime/bundle.conf
. "$here/bundle.conf"

work=${WORK:-$here/../out/runtime-work}
out=${OUT:-$here/../out}
lock=${LOCK:-$here/bundle.lock}
prefix="$INSTALL_ROOT/$BUNDLE_ID"
pkgroot="$work/pkgroot"
jobs=${JOBS:-$(nproc)}

mkdir -p "$work/src" "$out"
touch "$lock"

# fetch NAME URL -> downloads to $work/src/<basename>, verifies or records sha256,
# prints only the file path on stdout. Called as x=$(fetch ...) so a failure stops the build.
fetch() {
	name=$1 url=$2
	if [ "$url" = skip ]; then echo skip; return 0; fi
	file="$work/src/$(basename "$url")"
	if [ ! -f "$file" ]; then
		curl -fsSL --retry 3 -o "$file.part" "$url"
		mv "$file.part" "$file"
	fi
	sum=$(sha256sum "$file" | cut -d' ' -f1)
	known=$(awk -v n="$name" '$1 == n { print $2 }' "$lock")
	if [ -z "$known" ]; then
		echo "$name $sum $(basename "$url")" >> "$lock"
		echo "lock: recorded $name $sum (commit runtime/bundle.lock)" >&2
	elif [ "$known" != "$sum" ]; then
		echo "lock: checksum mismatch for $name: expected $known, got $sum" >&2
		exit 1
	fi
	echo "$file"
}

wine_tar=$(fetch wine "$WINE_URL")
dxvk_tar=$(fetch dxvk "$DXVK_URL")
dxvk_legacy_tar=$(fetch dxvk-legacy "$DXVK_LEGACY_URL")
vkd3d_tar=$(fetch vkd3d-proton "$VKD3D_PROTON_URL")

rm -rf "$work/wine"
mkdir -p "$work/wine"
tar -xf "$wine_tar" -C "$work/wine" --strip-components=1

addons="$work/wine/dlls/appwiz.cpl/addons.c"
mono_version=$(sed -n 's/^#define MONO_VERSION "\(.*\)"/\1/p' "$addons")
gecko_version=$(sed -n 's/^#define GECKO_VERSION "\(.*\)"/\1/p' "$addons")
if [ -z "$mono_version" ] || [ -z "$gecko_version" ]; then
	echo "cannot read Mono/Gecko versions from $addons" >&2
	exit 1
fi

# fill PATTERN VERSION [ARCH] -> URL with {version} and {arch} replaced
fill() { echo "$1" | sed -e "s/{version}/$2/g" -e "s/{arch}/${3:-}/g"; }

mono_tar=$(fetch wine-mono "$(fill "$WINE_MONO_URL_PATTERN" "$mono_version")")
gecko32_tar=$(fetch wine-gecko-x86 "$(fill "$WINE_GECKO_URL_PATTERN" "$gecko_version" x86)")
gecko64_tar=$(fetch wine-gecko-x86_64 "$(fill "$WINE_GECKO_URL_PATTERN" "$gecko_version" x86_64)")
[ "$mono_tar" = skip ] && mono_version=skipped
[ "$gecko32_tar" = skip ] && gecko_version=skipped
[ "$dxvk_tar" = skip ] && DXVK_VERSION=skipped
[ "$dxvk_legacy_tar" = skip ] && DXVK_LEGACY_VERSION=skipped
[ "$vkd3d_tar" = skip ] && VKD3D_PROTON_VERSION=skipped

[ "${1:-}" = "--fetch-only" ] && exit 0

# Patch queue: every patch must name its upstream merge request.
"$here/scripts/check-patches.sh" "$here/patches"
for p in "$here"/patches/*.patch; do
	[ -e "$p" ] || continue
	echo "applying $(basename "$p")"
	patch -d "$work/wine" -p1 --forward < "$p"
done

# Needs the upstream release tarball: distribution repacks (Debian/Ubuntu ~repack)
# strip generated files such as configure, server_protocol.h and the Vulkan bindings.
if [ ! -x "$work/wine/configure" ]; then
	echo "no configure script: use the upstream release tarball, not a distribution repack" >&2
	exit 1
fi

# Build Wine in WoW64 mode: 32-bit and 64-bit Windows code, no 32-bit Linux libraries.
rm -rf "$work/build" "$pkgroot"
mkdir -p "$work/build"
(
	cd "$work/build"
	"$work/wine/configure" \
		--prefix="$prefix" \
		--enable-archs=i386,x86_64 \
		--with-wayland --with-vulkan --with-gstreamer --with-pulse --with-cups \
		--with-usb --with-udev --with-sdl --with-dbus --with-gnutls --with-freetype \
		--without-oss --disable-tests
	make -j"$jobs"
	make install DESTDIR="$pkgroot"
)

share="$pkgroot$prefix/share"
mkdir -p "$share/wine/mono" "$share/wine/gecko" "$share/portals/dxvk" "$share/portals/dxvk-legacy" "$share/portals/vkd3d-proton"
# unpack ARCHIVE DIR [tar options]: skipped components are left out
unpack() { a=$1 d=$2; shift 2; [ "$a" = skip ] || tar -xf "$a" -C "$d" "$@"; }
unpack "$mono_tar" "$share/wine/mono"
unpack "$gecko32_tar" "$share/wine/gecko"
unpack "$gecko64_tar" "$share/wine/gecko"
unpack "$dxvk_tar" "$share/portals/dxvk" --strip-components=1
unpack "$dxvk_legacy_tar" "$share/portals/dxvk-legacy" --strip-components=1
unpack "$vkd3d_tar" "$share/portals/vkd3d-proton" --zstd --strip-components=1

# What programs need to run, no more: without debug data, link libraries, headers and manuals 2.1 GB become 0.9 GB.
# --strip-debug keeps Wine's "builtin DLL" mark, which lies in the DOS stub.
root="$pkgroot$prefix"
find "$root/lib" -name '*.a' -delete
rm -rf "$root/include" "$root/share/man"
find "$root/lib/wine/x86_64-windows" -type f -exec x86_64-w64-mingw32-strip --strip-debug {} +
find "$root/lib/wine/i386-windows" -type f -exec i686-w64-mingw32-strip --strip-debug {} +
find "$root/lib/wine/x86_64-unix" "$root/bin" -type f | while read -r f; do
	if [ "$(head -c 4 "$f" | tr -d '\0')" = "$(printf '\177ELF')" ]; then strip --strip-unneeded "$f"; fi
done
grep -q "Wine builtin DLL" "$root/lib/wine/x86_64-windows/ntdll.dll" || { echo "strip removed Wine's mark from ntdll.dll" >&2; exit 1; }
du -sh "$root"

# Manifest: what this bundle is made of.
patches=$(find "$here/patches" -name '*.patch' -printf '"%f",' 2>/dev/null | sed 's/,$//')
cat > "$pkgroot$prefix/manifest.json" <<EOF
{
  "bundle": "$BUNDLE_ID",
  "built": "$(date -u +%Y-%m-%dT%H:%M:%SZ)",
  "components": {
    "wine": "$WINE_VERSION",
    "dxvk": "$DXVK_VERSION",
    "dxvk-legacy": "$DXVK_LEGACY_VERSION",
    "vkd3d-proton": "$VKD3D_PROTON_VERSION",
    "wine-mono": "$mono_version",
    "wine-gecko": "$gecko_version"
  },
  "patches": [$patches],
  "lock": "$(sha256sum "$lock" | cut -d' ' -f1)"
}
EOF

"$here/scripts/package-deb.sh" "$pkgroot" "$BUNDLE_ID" "$out"
