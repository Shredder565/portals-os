#!/bin/sh
# Package portals-run (the capsule launcher) as a small architecture-independent .deb.
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
out=${1:-$here/../out}
version=${PORTALS_RUN_VERSION:-0.1.0}
root=$(mktemp -d)
chmod 755 "$root"

install -D -m 755 "$here/portals-run" "$root/usr/bin/portals-run"
install -D -m 755 "$here/portals-install" "$root/usr/bin/portals-install"
install -D -m 644 "$here/portals-install.desktop" "$root/usr/share/applications/portals-install.desktop"
# Make "Install with Portals" the default for .exe and .msi files on every desktop.
install -D -m 644 "$here/portals-mimeapps.list" "$root/usr/share/applications/mimeapps.list"
install -d "$root/usr/share/portals/profiles"
install -d "$root/var/lib/portals/capsules"
mkdir -p "$root/DEBIAN"
cat > "$root/DEBIAN/control" <<EOF
Package: portals-run
Version: $version
Architecture: all
Maintainer: Portals project <portals@example.invalid>
Depends: python3 (>= 3.11), icoutils, python3-pil, libnotify-bin, desktop-file-utils
Recommends: vulkan-tools, btrfs-progs
Section: otherosfs
Priority: optional
Description: Portals capsule launcher and installer
 portals-run creates per-app Wine prefixes (capsules) pinned to a Portals
 runtime bundle and runs Windows programs inside them. portals-install handles
 double-clicked .exe and .msi installers: capsule, install, Start menu entries.
EOF
# Capsules live in a per-user folder under /var/lib/portals/capsules.
cat > "$root/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
chmod 1777 /var/lib/portals/capsules
update-desktop-database -q /usr/share/applications || true
EOF
chmod 755 "$root/DEBIAN/postinst"

mkdir -p "$out"
dpkg-deb --root-owner-group --build "$root" "$out/portals-run_${version}_all.deb"
rm -rf "$root"
