#!/usr/bin/env bash
# run.sh [OUT_DIR] - 32-bit programs on Portals Core (README "32-bit programs"), with what build.sh made (default out/):
#   1. abi:   the exports of portals32.dll against the import libraries and headers of mingw-w64 (host): how many bytes of
#             arguments each stdcall function takes, the size of structures (abi.py; what is known and right: abi.ok);
#   2. progs: the test programs of tests/ built for i386, own ones (wowtest: what differs from 64-bit Windows; seh32: x86
#             exceptions), 32-bit NSIS installers without windows;
#   3. gui:   the windows of tests/gui as 32-bit programs, driven by the same script as the 64-bit ones;
#   4. setup: a 32-bit NSIS installer through its windows, with the consent prompt, and its removal in Settings;
#   5. real:  7-Zip, Inno Setup, Notepad++, ripgrep, jq, downloaded on demand (real.py, manifest.txt; SKIP when offline).
# WOW64_ONLY=abi,progs... runs some of them. Work files: $W (default /tmp/wow64-test). TIMEOUT: seconds for each boot (600).
# Needs gcc-mingw-w64-i686 and g++-mingw-w64-i686; nsis, clang and lld for some of it.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd); core=$(cd "$here/../.." && pwd); O=$(cd "${1:-$core/out}" && pwd); W=${W:-/tmp/wow64-test}; only=${WOW64_ONLY:-}
CC32=${CC32:-i686-w64-mingw32-gcc}; CXX32=${CXX32:-i686-w64-mingw32-g++}
CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}; VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}; TIMEOUT=${TIMEOUT:-600}; rc=0
for t in mformat mcopy qemu-system-x86_64 python3 "$CC32" "$CXX32"; do command -v "$t" >/dev/null || { echo "SKIP 32-bit programs: missing $t"; exit 0; }; done
[ -f "$O/BOOTX64.EFI" ] || { echo "FAIL wow64: $O/BOOTX64.EFI not found (run ./build.sh)"; exit 1; }
[ -f "$O/syswow64/portals32.dll" ] || { echo "FAIL wow64: $O/syswow64/portals32.dll not found (build.sh did not find the i386 compilers?)"; exit 1; }
want() { [ -z "$only" ] || [[ ",$only," == *",$1,"* ]]; }
cd "$core"; rm -rf "$W"; mkdir -p "$W/t"
image() {   # image NAME MB STARTUP PROGRAMS...: as build.sh makes it, with these programs in \PORTALS\APPS
    local img="$W/esp.img" n=$1 mb=$2 s=$3; shift 3; rm -f "$img"; truncate -s "${mb}M" "$img"
    mformat -i "$img" -T $((mb * 2048)) -h 64 -s 32 -v PORTALS :: && mmd -i "$img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS ::/PORTALS/SYSTEM ::/PORTALS/SYSWOW64 &&
    mcopy -i "$img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI && mcopy -i "$img" "$O"/syswow64/* ::/PORTALS/SYSWOW64/ &&
    { [ "$n" = gui ] || mcopy -i "$img" "$O"/system/*.dll "$O"/system/*.exe ::/PORTALS/SYSTEM/; } &&                # (tests/gui is for the built-in desktop, without explorer.exe)
    mcopy -o -i "$img" "$@" ::/PORTALS/APPS/ && mcopy -i "$img" "$s" ::/PORTALS/STARTUP.TXT || return 1
    if ls "$O"/fonts/*.ttf >/dev/null 2>&1; then mmd -i "$img" ::/PORTALS/FONTS; mcopy -i "$img" "$O"/fonts/* ::/PORTALS/FONTS/; fi
    [ -f "$W/t/sys/sysdll.dll" ] && mcopy -i "$img" "$W/t/sys/sysdll.dll" ::/PORTALS/SYSWOW64/
    python3 tools/mkgpt.py "$W/$n.img" "$img" >/dev/null; rm -f "$img"; cp "$VARS" "$W/vars.fd"
}
KVM=$( [ -w /dev/kvm ] && echo "-enable-kvm -cpu host" )

if want abi; then
    echo "== the 32-bit interface: argument bytes, structures (host)"
    if tools/wow64.sh "$W/abi" -g > "$W/abi.log" 2>&1 && python3 -I "$here/abi.py" "$W/abi/wow64g" >> "$W/abi.log" 2>&1; then echo "PASS $(tail -n 1 "$W/abi.log")"
    else tail -n 25 "$W/abi.log"; echo "FAIL the exports of portals32.dll do not match (see above)"; rc=1; fi
    rm -rf "$W/abi"
fi

if want progs || want gui || want setup || want real; then
    "$here/build.sh" "$W/t" > "$W/build.log" 2>&1 || { tail -n 20 "$W/build.log"; echo "FAIL building the 32-bit test programs"; exit 1; }
    grep "^SKIP" "$W/build.log"
fi

if want progs; then
    echo "== the test programs as 32-bit programs (QEMU)"
    cp "$here/STARTUP.TXT" "$W/startup.txt"
    for f in nsis-x86unicodelzma nsis-x86ansizlib nsis-x86unicodebzip2 seh32 msvceh; do [ -f "$W/t/$f.exe" ] || sed -i "/$f/d" "$W/startup.txt"; done
    image progs 96 "$W/startup.txt" "$O"/apps/*.exe "$O"/apps/*.cmd "$W"/t/*.exe "$W"/t/*.dll || { echo "FAIL wow64: making the image"; exit 1; }
    s=$(date +%s); timeout --kill-after=10 "$TIMEOUT" qemu-system-x86_64 -machine q35 -m 512M -smp 2 $KVM -drive if=pflash,format=raw,readonly=on,file="$CODE" -drive if=pflash,format=raw,file="$W/vars.fd" \
        -drive format=raw,file="$W/progs.img" -serial file:"$W/progs.log" -display none -net none -no-reboot ${QEMU_EXTRA:-} > "$W/qemu.out" 2>&1
    echo "   QEMU ran $(( $(date +%s) - s ))s"; tr -d '\r' < "$W/progs.log" | sed 's/\x1b\[[0-9;?=]*[a-zA-Z]//g' > "$W/progs.txt"
    n=0; bad=0
    while IFS='|' read -r name line code; do
        grep -qE "^(run )?$name( |$)" "$W/startup.txt" || [ "$name" = child ] || continue
        n=$((n + 1))
        if grep -qF -- "$line" "$W/progs.txt" && grep -qF -- "[portals] $name.exe exited with code $code " "$W/progs.txt"; then :
        else echo "FAIL $name (32-bit): expected \"$line\" and exit code $code"; grep -m 6 "$name\.\(c\|cpp\):\|RESULT $name " "$W/progs.txt"; bad=1; fi
    done <<'LIST'
hello|RESULT hello OK|0
args|RESULT args OK argc=4|0
heap|RESULT heap OK|0
math|RESULT math OK 121932631112635269 2432902008176640000 1.414214 3.142|0
strings|RESULT strings OK|0
time|RESULT time OK|0
sleep|RESULT sleep OK|0
crtfmt|RESULT crtfmt OK|0
exitcode|RESULT exitcode returning 42|42
fault|crashed: CPU exception 6 (invalid opcode)|-1073741795
nullptr|crashed: CPU exception 14 (page fault)|-1073741819
stackovf|RESULT stackovf recursing forever|-1073741571
rocode|RESULT rocode about to write into its own code|-1073741819
missing|called KERNEL32.dll!SetVolumeLabelA, which Portals does not implement yet|-1073741511
threads|RESULT threads OK counter=40000|0
tls|RESULT tls OK|0
process|RESULT process OK child exit code 7|0
child|RESULT child OK argc=3 env=inherited|7
isolate|RESULT isolate OK victim=0 attacker=0xc0000005|0
cppexc|RESULT cppexc OK caught=3 dtors=10 thread=77|0
smp|RESULT smp OK|0
stress|RESULT stress OK threads=200|0
files|RESULT files OK checksum=73901eb4 drive=C|0
cwdtest|RESULT cwdtest OK cwd=C:\CWDTEST child=0 fullpath=42|0
dllimp|RESULT dllimp OK attach=1 threads=2/2 caught=2 ordinal=777|0
dllload|RESULT dllload OK unloaded=1 relocated=1 forwarders=1 delayload=1|0
pebwalk|RESULT pebwalk OK modules=4 lists=3|0
ucrtapp|RESULT ucrtapp OK argc=3|0
ntapi|RESULT ntapi OK version=10.0.22631|0
kuser|RESULT kuser OK version=10.0.22631 readonly=1|0
cppdll|RESULT cppexc OK caught=3 dtors=10 thread=77|0
pipeio|RESULT pipeio OK|0
procs|RESULT procs OK|0
waits|RESULT waits OK|0
avx|RESULT avx OK|0
winapi|RESULT winapi OK|0
tzone|RESULT tzone OK|0
locales|RESULT locales OK|0
keys|RESULT keys OK|0
filelock|RESULT filelock OK|0
sockaio|RESULT sockaio OK|0
seh32|RESULT seh32 OK|0
msvceh|RESULT msvceh OK|0
winclip|RESULT winclip OK|0
inirich|RESULT inirich OK|0
evil|RESULT evil OK|0
wowtest|RESULT wowtest OK|0
wowtest64|RESULT wowtest64 OK|0
LIST
    k=$(grep -c "^wowtest.* nsis " "$W/startup.txt"); j=$(grep -cE "^RESULT wowtest(64)? nsis-\S+ OK" "$W/progs.txt")
    if [ "$j" = "$k" ]; then echo "PASS $k 32-bit NSIS installers: installed, run, removed"; else echo "FAIL $j of $k 32-bit NSIS installers"; bad=1; fi
    mems=$(grep "^Memory: " "$W/progs.txt" | sed 's/Memory: \([0-9]*\) MB.*/\1/' | tr '\n' ' ')
    grep -q "KERNEL PANIC\|in the kernel, error" "$W/progs.txt" && { echo "FAIL the kernel panicked"; bad=1; }
    [ $bad = 0 ] && echo "PASS $n test programs as 32-bit programs (free MB before and after: $mems)" || { grep -E "^ *tests/.*:[0-9]+: " "$W/progs.txt" | head -n 20; rc=1; }
    rm -f "$W/progs.img"
fi

if want gui; then
    echo "== the GUI tests with 32-bit programs (QEMU)"
    G=tests/gui; mkdir -p "$W/g/apps" "$W/g/res"; python3 $G/mkres.py "$W/g/res" > /dev/null; ok=1
    for src in $G/*.c; do
        n=$(basename "$src" .c); extra=(); case $n in regiontest) continue ;; esac                  # (a host program)
        [ -f "$G/$n.rc" ] && { "${WINDRES32:-i686-w64-mingw32-windres}" -I $G -I "$W/g/res" "$G/$n.rc" -O coff -o "$W/g/res/$n.o"; extra=("$W/g/res/$n.o" -lversion); }
        "$CC32" -w -O2 -s -mwindows -I$G -o "$W/g/apps/$n.exe" "$src" "${extra[@]}" -lcomctl32 -lcomdlg32 -lshell32 -lole32 -luuid -lusp10 || ok=0
    done
    [ $ok = 1 ] && image gui 48 $G/STARTUP-GUI.TXT "$W/t/hello.exe" "$W"/g/apps/*.exe || { echo "FAIL wow64: building the GUI programs"; exit 1; }
    timeout --kill-after=10 $((TIMEOUT * 2 + 60)) python3 $G/gui-test.py --img "$W/gui.img" --code "$CODE" --vars "$W/vars.fd" --log "$W/gui.log" --out "$W/g" --timeout $((TIMEOUT * 2)) --extra "${QEMU_EXTRA:-}" > "$W/gui.txt" 2>&1; r=$?
    if [ $r = 0 ]; then echo "PASS $(grep -c "^ *PASS" "$W/gui.txt") GUI checks with 32-bit programs"; else grep -E "FAIL|Traceback|Error" "$W/gui.txt" | head -n 20; tail -n 3 "$W/gui.txt"; echo "FAIL the GUI tests with 32-bit programs (rc $r)"; rc=1; fi
    rm -f "$W/gui.img"
fi

if want setup; then
    i="$W/t/nsis-x86unicodelzma.exe"
    if [ -f "$i" ]; then W="$W/setup" MSI_ONLY=gui MSI_GUI=nsis MSI_NSIS="$i" tests/msi/run.sh "$O" || { echo "FAIL a 32-bit setup program on the desktop"; rc=1; }
    else echo "SKIP a 32-bit setup program on the desktop (no NSIS)"; fi
fi

if want real; then
    echo "== real 32-bit programs (QEMU)"
    TIMEOUT=$((TIMEOUT * 2)) python3 -I -u "$here/real.py" "$W/t/hello.exe" || rc=1
fi
[ $rc = 0 ] && { echo "== 32-bit programs: OK"; [ -n "${KEEP:-}" ] || rm -rf "$W"; } || echo "== 32-bit programs: FAILED (work files in $W)"
exit $rc
