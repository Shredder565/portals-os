#!/usr/bin/env bash
# build.sh - build Portals Core (BOOTX64.EFI), the test programs, and the
# boot images:
#   out/portals-core.img  GPT disk image with one FAT EFI system partition
#   out/portals-core.iso  UEFI-bootable ISO (only if xorriso is installed)
#
# Needs: x86_64-w64-mingw32-gcc and -g++ (mingw-w64), mtools, python3; xorriso optional.
set -euo pipefail
cd "$(dirname "$0")"

CC=${CC:-x86_64-w64-mingw32-gcc}
OUT=out
mkdir -p "$OUT/apps"

CXX=${CXX:-x86_64-w64-mingw32-g++}
for tool in "$CC" "$CXX" mformat mmd mcopy python3; do
    command -v "$tool" >/dev/null || { echo "build.sh: missing $tool (apt-get install mingw-w64 g++-mingw-w64-x86-64 mtools python3)"; exit 1; }
done

# ---- 1. portals.dll: the user-mode half of kernel32/msvcrt/ntdll ----------
# Freestanding DLL (no imports); every process gets it mapped at
# 0x7FF000000000. It keeps its unwind tables (.pdata/.xdata): structured
# exception handling walks through its frames too. Embedded in the core.
UFLAGS=(-std=gnu11 -O2 -Wall -Wextra -ffreestanding -fno-builtin -nostdlib -DPORTALS_USER_BUILD
        -fno-stack-protector -fno-stack-check -mno-stack-arg-probe
        -fno-tree-loop-distribute-patterns -fno-strict-aliasing -fno-math-errno)
echo "== building portals.dll (user mode)"
rm -rf "$OUT/obj"; mkdir -p "$OUT/obj"
# compile_group KIND DIR FLAGS...: compile every .c under DIR into objects
# (added to GROUP_OBJS). Code of the other parts of Portals that does not
# compile right now (someone is in the middle of a change) is left out with
# a warning, so the core always builds; STRICT_EXTERNAL=1 makes it an error.
compile_group() {
    local kind=$1 g=$2; shift 2
    local files=($(find "$g" -name '*.c' | sort)) objs=() ok=1
    [ ${#files[@]} -gt 0 ] || return 0
    local od="$OUT/obj/$kind-$(echo "$g" | tr / _)"; mkdir -p "$od"
    for f in "${files[@]}"; do
        local o="$od/$(basename "${f%.c}").o"
        if ! "$CC" "$@" -I"$g" -I"$(dirname "$g")" -c -o "$o" "$f" 2>"$od/errors.txt"; then ok=0; break; fi
        objs+=("$o")
    done
    if [ $ok = 1 ]; then GROUP_OBJS+=("${objs[@]}"); echo "   + $g (${#files[@]} files)"
    elif [ "${STRICT_EXTERNAL:-0}" = 1 ]; then cat "$od/errors.txt"; exit 1
    else echo "   ! $g does not compile right now; left out ($(grep -m1 -o 'error: .*' "$od/errors.txt" | cut -c1-90))"; fi
}
GROUP_OBJS=()
for d in win32/*/user; do [ -d "$d" ] && compile_group user "$d" "${UFLAGS[@]}" -Isrc/user; done
USER_OBJS=("${GROUP_OBJS[@]}")
link_dll() {
    "$CC" "${UFLAGS[@]}" -shared -Wl,--image-base=0x7FF000000000 -Wl,-e,ldr_start -Wl,--dynamicbase -s \
        -o "$OUT/portals.dll" src/user/*.c src/user/sys.S src/fmt.c src/libc.c "$@"
}
if ! link_dll "${USER_OBJS[@]}" 2>"$OUT/obj/dll-errors.txt"; then
    if [ ${#USER_OBJS[@]} -gt 0 ] && [ "${STRICT_EXTERNAL:-0}" != 1 ]; then
        echo "   ! linking portals.dll with win32/*/user failed; without them"
        link_dll
    else cat "$OUT/obj/dll-errors.txt"; exit 1; fi
fi
if x86_64-w64-mingw32-objdump -p "$OUT/portals.dll" 2>/dev/null | grep -q "DLL Name"; then
    echo "   portals.dll must not import anything"; exit 1
fi
echo "   $OUT/portals.dll: $(stat -c %s "$OUT/portals.dll") bytes"

# ---- 2. the core: a freestanding PE32+ EFI application --------------------
# It starts as a UEFI application (boot.c), leaves boot services and then
# runs as its own kernel. -mgeneral-regs-only is not used: interrupt entry
# saves the SSE state (arch.S) and threads have their own FPU state, so the
# C code may use SSE freely. Kernel-side code of other parts of Portals
# (drivers/, fs/, win32/*/kernel/) is compiled in as well (see src/kapi.h).
CFLAGS=(-std=gnu11 -O2 -Wall -Wextra -ffreestanding -fno-builtin -nostdlib
        -fno-stack-protector -fno-stack-check -mno-stack-arg-probe -mno-red-zone
        -fno-asynchronous-unwind-tables -fno-tree-loop-distribute-patterns
        -fno-strict-aliasing -fno-math-errno -Isrc)
LDFLAGS=(-nostdlib -Wl,--subsystem,10 -e efi_main -Wl,--dynamicbase -s -Wl,-Map,$OUT/core.map)

echo "== building core"
CORE_SRC=(src/*.c src/arch.S src/ulib_blob.S)
GROUP_OBJS=()
for d in drivers/* fs win32/*/kernel; do [ -d "$d" ] && compile_group kernel "$d" "${CFLAGS[@]}"; done
EXT_OBJS=("${GROUP_OBJS[@]}")
link_core() {
    "$CC" "${CFLAGS[@]}" -DULIB_PATH="\"$OUT/portals.dll\"" "${LDFLAGS[@]}" -o "$OUT/BOOTX64.EFI" "${CORE_SRC[@]}" "$@"
}
if ! link_core "${EXT_OBJS[@]}" 2>"$OUT/obj/link-errors.txt"; then
    if [ ${#EXT_OBJS[@]} -gt 0 ] && [ "${STRICT_EXTERNAL:-0}" != 1 ]; then
        echo "   ! linking with drivers/fs/win32 failed ($(grep -m1 -o 'undefined reference.*\|multiple definition.*' "$OUT/obj/link-errors.txt" | cut -c1-90)); core alone"
        link_core
    else cat "$OUT/obj/link-errors.txt"; exit 1; fi
fi
echo "   $OUT/BOOTX64.EFI: $(stat -c %s "$OUT/BOOTX64.EFI") bytes (portals.dll included)"

# ---- 3. test programs: ordinary mingw-w64 console programs (msvcrt) -------
echo "== building test programs"
for src in tests/apps/*.c tests/apps/*.cpp tests/net/apps/*.c; do
    [ -f "$src" ] || continue
    name=$(basename "${src%.*}")
    case "$src" in
        *.cpp) "$CXX" -O2 -s -static -o "$OUT/apps/$name.exe" "$src" ;;   # C++ runtime linked in
        *)     "$CC" -O2 -s -o "$OUT/apps/$name.exe" "$src" -lws2_32 ;;
    esac
    size=$(stat -c %s "$OUT/apps/$name.exe")
    if [ "$size" -ge $((2 * 1024 * 1024)) ]; then
        echo "   $name.exe is $size bytes: over the 2 MB limit"; exit 1
    fi
    echo "   $name.exe: $size bytes"
done

# ---- 4. FAT file system with the core, the programs and STARTUP.TXT --------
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
