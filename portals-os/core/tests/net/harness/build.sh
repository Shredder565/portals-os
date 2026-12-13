#!/usr/bin/env bash
# build.sh [OUTDIR] - build the network test harness image (tests only):
# harness.c + core/drivers/net + core/net, as one UEFI program, on a GPT
# disk image: OUTDIR/net-harness.img (default OUTDIR: /tmp/net-build).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
CORE=$(cd "$HERE/../../.." && pwd)
OUT=${1:-/tmp/net-build}
CC=${CC:-x86_64-w64-mingw32-gcc}
mkdir -p "$OUT"

CFLAGS=(-std=gnu11 -O2 -Wall -Wextra -ffreestanding -fno-builtin -nostdlib
        -fno-stack-protector -fno-stack-check -mno-stack-arg-probe -mno-red-zone
        -fno-asynchronous-unwind-tables -fno-tree-loop-distribute-patterns
        -fno-strict-aliasing -Wno-comment)
# exactly what the kernel build takes: every .c under core/drivers/net (netstack.c pulls in core/net)
SRCS=("$HERE/harness.c" "$CORE"/drivers/net/*.c)
"$CC" "${CFLAGS[@]}" -nostdlib -Wl,--subsystem,10 -e efi_main -s -o "$OUT/BOOTX64.EFI" "${SRCS[@]}"
echo "net harness: $OUT/BOOTX64.EFI $(stat -c %s "$OUT/BOOTX64.EFI") bytes"

rm -f "$OUT/esp.img"
truncate -s 16M "$OUT/esp.img"
mformat -i "$OUT/esp.img" -h 64 -s 32 -v NETTEST ::
mmd -i "$OUT/esp.img" ::/EFI ::/EFI/BOOT
mcopy -i "$OUT/esp.img" "$OUT/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
python3 "$CORE/tools/mkgpt.py" "$OUT/net-harness.img" "$OUT/esp.img"
rm -f "$OUT/esp.img"
