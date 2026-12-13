#!/usr/bin/env bash
# build.sh - build the Portals Boot Manager:
#   out/portalsboot.efi   the boot manager (\EFI\Portals\portalsboot.efi)
#   out/fakekernel.efi    test stand-in for a Linux kernel (used by test.sh)
#
# Needs: x86_64-w64-mingw32-gcc (Debian/Ubuntu package mingw-w64).
set -euo pipefail
cd "$(dirname "$0")"

CC=${CC:-x86_64-w64-mingw32-gcc}
OUT=out
mkdir -p "$OUT"
command -v "$CC" >/dev/null || { echo "build.sh: missing $CC (apt-get install mingw-w64)"; exit 1; }

# Same freestanding PE32+ EFI application flags as Portals Core (core/build.sh).
CFLAGS=(-std=gnu11 -Os -Wall -Wextra -Werror -ffreestanding -fno-builtin -nostdlib
        -fno-stack-protector -fno-stack-check -mno-stack-arg-probe -mno-red-zone
        -fno-asynchronous-unwind-tables -fno-tree-loop-distribute-patterns
        -fno-strict-aliasing -fshort-wchar)
# shellcheck disable=SC2054  # commas belong to -Wl options
LDFLAGS=(-nostdlib -Wl,--subsystem,10 -e efi_main -Wl,--dynamicbase -s)

echo "== building portalsboot.efi"
"$CC" "${CFLAGS[@]}" "${LDFLAGS[@]}" -o "$OUT/portalsboot.efi" src/portalsboot.c
size=$(stat -c %s "$OUT/portalsboot.efi")
echo "   $OUT/portalsboot.efi: $size bytes"
if [ "$size" -ge $((128 * 1024)) ]; then
    echo "build.sh: portalsboot.efi is over 128 KB"; exit 1
fi

echo "== building fakekernel.efi (tests)"
"$CC" "${CFLAGS[@]}" "${LDFLAGS[@]}" -o "$OUT/fakekernel.efi" tests/fakekernel.c
echo "   $OUT/fakekernel.efi: $(stat -c %s "$OUT/fakekernel.efi") bytes"
(cd "$OUT" && sha256sum portalsboot.efi > portalsboot.efi.sha256)
echo "== done"
