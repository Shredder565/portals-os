#!/bin/sh
# Package portals-run (the capsule launcher) as a small architecture-independent .deb.
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
out=${1:-$here/../out}
version=${PORTALS_RUN_VERSION:-0.1.0}
root=$(mktemp -d)
chmod 755 "$root"

install -D -m 755 "$here/portals-run" "$root/usr/bin/portals-run"
install -d "$root/var/lib/portals/capsules"
mkdir -p "$root/DEBIAN"
cat > "$root/DEBIAN/control" <<EOF
Package: portals-run
Version: $version
Architecture: all
Maintainer: Portals project <portals@example.invalid>
Depends: python3 (>= 3.11)
Recommends: vulkan-tools
Section: otherosfs
Priority: optional
Description: Portals capsule launcher
 Creates per-app Wine prefixes (capsules) pinned to a Portals runtime bundle
 and runs Windows programs inside them.
EOF
# Capsules live in a per-user folder under /var/lib/portals/capsules.
cat > "$root/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
chmod 1777 /var/lib/portals/capsules
EOF
chmod 755 "$root/DEBIAN/postinst"

mkdir -p "$out"
dpkg-deb --root-owner-group --build "$root" "$out/portals-run_${version}_all.deb"
rm -rf "$root"
