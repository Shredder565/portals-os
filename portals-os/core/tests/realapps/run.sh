#!/usr/bin/env bash
# run.sh - real Windows programs that we did not write (Rust, Go, Haskell, MSVC and mingw C/C++; Python,
# Node.js) on Portals Core in QEMU. The packages come from PyPI, npm and conda-forge on demand, with
# pinned versions and SHA-256 (manifest.txt); they are test subjects only: they are never run on the host and never
# become part of the repository or of an image. SKIP when offline or without the tools. What works and what
# does not: ../../COMPATIBILITY.md.
#   ./build.sh && tests/realapps/run.sh [--only ninja,node] [--keep]
#   REALAPPS_CACHE=dir   where the downloads (135 MB; kept) and logs go, default out/realapps
#   TIMEOUT=seconds      for each of the five boots, default 600;  QEMU_EXTRA="-enable-kvm -cpu host" ...
set -uo pipefail
cd "$(dirname "$0")/../.."
for t in python3 qemu-system-x86_64 mcopy mkfs.fat zstd; do command -v "$t" >/dev/null || { echo "SKIP real programs: $t is not installed"; exit 0; }; done
[ -f /usr/share/OVMF/OVMF_CODE_4M.fd ] || [ -n "${OVMF_CODE:-}" ] || { echo "SKIP real programs: OVMF is not installed"; exit 0; }
[ -f out/BOOTX64.EFI ] && [ -f out/apps/cmd.exe ] || { echo "run.sh: run ./build.sh first"; exit 1; }
exec python3 -I -u tests/realapps/run.py "$@"
