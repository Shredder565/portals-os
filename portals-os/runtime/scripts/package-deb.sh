#!/bin/sh
# Package a built bundle tree as portals-runtime-<id>_<id>_amd64.deb.
# Bundles install side by side and are never upgraded in place: a new bundle is a
# new package name, so apps pinned to an older bundle keep it.
set -eu

pkgroot=${1:?pkgroot} id=${2:?bundle id} out=${3:?out dir}
name="portals-runtime-$id"

mkdir -p "$pkgroot/DEBIAN"
chmod 755 "$pkgroot"

# Work out library dependencies from the ELF files actually shipped.
deps=""
if command -v dpkg-shlibdeps >/dev/null 2>&1; then
	tmp=$(mktemp -d)
	mkdir -p "$tmp/debian"
	printf 'Source: %s\n\nPackage: %s\nArchitecture: amd64\n' "$name" "$name" > "$tmp/debian/control"
	elfs=$(find "$pkgroot" -type f \( -name '*.so' -o -perm -u+x \) -exec sh -c 'head -c4 "$1" | grep -q ELF && echo "$1"' _ {} \;)
	# shellcheck disable=SC2086
	deps=$(cd "$tmp" && dpkg-shlibdeps -O --ignore-missing-info $elfs 2>/dev/null | sed -n 's/^shlibs:Depends=//p')
	rm -rf "$tmp"
fi

size=$(du -sk "$pkgroot" | cut -f1)
cat > "$pkgroot/DEBIAN/control" <<EOF
Package: $name
Version: $id
Architecture: amd64
Maintainer: Portals project <portals@example.invalid>
Installed-Size: $size
Depends: ${deps:+$deps, }portals-run
Recommends: mesa-vulkan-drivers, gstreamer1.0-plugins-good, gstreamer1.0-plugins-base
Section: otherosfs
Priority: optional
Description: Portals runtime bundle $id
 Wine, DXVK, VKD3D-Proton, Wine Mono and Wine Gecko at pinned versions,
 installed under /usr/lib/portals/runtimes/$id. See manifest.json.
EOF

mkdir -p "$out"
dpkg-deb --root-owner-group -Zzstd --build "$pkgroot" "$out/${name}_${id}_amd64.deb"
echo "built $out/${name}_${id}_amd64.deb"
