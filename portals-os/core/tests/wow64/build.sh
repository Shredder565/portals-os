#!/bin/bash
# build.sh OUT: the test programs of tests/apps, tests/dll, tests/compat ... again, for 32-bit Windows (i386), into OUT, and
# the ones that are only about 32-bit programs (this folder). Needs gcc-mingw-w64-i686 and g++-mingw-w64-i686; clang and
# lld for the one with Microsoft's C++ exceptions.
set -e
cd "$(dirname "$0")/../.."
O=$1; mkdir -p "$O/obj" "$O/sys"
CC=${CC32:-i686-w64-mingw32-gcc}; CXX=${CXX32:-i686-w64-mingw32-g++}; DLLTOOL=${DLLTOOL32:-i686-w64-mingw32-dlltool}
newer() { [ "$O/$1" -nt "$2" ] && [ "$O/$1" -nt tests/wow64/build.sh ]; }
LIBS="-lgdi32 -lws2_32 -lmswsock -lpsapi -lsynchronization -lnormaliz -lcomctl32 -lshell32 -lole32 -loleaut32 -ladvapi32 -luuid"
for src in tests/apps/*.c tests/apps/*.cpp tests/net/apps/*.c tests/win32/*.c tests/compat/*.c tests/dll/dllload.c tests/dll/pebwalk.c tests/dll/ntapi.c tests/wow64/*.c tests/wow64/*.cpp; do
    [ -f "$src" ] || continue
    [ "$src" = tests/apps/seh.c ] && continue                      # (GCC's __try1 is made for 64-bit code; msvc/seh32.cpp)
    n=$(basename "${src%.*}")
    newer "$n.exe" "$src" && continue
    case $src in
        *.cpp) "$CXX" -w -O2 -s -static -o "$O/$n.exe" "$src" -lole32 -loleaut32 -luuid ;;
        */tzone.c) "$CC" -w -O2 -s -DNO_IMPLIB -o "$O/$n.exe" "$src" $LIBS ;;           # (its import library lacks a function)
        */g32.c) "$CC" -w -O2 -s -mwindows -o "$O/$n.exe" "$src" $LIBS -lcomdlg32 ;;
        *) "$CC" -w -O2 -s -msse2 -o "$O/$n.exe" "$src" $LIBS ;;
    esac
done
"${CC64:-x86_64-w64-mingw32-gcc}" -w -O2 -s -o "$O/wowtest64.exe" tests/wow64/wowtest.c -lshell32 -luser32
"$CC" -DCA_EXE -w -O2 -s -o "$O/ca32.exe" tests/msi/ca.c                                 # what the installers install
if command -v makensis >/dev/null && [ -d /usr/share/nsis/Stubs ]; then                  # 32-bit NSIS installers
    N="$O/obj/nsis"; rm -rf "$N"; mkdir -p "$N"; cp "$O/ca32.exe" "$N/ca.exe"; cp tests/msi/setup.nsi "$N"
    for i in $(seq 1 40); do printf '%d. You may use this installer to test Portals and for nothing else at all.\r\n' "$i"; done > "$N/license.txt"
    echo "read me" > "$N/readme.txt"; echo extra > "$N/extra.txt"; echo rare > "$N/rare.txt"; head -c 700000 "${CC64_BIG:-build.sh}" > "$N/big.dat"; seq 1 90000 >> "$N/big.dat"
    A=$(cd "$O" && pwd)
    for t in x86-unicode:lzma x86-ansi:zlib x86-unicode:bzip2; do
        [ -f "/usr/share/nsis/Stubs/lzma_solid-${t%:*}" ] || { echo "SKIP NSIS ${t%:*}"; continue; }
        (cd "$N" && makensis -V2 -DOUT="$A/nsis-$(echo "$t" | tr -d : | tr -d -)".exe -DCOMP="${t#*:}" -DX86="${t%:*}" setup.nsi)
    done
else echo "SKIP the NSIS installers (no makensis)"; fi
D=tests/dll
# (with the C++ runtime as DLLs: the i386 one keeps its list of functions in libgcc, so only one shared copy can throw from a DLL into a program)
"$CXX" -O2 -s -shared -o "$O/tdll.dll" $D/tdll.cpp $D/tdll.def -Wl,--out-implib,"$O/obj/libtdll.a"
for r in reloc1 reloc2; do "$CC" -O2 -s -shared -Wl,--image-base=0x62000000 -o "$O/$r.dll" $D/reloc.c; done
"$CC" -O2 -s -shared -Wl,--image-base=0x62000000 -o "$O/sys/sysdll.dll" $D/reloc.c
"$CC" -O2 -s -shared -o "$O/dly.dll" $D/dly.c
"$DLLTOOL" -d $D/dly.def -D dly.dll -y "$O/obj/libdly_delay.a"
"$CC" -O2 -s -shared -o "$O/fwd.dll" $D/fwd.c $D/fwd.def "$O/obj/libdly_delay.a"
"$CXX" -O2 -s -o "$O/dllimp.exe" $D/dllimp.cpp "$O/obj/libtdll.a"
"$CC" -O2 -s -D_UCRT -D__MSVCRT_VERSION__=0xE00 -nodefaultlibs -o "$O/ucrtapp.exe" $D/ucrtapp.c -lmingw32 -lmingwex -lucrt -lgcc -lucrt -lkernel32
"$CXX" -O2 -s -o "$O/cppdll.exe" tests/apps/cppexc.cpp                                  # with the runtime as DLLs
for rt in libstdc++-6.dll libgcc_s_dw2-1.dll libgcc_s_sjlj-1.dll libwinpthread-1.dll; do
    f=$("$CXX" -print-file-name=$rt); [ -f "$f" ] || f=/usr/i686-w64-mingw32/lib/$rt
    [ -f "$f" ] && i686-w64-mingw32-strip -o "$O/$rt" "$f"
done
CLANGXX=${CLANGXX:-clang++}; LLDLINK=${LLDLINK:-lld-link}
if command -v "$CLANGXX" >/dev/null && command -v "$LLDLINK" >/dev/null; then
    M="$O/obj/msvc"; mkdir -p "$M"
    lib() { local dll=$1; shift; { echo "LIBRARY $dll.dll"; echo EXPORTS; printf '%s\n' "$@"; } > "$M/$dll.def"; "$DLLTOOL" -k -d "$M/$dll.def" -l "$M/$dll.lib"; }
    lib vcruntime140 _CxxThrowException@8 __CxxFrameHandler3 _except_handler3 __RTDynamicCast __RTCastToVoid __std_terminate memcpy memset _purecall
    lib ucrtbase printf strcmp malloc free
    lib kernel32 ExitProcess@4 RaiseException@16
    for t in tests/compat/msvceh.cpp tests/wow64/msvc/*.cpp; do
        [ -f "$t" ] || continue
        n=$(basename "${t%.cpp}")
        "$CLANGXX" --target=i686-pc-windows-msvc -O1 -fcxx-exceptions -fexceptions -fms-extensions -fno-builtin -fno-threadsafe-statics -c "$t" -o "$M/$n.obj"
        "$LLDLINK" /nologo /entry:start /subsystem:console /nodefaultlib /safeseh:no /out:"$O/$n.exe" "$M/$n.obj" "$M/vcruntime140.lib" "$M/ucrtbase.lib" "$M/kernel32.lib"
    done
fi
