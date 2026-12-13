#!/usr/bin/env bash
# build.sh - build Portals Core (BOOTX64.EFI), the test programs, and the
# boot images:
#   out/portals-core.img  GPT disk image with one FAT EFI system partition
#   out/portals-core.iso  UEFI-bootable ISO (only if xorriso is installed)
#
# Needs: x86_64-w64-mingw32-gcc (mingw-w64), mtools, python3; xorriso optional.
set -euo pipefail
cd "$(dirname "$0")"

CC=${CC:-x86_64-w64-mingw32-gcc}
OUT=out
mkdir -p "$OUT/apps"

for tool in "$CC" mformat mmd mcopy python3; do
    command -v "$tool" >/dev/null || { echo "build.sh: missing $tool (apt-get install mingw-w64 mtools python3)"; exit 1; }
done

# ---- 1. the core: a freestanding PE32+ EFI application --------------------
# It starts as a UEFI application (boot.c), leaves boot services and then
# runs as its own kernel. -mgeneral-regs-only is not used: interrupt entry
# saves the SSE state (arch.S), so the C code may use SSE freely.
CFLAGS=(-std=gnu11 -O2 -Wall -Wextra -ffreestanding -fno-builtin -nostdlib
        -fno-stack-protector -fno-stack-check -mno-stack-arg-probe -mno-red-zone
        -fno-asynchronous-unwind-tables -fno-tree-loop-distribute-patterns
        -fno-strict-aliasing -fno-math-errno)
LDFLAGS=(-nostdlib -Wl,--subsystem,10 -e efi_main -Wl,--dynamicbase -s)

echo "== building core"
"$CC" "${CFLAGS[@]}" "${LDFLAGS[@]}" -o "$OUT/BOOTX64.EFI" src/*.c src/arch.S
echo "   $OUT/BOOTX64.EFI: $(stat -c %s "$OUT/BOOTX64.EFI") bytes"

# ---- 2. test programs: ordinary mingw-w64 console programs (msvcrt) -------
echo "== building test programs"
for src in tests/apps/*.c; do
    name=$(basename "$src" .c)
    "$CC" -O2 -s -o "$OUT/apps/$name.exe" "$src"
    size=$(stat -c %s "$OUT/apps/$name.exe")
    if [ "$size" -ge $((2 * 1024 * 1024)) ]; then
        echo "   $name.exe is $size bytes: over the 2 MB limit"; exit 1
    fi
    echo "   $name.exe: $size bytes"
done

# ---- 3. FAT file system with the core, the programs and STARTUP.TXT --------
# make_fat IMAGE STARTUP_FILE [EXTRA_APP...]
make_fat() {
    local img=$1 startup=$2
    shift 2
    rm -f "$img"
    truncate -s 32M "$img"
    mformat -i "$img" -T 65536 -h 64 -s 32 -v PORTALS ::
    mmd -i "$img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
    mcopy -i "$img" "$OUT/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
    mcopy -i "$img" "$OUT"/apps/*.exe ::/PORTALS/APPS/
    mcopy -i "$img" "$startup" ::/PORTALS/STARTUP.TXT
    for extra in "$@"; do mcopy -i "$img" "$extra" ::/PORTALS/APPS/; done
}

echo "== building images"
make_fat "$OUT/esp.img" tests/STARTUP.TXT
python3 tools/mkgpt.py "$OUT/portals-core.img" "$OUT/esp.img"
echo "   $OUT/portals-core.img: $(stat -c %s "$OUT/portals-core.img") bytes"

# Test variant: runs every test program, then powers off (used by test.sh).
# big.exe (2.5 MB of zeros) checks that files over 2 MB are refused.
head -c $((2560 * 1024)) /dev/zero > "$OUT/big.exe"
make_fat "$OUT/esp-test.img" tests/STARTUP-TEST.TXT "$OUT/big.exe"
python3 tools/mkgpt.py "$OUT/portals-core-test.img" "$OUT/esp-test.img"

if command -v xorriso >/dev/null; then
    rm -rf "$OUT/iso" "$OUT/portals-core.iso"
    mkdir -p "$OUT/iso"
    cp "$OUT/esp.img" "$OUT/iso/efiboot.img"
    xorriso -as mkisofs -quiet -o "$OUT/portals-core.iso" -R -J -V PORTALS_CORE \
        -e efiboot.img -no-emul-boot "$OUT/iso" >/dev/null 2>&1
    rm -rf "$OUT/iso"
    echo "   $OUT/portals-core.iso: $(stat -c %s "$OUT/portals-core.iso") bytes"
else
    echo "   (xorriso not installed: skipping the ISO)"
fi
rm -f "$OUT/esp.img" "$OUT/esp-test.img" "$OUT/big.exe"
echo "== done"
