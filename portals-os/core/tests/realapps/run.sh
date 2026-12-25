#!/usr/bin/env bash
# run.sh - real Windows programs that we did not write (Rust, Go, Haskell, MSVC and mingw C/C++; Python,
# Node.js) on Portals Core in QEMU. The packages come from PyPI, npm and conda-forge on demand, with
# pinned versions and SHA-256 (manifest.txt); they are test subjects only: they are never run on the host and never
# become part of the repository or of an image. SKIP when offline or without the tools. What works and what
# does not: ../../COMPATIBILITY.md.
#   ./build.sh && tests/realapps/run.sh [--only ninja,node] [--keep]
#   REALAPPS_CACHE=dir   where the downloads (390 MB; kept) and logs go, default out/realapps
#   TIMEOUT=seconds      for each of the twelve boots, default 600 (the three of net.py: 2.5 times as long);  QEMU_EXTRA="-enable-kvm -cpu host" ...
set -uo pipefail
cd "$(dirname "$0")/../.."
for t in python3 qemu-system-x86_64 mcopy mkfs.fat zstd; do command -v "$t" >/dev/null || { echo "SKIP real programs: $t is not installed"; exit 0; }; done
[ -f /usr/share/OVMF/OVMF_CODE_4M.fd ] || [ -n "${OVMF_CODE:-}" ] || { echo "SKIP real programs: OVMF is not installed"; exit 0; }
[ -f out/BOOTX64.EFI ] && [ -f out/apps/cmd.exe ] || { echo "run.sh: run ./build.sh first"; exit 1; }
# pip, uv and npm installing packages over HTTPS from a server on this machine: net.py (REALAPPS=programs or REALAPPS=net: only one half)
rc=0
if [ "${REALAPPS:-all}" != net ]; then python3 -I -u tests/realapps/run.py "$@" || rc=1; fi
case " $* " in *" --only"*) [ "${REALAPPS:-all}" = net ] || exit $rc ;; esac
if [ "${REALAPPS:-all}" != programs ]; then python3 -I -u tests/realapps/net.py "$@" || rc=1; fi
exit $rc
