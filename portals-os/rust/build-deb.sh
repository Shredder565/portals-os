#!/bin/sh
# Build the Rust terminal core package: portals-term-core_<version>_amd64.deb
#
#   sh rust/build-deb.sh OUT_DIR [VERSION]      (default: the crate version)
#
# By default the build runs in a debian:trixie container with Debian's own
# rustc/cargo (trixie ships rustc 1.85; the crate needs >= 1.75), so the
# module links against trixie's glibc.  PORTALS_TERM_NO_DOCKER=1 builds with
# the cargo on PATH instead (and is what the container itself runs).
#
# The package installs the Python extension module next to the Portals
# Terminal code:
#   /usr/lib/portals/portals/terminal/_portals_term.abi3.so
# portals (Architecture: all) only Recommends it; without it the Terminal
# falls back to its pure-Python (pyte) engine.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/.." && pwd)
out=${1:?usage: build-deb.sh OUT_DIR [VERSION]}
crate=$here/term-core
version=${2:-$(sed -n 's/^version = "\(.*\)"$/\1/p' "$crate/Cargo.toml" | head -n 1)}

if [ "${PORTALS_TERM_NO_DOCKER:-0}" != 1 ]; then
	mkdir -p "$out"
	out_abs=$(cd "$out" && pwd)
	docker run --rm \
		-v "$repo":/src \
		-v "$out_abs":/out \
		-w /src \
		-e PORTALS_TERM_NO_DOCKER=1 \
		-e CARGO_HOME=/src/rust/term-core/target/cargo-home \
		-e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" \
		debian:trixie sh -euc '
			apt-get update
			apt-get install -y --no-install-recommends \
				cargo rustc python3 python3-dev dpkg-dev binutils ca-certificates
			rustc --version
			sh rust/build-deb.sh "$1" "$2"
			chown -R "$HOST_UID:$HOST_GID" rust/term-core/target rust/launch/target rust/splash/target "$1"
		' sh /out "$version"
	ls -l "$out_abs"/portals-*_amd64.deb
	exit 0
fi

# ---------------------------------------------------------------- the build ---
cd "$crate"
cargo --version
cargo test --locked --release
cargo build --locked --release --features python
so=$crate/target/release/lib_portals_term.so
[ -f "$so" ] || { echo "build-deb.sh: $so was not built" >&2; exit 1; }

# The module must import (abi3: any Python >= 3.11).
check=$(mktemp -d)
cp "$so" "$check/_portals_term.abi3.so"
PYTHONPATH=$check python3 -c 'import _portals_term as m; t = m.Terminal(10, 2); t.feed(b"ok"); assert t.row_text(0).startswith("ok"); print("module ok:", m.VERSION)'
rm -rf "$check"

# Lowest glibc the module needs (for Depends).
glibc=2.34
if command -v objdump >/dev/null 2>&1; then
	need=$(objdump -T "$so" | grep -o 'GLIBC_[0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -n 1)
	[ -n "$need" ] && glibc=$need
fi

root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
chmod 755 "$root"
install -D -m 644 "$so" "$root/usr/lib/portals/portals/terminal/_portals_term.abi3.so"
install -D -m 644 /dev/stdin "$root/usr/share/doc/portals-term-core/copyright" <<'EOF'
Portals terminal core (Rust). Part of the Portals project.
It uses the vte, unicode-width and pyo3 crates (MIT / Apache-2.0).
EOF

mkdir -p "$root/DEBIAN"
size=$(du -sk "$root/usr" | cut -f1)
cat > "$root/DEBIAN/control" <<EOF
Package: portals-term-core
Version: $version
Architecture: amd64
Maintainer: Portals project <portals@example.invalid>
Depends: libc6 (>= $glibc), libgcc-s1, python3 (>= 3.11)
Enhances: portals
Installed-Size: $size
Section: otherosfs
Priority: optional
Description: Portals Terminal: fast screen engine (Rust)
 The terminal screen engine of Portals Terminal written in Rust: parses the
 program output (with Alacritty's vte parser) and keeps the screen, the
 scrollback and the modes. It is many times faster than the pure-Python
 engine that Portals Terminal uses when this package is not installed.
EOF

mkdir -p "$out"
dpkg-deb --root-owner-group --build "$root" "$out/portals-term-core_${version}_amd64.deb"
dpkg-deb --info "$out/portals-term-core_${version}_amd64.deb" | sed -n '/Package:/,$p'
dpkg-deb --contents "$out/portals-term-core_${version}_amd64.deb"
sh "$here/build-launch-deb.sh" "$out" "$version"
sh "$here/build-splash-deb.sh" "$out" "$version"
