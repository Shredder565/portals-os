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
        -fno-tree-loop-distribute-patterns -fno-strict-aliasing -fno-math-errno
        -DPORTALS_H264="${PORTALS_H264:-1}")     # PORTALS_H264=0 ./build.sh: without the H.264 and AAC decoders (patents: win32/mf/README.md)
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
        -o "$OUT/portals.dll" src/user/*.c src/user/sys.S src/fmt.c src/libc.c src/secutil.c "$@"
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

# ---- 1b. portals32.dll: the same sources for 32-bit programs (WoW64, README "32-bit programs") ----
# C:\PORTALS\SYSWOW64: with it the DLLs of ours that are files. Optional: without the i386 compilers 32-bit programs do not run.
CC32=${CC32:-i686-w64-mingw32-gcc}; CXX32=${CXX32:-i686-w64-mingw32-g++}
if [ "${WOW64:-1}" = 1 ] && command -v "$CC32" >/dev/null && command -v "$CXX32" >/dev/null; then
    echo "== building portals32.dll and C:\\PORTALS\\SYSWOW64"
    tools/wow64.sh "$OUT"
else
    rm -rf "$OUT/syswow64"
    echo "   ! no 32-bit programs: $CC32, $CXX32 missing (apt-get install gcc-mingw-w64-i686 g++-mingw-w64-i686)"
fi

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
[ -z "${TEST_HIGH_FB:-}" ] || CFLAGS+=(-DTEST_HIGH_FB)  # for tests: see mm_init in src/mm.c
[ -z "${KHEAP_JUNK:-}" ] || CFLAGS+=(-DKHEAP_JUNK)      # for tests: see kmalloc in src/mm.c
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
for src in tests/apps/*.c tests/apps/*.cpp tests/net/apps/*.c tests/win32/*.c; do
    [ -f "$src" ] || continue
    name=$(basename "${src%.*}")
    case "$src" in
        *.cpp) "$CXX" -O2 -s -static -o "$OUT/apps/$name.exe" "$src" ;;   # C++ runtime linked in
        *)     "$CC" -O2 -s -o "$OUT/apps/$name.exe" "$src" -lws2_32 ;;
    esac
    echo "   $name.exe: $(stat -c %s "$OUT/apps/$name.exe") bytes"
done

# ---- 3a. tools that belong to the win32 DLLs (win32/*/apps): e.g. regsvr32 --
for src in win32/*/apps/*.c; do
    [ -f "$src" ] || continue
    name=$(basename "${src%.c}")
    "$CC" -O2 -s -municode -o "$OUT/apps/$name.exe" "$src"
    echo "   $name.exe: $(stat -c %s "$OUT/apps/$name.exe") bytes"
done

# ---- 3b. milestone 4: real DLLs and the NT API (tests/dll) -----------------
# DLLs built with mingw-w64 like any Windows DLL; the programs find them in
# their own folder (\PORTALS\APPS) or in C:\PORTALS\SYSTEM.
echo "== building DLL tests"
D=tests/dll; DO="$OUT/obj/dll"
mkdir -p "$DO" "$OUT/system"
rm -f "$OUT"/apps/*.dll "$OUT"/system/*.dll
DLLTOOL=${DLLTOOL:-x86_64-w64-mingw32-dlltool}
"$CXX" -O2 -s -shared -static-libgcc -static-libstdc++ -o "$OUT/apps/tdll.dll" $D/tdll.cpp $D/tdll.def -Wl,--out-implib,"$DO/libtdll.a"
for r in reloc1 reloc2; do      # the same preferred base: the second one is relocated
    "$CC" -O2 -s -shared -Wl,--image-base=0x7E0000000 -o "$OUT/apps/$r.dll" $D/reloc.c
done
"$CC" -O2 -s -shared -Wl,--image-base=0x7E0000000 -o "$OUT/system/sysdll.dll" $D/reloc.c
"$CC" -O2 -s -shared -o "$OUT/apps/dly.dll" $D/dly.c
"$DLLTOOL" -d $D/dly.def -D dly.dll -y "$DO/libdly_delay.a"            # delay-load import library
"$CC" -O2 -s -shared -o "$OUT/apps/fwd.dll" $D/fwd.c $D/fwd.def "$DO/libdly_delay.a"
"$CXX" -O2 -s -static -o "$OUT/apps/dllimp.exe" $D/dllimp.cpp "$DO/libtdll.a"
# The C++ test again, against the real mingw-w64 runtime DLLs (libstdc++-6.dll
# is over 2 MB: it is read through the file system, not the RAM disk).
"$CXX" -O2 -s -o "$OUT/apps/cppdll.exe" tests/apps/cppexc.cpp
for rt in libstdc++-6.dll libgcc_s_seh-1.dll; do
    x86_64-w64-mingw32-strip -o "$OUT/apps/$rt" "$("$CXX" -print-file-name=$rt)"
done
for t in dllload pebwalk ntapi; do
    "$CC" -O2 -s -o "$OUT/apps/$t.exe" $D/$t.c
done
# A program built for the Universal CRT (ucrtbase / api-ms-win-crt-*), like
# x86_64-w64-mingw32ucrt-gcc or MSVC produce. Ubuntu has no ucrt mingw
# toolchain package, so without x86_64-w64-mingw32ucrt-gcc the same
# compiler links against mingw-w64's libucrt.a with the UCRT headers mode.
UCRTCC=${UCRTCC:-x86_64-w64-mingw32ucrt-gcc}
if command -v "$UCRTCC" >/dev/null; then
    "$UCRTCC" -O2 -s -o "$OUT/apps/ucrtapp.exe" $D/ucrtapp.c
else
    "$CC" -O2 -s -D_UCRT -D__MSVCRT_VERSION__=0xE00 -nodefaultlibs -o "$OUT/apps/ucrtapp.exe" $D/ucrtapp.c \
        -lmingw32 -lmingwex -lucrt -lgcc -lucrt -lkernel32
fi
# ---- 3b'. what real Windows programs rely on (tests/compat): pipes and completion ports, jobs, thread contexts,
# thread pools, fibers, AVX state, sockets as handles, the command interpreter ...
echo "== building the compatibility tests"
for src in tests/compat/*.c; do
    name=$(basename "${src%.c}")
    "$CC" -O2 -s -o "$OUT/apps/$name.exe" "$src" -lgdi32 -lws2_32 -lmswsock -lpsapi -lsynchronization -lnormaliz -lcomctl32 -lshell32 -lole32
    echo "   $name.exe: $(stat -c %s "$OUT/apps/$name.exe") bytes"
done
cp tests/compat/cmdtest.cmd tests/compat/cmdtest2.cmd "$OUT/apps/"
# C++ exceptions the way Microsoft's compiler does them need clang and lld-link (optional: without them the test is left out)
rm -f "$OUT/apps/msvceh.exe"
CLANGXX=${CLANGXX:-clang++}; LLDLINK=${LLDLINK:-lld-link}
if command -v "$CLANGXX" >/dev/null && command -v "$LLDLINK" >/dev/null; then
    MO="$OUT/obj/msvceh"; mkdir -p "$MO"
    msvc_lib() { local dll=$1; shift; { echo "LIBRARY $dll.dll"; echo EXPORTS; printf '%s\n' "$@"; } > "$MO/$dll.def"; "$DLLTOOL" -d "$MO/$dll.def" -l "$MO/$dll.lib"; }
    msvc_lib vcruntime140 _CxxThrowException __CxxFrameHandler3 __C_specific_handler __RTDynamicCast __RTCastToVoid __std_terminate memcpy memset _purecall
    msvc_lib ucrtbase printf strcmp malloc free
    msvc_lib kernel32 ExitProcess RaiseException
    if "$CLANGXX" --target=x86_64-pc-windows-msvc -O1 -fcxx-exceptions -fexceptions -fms-extensions -fno-builtin -fno-threadsafe-statics -c tests/compat/msvceh.cpp -o "$MO/msvceh.obj" &&
       "$LLDLINK" /nologo /entry:start /subsystem:console /nodefaultlib /out:"$OUT/apps/msvceh.exe" "$MO/msvceh.obj" "$MO/vcruntime140.lib" "$MO/ucrtbase.lib" "$MO/kernel32.lib"; then
        echo "   msvceh.exe: $(stat -c %s "$OUT/apps/msvceh.exe") bytes"
    else rm -f "$OUT/apps/msvceh.exe"; echo "   msvceh.exe: left out"; fi
fi

# ---- 3c. OpenGL (win32/opengl): opengl32.dll and glu32.dll in C:\PORTALS\SYSTEM ----
# An ordinary mingw-w64 DLL (imports kernel32/user32/gdi32/msvcrt of portals.dll):
# the GL front end, the GLSL compiler and the software rasteriser; gdi32's
# ChoosePixelFormat/SetPixelFormat/SwapBuffers forward to it (win32/gui/user/gdi32.c).
GLO="$OUT/obj/opengl"; mkdir -p "$GLO"
WGL_EXPORTS="wglChoosePixelFormat wglCopyContext wglCreateContext wglCreateLayerContext wglDeleteContext wglDescribeLayerPlane
    wglDescribePixelFormat wglGetCurrentContext wglGetCurrentDC wglGetLayerPaletteEntries wglGetPixelFormat wglGetProcAddress
    wglMakeCurrent wglRealizeLayerPalette wglSetLayerPaletteEntries wglSetPixelFormat wglShareLists wglSwapBuffers
    wglSwapLayerBuffers wglUseFontBitmapsA wglUseFontBitmapsW"
GLFLAGS=(-std=gnu11 -O3 -msse2 -fno-math-errno -fno-strict-aliasing -fno-trapping-math -Wall -Wno-clobbered -Wno-attributes -Iwin32/opengl/src -I"$GLO")
if python3 win32/opengl/tools/mkexports.py win32/opengl/src "$GLO" $WGL_EXPORTS &&
   "$CC" "${GLFLAGS[@]}" -shared -static-libgcc -s -o "$OUT/system/opengl32.dll" win32/opengl/src/*.c win32/opengl/wgl/wgl.c \
        "$GLO/opengl32.def" -Wl,--out-implib,"$GLO/libopengl32.a" -lgdi32 -luser32 2>"$GLO/errors.txt" &&
   "$CC" "${GLFLAGS[@]}" -shared -static-libgcc -s -o "$OUT/system/glu32.dll" win32/opengl/glu/glu.c win32/opengl/glu/glu32.def \
        -Wl,--out-implib,"$GLO/libglu32.a" "$GLO/libopengl32.a" 2>>"$GLO/errors.txt"; then :
elif [ "${STRICT_EXTERNAL:-0}" = 1 ]; then cat "$GLO/errors.txt"; exit 1
else echo "   ! win32/opengl does not compile right now; left out ($(grep -m1 -o 'error: .*' "$GLO/errors.txt" | cut -c1-90))"; rm -f "$OUT/system/opengl32.dll" "$OUT/system/glu32.dll"; fi
# ---- 3c'. Direct3D (win32/d3d9, win32/d3d11, win32/dxgi): d3d9.dll, d3d11.dll and dxgi.dll in C:\PORTALS\SYSTEM ----
# Front ends on the same pipeline as opengl32.dll (win32/opengl/src: shader IR, driver interface, software
# rasteriser with its JIT). Each DLL links its own copy of that pipeline for now.
D3DO="$OUT/obj/d3d"; mkdir -p "$D3DO"
PGLCORE=(win32/opengl/src/sw_drv.c win32/opengl/src/sw_exec.c win32/opengl/src/sw_jit.c win32/opengl/src/sw_tex.c win32/opengl/src/glsl_pp.c
         win32/opengl/src/glsl_parse.c win32/opengl/src/glsl_gen.c win32/opengl/src/ir_build.c win32/opengl/src/pgl_util.c win32/opengl/src/plat_win32.c
         win32/opengl/src/gen9_sys.c win32/opengl/src/gen9_drv.c win32/opengl/src/gen9_comp.c win32/opengl/src/gen9_tile.c)
D3DFLAGS=(-std=gnu11 -O3 -msse2 -fno-math-errno -fno-strict-aliasing -fno-trapping-math -Wall -Wno-clobbered -Wno-attributes -Iwin32/opengl/src -Iwin32/d3d9 -Iwin32/d3d11 -Iwin32/dxgi)
d3d_dll() {     # NAME SOURCES... -- LIBS...
    local name=$1; shift
    local srcs=() libs=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do srcs+=("$1"); shift; done
    [ $# -gt 0 ] && shift
    libs=("$@")
    if "$CC" "${D3DFLAGS[@]}" -shared -static-libgcc -s -o "$OUT/system/$name.dll" "${srcs[@]}" -Wl,--out-implib,"$D3DO/lib$name.a" -L"$D3DO" "${libs[@]}" 2>"$D3DO/$name-errors.txt"; then :
    elif [ "${STRICT_EXTERNAL:-0}" = 1 ]; then cat "$D3DO/$name-errors.txt"; exit 1
    else echo "   ! $name.dll does not compile right now; left out ($(grep -m1 -o 'error: .*' "$D3DO/$name-errors.txt" | cut -c1-90))"; rm -f "$OUT/system/$name.dll"; fi
}
[ -f win32/d3d9/d3d9.def ] && d3d_dll d3d9 win32/d3d9/*.c "${PGLCORE[@]}" win32/d3d9/d3d9.def -- -lgdi32 -luser32 -ldxguid -luuid
# d3d11.dll holds the device, the context and the DXGI objects (win32/dxgi/dxgi_impl.c); dxgi.dll's entry points forward to it
[ -f win32/d3d11/d3d11.def ] && d3d_dll d3d11 win32/d3d11/*.c win32/dxgi/dxgi_impl.c "${PGLCORE[@]}" win32/d3d11/d3d11.def -- -lgdi32 -luser32 -ldxguid -luuid
[ -f win32/dxgi/dxgi.def ] && d3d_dll dxgi win32/dxgi/dxgi_dll.c win32/dxgi/dxgi.def -- -ldxguid -luuid
# ---- 3d. DirectWrite, Direct2D and WIC (C++): dwrite.dll (win32/dwrite), d2d1.dll (win32/d2d1), windowscodecs.dll (win32/wincodec) in C:\PORTALS\SYSTEM ----
CXX=${CXX:-${CC%gcc}g++}
CXXDLL=(-std=gnu++17 -O2 -Wall -Wextra -Wno-overloaded-virtual -Wno-cast-function-type -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-lifetime-dse -shared -static-libgcc -static-libstdc++ -s)
if [ -f win32/dwrite/dwrite.cpp ] && command -v "$CXX" >/dev/null; then
    D2O="$OUT/obj/d2d"; mkdir -p "$D2O"
    cxx_dll() {     # NAME WHERE SOURCES_AND_LIBS...
        local name=$1 where=$2; shift 2
        if "$CXX" "${CXXDLL[@]}" -o "$OUT/system/$name.dll" "$@" 2>>"$D2O/$name-errors.txt"; then :
        elif [ "${STRICT_EXTERNAL:-0}" = 1 ]; then cat "$D2O/$name-errors.txt"; exit 1
        else echo "   ! $where does not compile right now; left out ($(grep -m1 -o 'error: .*' "$D2O/$name-errors.txt" | cut -c1-90))"; rm -f "$OUT/system/$name.dll"; fi
    }
    rm -f "$D2O"/*-errors.txt "$D2O"/*.o
    "$CC" -std=gnu11 -O2 -c -o "$D2O/shaping.o" win32/dwrite/shaping.c 2>"$D2O/dwrite-errors.txt" || true      # the shaper of win32/gui/font
    cxx_dll dwrite win32/dwrite win32/dwrite/dwrite.cpp "$D2O/shaping.o" win32/dwrite/dwrite.def -lgdi32 -luser32
    [ -f win32/d2d1/d2d1.def ] && cxx_dll d2d1 win32/d2d1 win32/d2d1/d2d1.cpp win32/d2d1/d2d1.def -ldwrite -lgdi32 -luser32
    if [ -f win32/wincodec/windowscodecs.def ]; then          # with the PNG and JPEG readers of win32/gui and win32/mf
        for f in win32/wincodec/codecs.c win32/gui/user/png.c win32/mf/user/jpegdec.c net/http/inflate.c; do "$CC" -std=gnu11 -O2 -DPORTALS_PLAIN_DLL -c -o "$D2O/wic-$(basename "$f" .c).o" "$f" 2>>"$D2O/windowscodecs-errors.txt" || true; done
        cxx_dll windowscodecs win32/wincodec win32/wincodec/wincodec.cpp "$D2O"/wic-*.o win32/wincodec/windowscodecs.def -lgdi32 -luser32
    fi
else echo "   ! no C++ compiler for Windows ($CXX): dwrite.dll, d2d1.dll and windowscodecs.dll left out"; fi
# ---- 3e. Windows Installer (win32/msi): msi.dll and msiexec.exe in C:\PORTALS\SYSTEM ----
if [ -f win32/msi/msi.def ]; then
    "$CC" -std=gnu11 -O2 -s -Wall -Wextra -shared -static-libgcc -o "$OUT/system/msi.dll" win32/msi/*.c win32/msi/msi.def -lshell32 -lole32 -loleaut32 -luuid -lcomctl32 -ladvapi32 -lgdi32 -luser32
    "$CC" -O2 -s -Wall -Wextra -municode -mwindows -o "$OUT/system/msiexec.exe" apps/msiexec/msiexec.c -lmsi -lshell32 -luser32
fi
for f in "$OUT"/apps/*.dll "$OUT"/system/*.dll; do echo "   $(basename "$f"): $(stat -c %s "$f") bytes"; done
# TLS trust anchors (crypt32 Root store): Mozilla's CA list -> C:\PORTALS\SYSTEM\certs.pem
net/tls/mkroots.sh "$OUT/system/certs.pem" || true

# ---- 3d. the Portals desktop (apps/): Win32 programs of ours, plain mingw-w64 ------------
# explorer.exe (the file manager; started first it is also the shell: desktop icons, taskbar,
# Start menu, Alt+Tab) goes to C:\PORTALS\SYSTEM (the "desktop" command starts it: registry
# Winlogon\Shell); settings.exe, taskmgr.exe, notepad.exe, terminal.exe (the console window),
# run.exe (Win+R) and cmd.exe (the terminal's command interpreter) to C:\PORTALS\APPS.
# Each links apps/common (drawing, theme, icons). No third-party libraries.
echo "== building the desktop programs (apps/)"
APFLAGS=(-O2 -s -Wall -Wextra -fno-math-errno -Iapps/common)
APLIBS=(-lshell32 -lshlwapi -lole32 -luuid -lcomctl32 -lcomdlg32 -lnetapi32 -lpowrprof -liphlpapi -ladvapi32 -lgdi32 -luser32)
rm -f "$OUT/system/explorer.exe"
for p in explorer settings taskmgr notepad terminal run setup; do
    ls apps/$p/*.c >/dev/null 2>&1 || continue
    dest="$OUT/apps/$p.exe"; [ "$p" = explorer ] && dest="$OUT/system/$p.exe"; [ "$p" = setup ] && dest="$OUT/apps/portals-setup.exe"
    "$CC" "${APFLAGS[@]}" -mwindows -o "$dest" apps/$p/*.c apps/common/*.c "${APLIBS[@]}"
    size=$(stat -c %s "$dest")
    [ "$size" -lt $((2 * 1024 * 1024)) ] || { echo "   $p.exe is $size bytes: our own desktop programs stay under 2 MB (README: Size rule)"; exit 1; }
    echo "   $p.exe: $size bytes"
done
# the web engine (web/: a library without any system calls of its own, out/obj/web/libweb.a) and the browser on top of it
WEBO="$OUT/obj/web"
rm -rf "$WEBO"; mkdir -p "$WEBO"
python3 web/tools/mkjs.py                                  # prelude.js -> prelude.h
WEBFLAGS=(-std=gnu11 -O2 -Wall -Wextra -Wno-trigraphs -Wno-format-truncation -D__USE_MINGW_ANSI_STDIO=1 -DWIN32_LEAN_AND_MEAN)
for src in web/*.c; do "$CC" "${WEBFLAGS[@]}" -c "$src" -o "$WEBO/$(basename "${src%.c}").o"; done
"$CC" "${WEBFLAGS[@]}" -DPNG_HOST_TEST -Itests/gui -c win32/gui/user/png.c -o "$WEBO/png.o"            # (PNG_HOST_TEST: with malloc, nothing of the GUI)
"$CC" "${WEBFLAGS[@]}" -DPORTALS_WEB_BUILD -c win32/mf/user/jpegdec.c -o "$WEBO/jpegdec.o"
"$CC" "${WEBFLAGS[@]}" -c net/http/inflate.c -o "$WEBO/inflate.o"
"${CC%gcc}ar" rcs "$WEBO/libweb.a" "$WEBO"/*.o
"$CC" "${APFLAGS[@]}" -Wno-format-truncation -D__USE_MINGW_ANSI_STDIO=1 -municode -mwindows -o "$OUT/apps/dimensions.exe" apps/dimensions/*.c apps/common/*.c "$WEBO/libweb.a" -Wl,--stack,16777216 -lwinhttp "${APLIBS[@]}"
size=$(stat -c %s "$OUT/apps/dimensions.exe")
[ "$size" -lt $((2 * 1024 * 1024)) ] || { echo "   dimensions.exe is $size bytes: our own desktop programs stay under 2 MB (README: Size rule)"; exit 1; }
echo "   dimensions.exe: $size bytes"
"$CC" -O2 -s -Wall -Wextra -o "$OUT/apps/cmd.exe" apps/terminal/cmd/cmd.c
echo "   cmd.exe: $(stat -c %s "$OUT/apps/cmd.exe") bytes"

# the Portals Boot Manager, for portals-setup.exe to install: C:\PORTALS\SYSTEM\portalsboot.efi
if [ -x ../bootmgr/build.sh ]; then ../bootmgr/build.sh >/dev/null; cp ../bootmgr/out/portalsboot.efi "$OUT/system/portalsboot.efi"
elif [ ! -f "$OUT/system/portalsboot.efi" ]; then echo "   (no ../bootmgr: portals-setup.exe cannot install a boot manager)"; fi

# ---- 4. FAT file system with the core, the programs and STARTUP.TXT --------
# make_fat IMAGE STARTUP_FILE [EXTRA_APP...]
make_fat() {
    local img=$1 startup=$2
    shift 2
    rm -f "$img"
    truncate -s 48M "$img"
    mformat -i "$img" -T 98304 -h 64 -s 32 -v PORTALS ::
    mmd -i "$img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS ::/PORTALS/SYSTEM
    mcopy -i "$img" "$OUT/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
    mcopy -i "$img" "$OUT"/apps/*.exe ::/PORTALS/APPS/
    if ls "$OUT"/apps/*.cmd >/dev/null 2>&1; then mcopy -i "$img" "$OUT"/apps/*.cmd ::/PORTALS/APPS/; fi
    if ls "$OUT"/apps/*.dll >/dev/null 2>&1; then mcopy -i "$img" "$OUT"/apps/*.dll ::/PORTALS/APPS/; fi
    if ls "$OUT"/system/*.dll >/dev/null 2>&1; then mcopy -i "$img" "$OUT"/system/*.dll ::/PORTALS/SYSTEM/; fi
    if ls "$OUT"/system/*.exe >/dev/null 2>&1; then mcopy -i "$img" "$OUT"/system/*.exe ::/PORTALS/SYSTEM/; fi   # explorer.exe
    if [ -f "$OUT/system/certs.pem" ]; then mcopy -i "$img" "$OUT/system/certs.pem" ::/PORTALS/SYSTEM/; fi
    if [ -f "$OUT/system/portalsboot.efi" ]; then mcopy -i "$img" "$OUT/system/portalsboot.efi" ::/PORTALS/SYSTEM/; fi
    if ls "$OUT"/syswow64/*.dll >/dev/null 2>&1; then mmd -i "$img" ::/PORTALS/SYSWOW64; mcopy -i "$img" "$OUT"/syswow64/* ::/PORTALS/SYSWOW64/; fi
    mcopy -i "$img" "$startup" ::/PORTALS/STARTUP.TXT
    for extra in "$@"; do mcopy -i "$img" "$extra" ::/PORTALS/APPS/; done
    if ls "$OUT"/fonts/*.ttf >/dev/null 2>&1; then mmd -i "$img" ::/PORTALS/FONTS; mcopy -i "$img" "$OUT"/fonts/* ::/PORTALS/FONTS/; fi
}

# TrueType fonts for the GUI (C:\PORTALS\FONTS): copied from the build host's
# font packages by win32/gui/font/mkfonts.py (permissive licences only; none
# if they are not installed - the GUI then uses its bitmap font).
python3 win32/gui/font/mkfonts.py "$OUT/fonts" || echo "   (no TrueType fonts)"

echo "== building images"
make_fat "$OUT/esp.img" tests/STARTUP.TXT
python3 tools/mkgpt.py "$OUT/portals-core.img" "$OUT/esp.img"
echo "   $OUT/portals-core.img: $(stat -c %s "$OUT/portals-core.img") bytes"

# Test variant: runs every test program, then powers off (used by test.sh).
# Big programs (tests/bigapps): big.exe is a program of over 4 MB with two DLLs of over
# 2 MB (the same one twice: one of them is relocated); bigcut.exe is big.exe cut off in
# the middle of a section and bignull.exe 2.5 MB of zeros: both must be refused.
echo "== building the big test programs"
"$CC" -O2 -s -o "$OUT/big.exe" tests/bigapps/big.c
for r in bigdll bigdll2; do "$CC" -O2 -s -shared -Wl,--image-base=0x7D0000000 -o "$OUT/$r.dll" tests/bigapps/bigdll.c; done
[ "$(stat -c %s "$OUT/big.exe")" -gt $((4 * 1024 * 1024)) ] && [ "$(stat -c %s "$OUT/bigdll.dll")" -gt $((2 * 1024 * 1024)) ] || { echo "   big.exe or bigdll.dll is not big"; exit 1; }
head -c $((2560 * 1024)) "$OUT/big.exe" > "$OUT/bigcut.exe"
head -c $((2560 * 1024)) /dev/zero > "$OUT/bignull.exe"
make_fat "$OUT/esp-test.img" tests/STARTUP-TEST.TXT "$OUT"/big*.exe "$OUT"/bigdll*.dll
python3 tools/mkgpt.py "$OUT/portals-core-test.img" "$OUT/esp-test.img"
# Files variant (test.sh, with a FAT32 data disk as D:): file tests, then shutdown.
make_fat "$OUT/esp-files.img" tests/STARTUP-FILES.TXT
python3 tools/mkgpt.py "$OUT/portals-core-files.img" "$OUT/esp-files.img"
# Registry variant (test.sh boots it twice on the same disk): values written in
# the first boot must be read back in the second.
make_fat "$OUT/esp-reg.img" tests/STARTUP-REG.TXT
python3 tools/mkgpt.py "$OUT/portals-core-reg.img" "$OUT/esp-reg.img"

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
rm -f "$OUT/esp.img" "$OUT/esp-test.img" "$OUT/esp-files.img" "$OUT/esp-reg.img" "$OUT"/big*.exe "$OUT"/bigdll*.dll
echo "== done"
