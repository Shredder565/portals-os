#!/usr/bin/env bash
# wow64.sh OUT [-g] - what 32-bit programs need: OUT/syswow64/ (C:\PORTALS\SYSWOW64).
#   portals32.dll   the user-mode library (portals.dll) compiled for i386, from the same sources
#   dwrite, d2d1, windowscodecs, msi, msiexec.exe, regsvr32.exe  the DLLs and tools of ours that are files
# Not there: opengl32, d3d9, d3d11, dxgi (their shader compiler makes 64-bit code).
# -g: instead, OUT/wow64g/portals32g.dll with types and symbols, for tests/wow64/abi.py.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=$1; G=${2:-}
CC=${CC32:-i686-w64-mingw32-gcc}; CXX=${CXX32:-i686-w64-mingw32-g++}
S="$OUT/syswow64"; O="$OUT/obj/wow64${G:+g}"
OPT=(-O2); [ -n "$G" ] && OPT=(-g -O1 -fno-inline -fno-ipa-sra -fno-ipa-cp)
# i386 code of Windows keeps the stack aligned to 4 bytes only: our functions align it themselves where they need more (SSE)
FLAGS=(-std=gnu11 "${OPT[@]}" -Wall -Wextra -Wno-comment -Wno-int-to-pointer-cast -ffreestanding -fno-builtin -nostdlib -DPORTALS_USER_BUILD
       -DPORTALS_H264="${PORTALS_H264:-1}" -fno-stack-protector -fno-stack-check -mno-stack-arg-probe -fno-tree-loop-distribute-patterns
       -fno-strict-aliasing -fno-math-errno -march=i686 -msse2 -mincoming-stack-boundary=2)
rm -rf "$O"; mkdir -p "$O"
files() { printf '%s\n' src/user/*.c src/user/sys32.S src/fmt.c src/libc.c src/secutil.c; find win32/*/user -name '*.c' | sort; }
export CC; export FLAGSTR="${FLAGS[*]}" O
if ! files | xargs -P "$(nproc)" -I{} bash -c 'f={}; d=.; case $f in win32/*) d=$(echo "$f" | cut -d/ -f1-3);; esac
        $CC $FLAGSTR -I. -Isrc/user -I"$d" -I"$(dirname "$d")" -c -o "$O/$(echo "$f" | tr / _).o" "$f" 2>"$O/$(echo "$f" | tr / _).log" || { cat "$O/$(echo "$f" | tr / _).log"; exit 255; }'; then
    echo "   ! portals32.dll does not compile"; exit 1
fi
link() { "$CC" "${FLAGS[@]}" -shared -Wl,--image-base=0x77000000 -Wl,-e,_ldr_start@8 -Wl,--disable-dynamicbase -Wl,--disable-runtime-pseudo-reloc "$@" "$O"/*.o -lgcc; }
if [ -n "$G" ]; then mkdir -p "$OUT/wow64g"; link -o "$OUT/wow64g/portals32g.dll"; exit 0; fi
rm -rf "$S"; mkdir -p "$S"
link -s -o "$S/portals32.dll"
if i686-w64-mingw32-objdump -p "$S/portals32.dll" 2>/dev/null | grep -q "DLL Name"; then echo "   portals32.dll must not import anything"; exit 1; fi
"$CC" -O2 -s -municode -o "$S/regsvr32.exe" win32/ole32/apps/regsvr32.c -lole32
if [ -f win32/dwrite/dwrite.cpp ]; then
    CXXDLL=(-std=gnu++17 -O2 -msse2 -Wall -Wextra -Wno-overloaded-virtual -Wno-cast-function-type -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-lifetime-dse
            -shared -static-libgcc -static-libstdc++ -s -Wl,--enable-stdcall-fixup -Wl,--kill-at)
    "$CC" -std=gnu11 -O2 -msse2 -c -o "$O/shaping.o" win32/dwrite/shaping.c
    "$CXX" "${CXXDLL[@]}" -o "$S/dwrite.dll" win32/dwrite/dwrite.cpp "$O/shaping.o" win32/dwrite/dwrite.def -lgdi32 -luser32
    "$CXX" "${CXXDLL[@]}" -o "$S/d2d1.dll" win32/d2d1/d2d1.cpp win32/d2d1/d2d1.def -ldwrite -lgdi32 -luser32
    for f in win32/wincodec/codecs.c win32/gui/user/png.c win32/mf/user/jpegdec.c net/http/inflate.c; do "$CC" -std=gnu11 -O2 -msse2 -DPORTALS_PLAIN_DLL -c -o "$O/wic-$(basename "$f" .c).o2" "$f"; done
    "$CXX" "${CXXDLL[@]}" -o "$S/windowscodecs.dll" win32/wincodec/wincodec.cpp "$O"/wic-*.o2 win32/wincodec/windowscodecs.def -lgdi32 -luser32
fi
"$CC" -std=gnu11 -O2 -s -Wall -Wextra -shared -static-libgcc -Wl,--enable-stdcall-fixup -Wl,--kill-at -o "$S/msi.dll" win32/msi/*.c win32/msi/msi.def -lshell32 -lole32 -loleaut32 -luuid -lcomctl32 -ladvapi32 -lgdi32 -luser32
"$CC" -O2 -s -Wall -Wextra -municode -mwindows -o "$S/msiexec.exe" apps/msiexec/msiexec.c -lmsi -lshell32 -luser32
echo "   $S: $(ls "$S" | wc -l) files, $(cat "$S"/* | wc -c) bytes (portals32.dll $(stat -c %s "$S/portals32.dll"))"
