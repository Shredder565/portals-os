#!/usr/bin/env bash
# test.sh - boot out/portals-core-test.img in QEMU (UEFI firmware OVMF, no
# window) and check that Portals Core works:
#   - \PORTALS\STARTUP.TXT runs every test program (serial log checked);
#   - tools/qemu-test.py then types a command over the serial port and one on
#     the PS/2 keyboard, takes a screenshot of the framebuffer console
#     (out/screen.png) and types "shutdown", which must power QEMU off.
# Prints PASS/FAIL per check; exits non-zero on any failure. Run ./build.sh first.
set -uo pipefail
cd "$(dirname "$0")"

# On GitHub: repeat the failures as annotations, which the run's page shows to everybody.
if [ -n "${GITHUB_ACTIONS:-}" ]; then
    ALL=$(mktemp /tmp/portals-test-all.XXXXXX)
    exec > >(tee "$ALL") 2>&1
    annotate() {
        sleep 1
        grep -a "model name" /proc/cpuinfo | head -n 1 | sed 's/^model name[^:]*: */::notice title=processor::/'
        echo "::notice title=checks::$(grep -ac '^ *PASS' "$ALL") passed, $(grep -acE '^ *FAIL( |:)' "$ALL") failed"
        grep -aE '^ *FAIL( |:)' "$ALL" | head -n 9 | cut -c1-600 | sed 's/^ */::error title=failed::/'
    }
fi

IMG=out/portals-core-test.img
LOG=out/serial.log
SCREEN=out/screen.png
TIMEOUT=${TIMEOUT:-180}
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
QEMU_EXTRA=${QEMU_EXTRA:-}     # e.g. QEMU_EXTRA="-m 4G -smp 2" ./test.sh

[ -f "$IMG" ] || { echo "test.sh: $IMG not found, run ./build.sh first"; exit 1; }
[ -f "$OVMF_CODE" ] && [ -f "$OVMF_VARS" ] || { echo "test.sh: OVMF not found (apt-get install ovmf)"; exit 1; }

VARS=$(mktemp /tmp/portals-vars.XXXXXX)
cp "$OVMF_VARS" "$VARS"
trap 'rm -f "$VARS"' EXIT
rm -f "$LOG" "$SCREEN"

echo "== booting $IMG in QEMU (timeout ${TIMEOUT}s)"
start=$(date +%s)
# The driver kills QEMU itself on any failure; "timeout" is a last resort.
STEPS=$(timeout --kill-after=10 $((TIMEOUT + 30)) python3 tools/qemu-test.py --img "$IMG" \
        --code "$OVMF_CODE" --vars "$VARS" --log "$LOG" --screen "$SCREEN" --timeout "$TIMEOUT" --extra "$QEMU_EXTRA")
echo "$STEPS" | sed 's/^/   /'
echo "   finished in $(( $(date +%s) - start ))s"

[ -f "$LOG" ] || { echo "FAIL: no serial log"; exit 1; }
CLEAN=$(tr -d '\r' < "$LOG")

fail=0
check() {   # check NAME EXPECTED_LINE EXIT_CODE
    local name=$1 line=$2 code=$3 ok=1
    grep -qF -- "$line" <<<"$CLEAN" || ok=0
    grep -qF -- "[portals] $name.exe exited with code $code " <<<"$CLEAN" || ok=0
    if [ $ok = 1 ]; then echo "PASS $name (exit code $code)"
    else echo "FAIL $name: expected \"$line\" and exit code $code"; fail=1; fi
}

step_check() {   # step_check NAME DESCRIPTION: a step of tools/qemu-test.py
    if grep -qF "STEP $1 ok" <<<"$STEPS"; then echo "PASS $2"; else echo "FAIL $2"; fail=1; fi
}
line_check() {   # line_check TEXT DESCRIPTION: a line in the serial log
    if grep -qF -- "$1" <<<"$CLEAN"; then echo "PASS $2"; else echo "FAIL $2 (no \"$1\")"; fail=1; fi
}
check hello    "RESULT hello OK"                                     0
check args     "RESULT args OK argc=4"                               0
check heap     "RESULT heap OK checksum=613026906"                   0
check math     "RESULT math OK 121932631112635269 2432902008176640000 1.414214 3.142" 0
check strings  "RESULT strings OK"                                   0
check time     "RESULT time OK"                                      0
check crtfmt   "RESULT crtfmt OK"                                    0
check exitcode "RESULT exitcode returning 42"                        42
check fault    "crashed: CPU exception 6 (invalid opcode)"           -1073741795
check nullptr  "crashed: CPU exception 14 (page fault)"              -1073741819
check stackovf "RESULT stackovf recursing forever"                   -1073741571
check rocode   "RESULT rocode about to write into its own code"      -1073741819
check sleep    "RESULT sleep OK"                                     0
check input    "RESULT input serial line=[typed over serial]"        0
check missing  "called KERNEL32.dll!SetVolumeLabelA, which Portals does not implement yet" -1073741511
check threads  "RESULT threads OK counter=40000"                     0
check tls      "RESULT tls OK"                                       0
check process  "RESULT process OK child exit code 7"                 0
check child    "RESULT child OK argc=3 env=inherited"                7
check isolate  "RESULT isolate OK victim=0 attacker=0xc0000005"      0
check cppexc   "RESULT cppexc OK caught=3 dtors=10 thread=77"        0
check seh      "RESULT seh OK veh=2"                                 0
check smp      "RESULT smp OK"                                       0
check stress   "RESULT stress OK threads=200"                        0
# milestone 4: real DLLs, the PEB loader lists, the NT API, ucrt programs
check dllimp   "RESULT dllimp OK attach=1 threads=2/2 caught=2 ordinal=777" 0
check dllload  "RESULT dllload OK unloaded=1 relocated=1 forwarders=1 delayload=1" 0
check pebwalk  "RESULT pebwalk OK modules=4 lists=3"                 0
check ucrtapp  "RESULT ucrtapp OK argc=3"                            0
check ntapi    "RESULT ntapi OK version=10.0.22631"                  0
check kuser    "RESULT kuser OK version=10.0.22631 readonly=1"       0
line_check "[registry] first start: default hives created in C:\PORTALS\CONFIG" "registry: default hives created at boot"
line_check "[portals] cppdll.exe exited with code 0 " "C++ program on the real libstdc++-6.dll / libgcc_s_seh-1.dll"
line_check "tdll: process detach (static, process end 1, threads attached 2 detached 2)" "DLL: DllMain process/thread detach at process end"
line_check "ucrtapp: atexit handler ran"            "ucrt: _crt_atexit handlers run at exit"
line_check "[debug] ntapi: hello from OutputDebugStringA" "OutputDebugStringA reaches the kernel log (serial)"
check files    "RESULT files OK checksum=73901eb4 drive=C"           0
check cwdtest  "RESULT cwdtest OK cwd=C:\CWDTEST child=0 fullpath=42" 0
MEMS=$(grep "^Memory: " <<<"$CLEAN" | sed 's/Memory: \([0-9]*\) MB.*/\1/')
if [ "$(echo "$MEMS" | head -1)" = "$(echo "$MEMS" | tail -1)" ] && [ -n "$MEMS" ]; then
    echo "PASS no memory leaked by the programs ($(echo "$MEMS" | tail -1) MB free before and after)"
else echo "FAIL memory leaked: free MB at boot and after the programs: $(echo $MEMS)"; fail=1; fi
line_check "attack: 7 of 7 attempts faulted"    "isolation: kernel memory and privileged instructions fault in user mode"
line_check "isolate.exe exited with code -1073741819 " "isolation: the attacking process alone was ended"

# what real Windows programs rely on (tests/compat)
check pipeio   "RESULT pipeio OK"                                    0
check procs    "RESULT procs OK"                                     0
check waits    "RESULT waits OK"                                     0
check avx      "RESULT avx OK"                                       0
check winapi   "RESULT winapi OK"                                    0
check tzone    "RESULT tzone OK"                                     0
check locales  "RESULT locales OK"                                   0
check keys     "RESULT keys OK"                                      0
check winclip  "RESULT winclip OK"                                    0
check inirich  "RESULT inirich OK"                                    0
check filelock "RESULT filelock OK"                                   0
check sockaio  "RESULT sockaio OK"                                   0
check commit   "RESULT commit OK"                                    0
if [ -f out/apps/msvceh.exe ]; then check msvceh "RESULT msvceh OK" 0; else echo "SKIP msvceh (built with clang and lld-link)"; fi
check cmd      "N=14"                                                7      # (2+3*4)
line_check "after sub rc=5" "cmd: call :label with arguments, exit /b"
line_check "MORE"           "cmd: a pipe into a program, > and >> redirection"
line_check "two"            "cmd: for /l with a block and an if inside"
cmd2_ok=1
while IFS= read -r want; do grep -qxF -- "$want" <<<"$(sed 's/ *$//' <<<"$CLEAN")" || { cmd2_ok=0; echo "   cmdtest2: no line \"$want\""; }; done <<'LINES'
t1=[one two]
t2=[two] [one] [two] [ne t] [one 2] [rest two]
t3=[cmdtest2] [.cmd] [a b.txt] ["a b.txt"] [a b.txt]
t4=[from "a command"]
t5=[yes]
t6=[k1] [k2] [v2:rest,of it]
t7=[a1b2c3] [3]
t8=[]
t9=[q r-s] rc=4
t10=[nested if]
t11=[numbers]
t12
t12b
t13=[17] [16]
t14 rc=6
3,2,1,
t16=[pipe failed]
t17=[undefined ]
t18="a & b | c > d" & | >
t19=[cmdtest2] [.cmd]
t20=["quoted"]
t21b
t22
t23
t24
t25=[:where] [cmdtest2.cmd]
LINES
if [ $cmd2_ok = 1 ]; then echo "PASS cmd: setlocal, delayed expansion, for /f, call :label, %VAR:a=b%, npm's goto trick (26 lines)"; else echo "FAIL cmd: cmdtest2.cmd"; fail=1; fi

# programs over 2 MB (they were refused until the loader mapped files on demand)
check big      "RESULT big OK table=400000 ws=demand faults=2 moved=1" 0
line_check "RESULT bigchild OK data=22,44,55"                        "big: a second process has its own copy of the data"
line_check "bigcut.exe: section 2 is outside the file or image (is the file complete?)" "big: a file cut off at 2.5 MB is refused"
line_check "bignull.exe: not an executable (no MZ header)"           "big: 2.5 MB of zeros are refused"

line_check "Portals Core"                       "boot banner"
line_check "ExitBootServices ok"                "ExitBootServices"
line_check "own GDT, TSS and IDT loaded"        "own GDT/TSS/IDT"
line_check "1000 Hz"                            "local APIC timer"
line_check "keyboard: PS/2"                     "PS/2 keyboard driver"
step_check serial-input                         "serial console input runs a program"
step_check ps2-input                            "PS/2 keyboard input runs a program"
line_check "RESULT input ps2 line=[Hello, PS/2 World]" "PS/2 typed text (US layout, Shift)"
step_check background                           "start: a program runs in the background"
step_check fairness                             "scheduler: an interactive program runs while a CPU-bound one keeps going"
step_check ps                                   "ps lists the background program"
step_check kill                                 "kill ends the background program"
step_check ctrl-c                               "Ctrl+C ends the foreground program"
step_check screenshot                           "framebuffer screenshot ($SCREEN)"
line_check "[portals] ACPI power off"           "ACPI power off requested"
if grep -qF "did not work" <<<"$CLEAN"; then echo "FAIL ACPI power off did not work (firmware fallback used)"; fail=1; fi
step_check acpi-poweroff                        "QEMU powered off by itself"

# ---- second boot: the same image on 4 CPUs (SMP) ----------------------------
if [ "${SKIP_SMP:-0}" != 1 ]; then
    LOG4=out/serial-smp.log
    cp "$OVMF_VARS" "$VARS"
    echo "== booting again with 4 CPUs (QEMU -smp 4)"
    start=$(date +%s)
    STEPS4=$(timeout --kill-after=10 $((TIMEOUT + 30)) python3 tools/qemu-test.py --img "$IMG" \
            --code "$OVMF_CODE" --vars "$VARS" --log "$LOG4" --screen out/screen-smp.png --timeout "$TIMEOUT" \
            --extra "-smp 4 $QEMU_EXTRA")
    echo "$STEPS4" | grep -v " ok" | sed 's/^/   /'
    echo "   finished in $(( $(date +%s) - start ))s"
    CLEAN4=$(tr -d '\r' < "$LOG4" 2>/dev/null)
    smp_check() {   # smp_check TEXT DESCRIPTION
        if grep -qF -- "$1" <<<"$CLEAN4"; then echo "PASS $2"; else
            echo "FAIL $2 (no \"$1\"); its lines: $(grep -aF -B5 -- "$(cut -d' ' -f1,2 <<<"$1")" <<<"$CLEAN4" | tr '\n' '~' | cut -c1-450)"; fail=1
        fi
    }
    smp_check "[portals] SMP: 4 CPUs running"        "SMP: 4 CPUs started (ACPI MADT, INIT-SIPI-SIPI)"
    smp_check "RESULT smp OK cpus=4 used="           "SMP: threads ran on different CPUs"
    smp_check "RESULT threads OK counter=40000"      "SMP: threads + critical section on 4 CPUs"
    smp_check "RESULT cppexc OK"                     "SMP: C++ exceptions on 4 CPUs"
    smp_check "RESULT isolate OK"                    "SMP: isolation on 4 CPUs"
    smp_check "RESULT dllimp OK"                     "SMP: DLLs, DllMain and DLL TLS on 4 CPUs"
    smp_check "RESULT ntapi OK"                      "SMP: NT API on 4 CPUs"
    smp_check "RESULT files OK"                      "SMP: files (two threads writing two files) on 4 CPUs"
    if grep -q "STEP .* FAILED" <<<"$STEPS4"; then echo "FAIL SMP: interactive steps (see above)"; fail=1
    else echo "PASS SMP: shell, background/fairness, kill, Ctrl+C and power off on 4 CPUs"; fi
fi

# ---- files: shell commands (first boot), then a boot with a FAT32 data disk as D: ----
line_check "cwdtest child: current directory C:\CWDTEST, rel.txt read" "child process inherits the current directory"
line_check "kept by files.exe on C:"                "shell: type"
line_check "25  KEEP.TXT"                           "shell: mkdir, copy into a folder, cd, dir"
line_check "argv[0] = C:\PORTALS\APPS\args.exe"    "shell: a program by its full path"
line_check "  C:  FAT16"                            "shell: drives"
if [ "${SKIP_FILES:-0}" != 1 ]; then
    FIMG=out/portals-core-files.img DIMG=out/data-d.img FLOG=out/serial-files.log
    if [ -f "$FIMG" ] && command -v mkfs.fat >/dev/null && command -v fsck.fat >/dev/null; then
        echo "== booting $FIMG with a FAT32 data disk as D: (virtio-blk); no snapshot: fsck afterwards"
        cp "$FIMG" out/files-boot.img
        rm -f "$DIMG"; mkfs.fat -C -F 32 -n PORTALSD "$DIMG" 66000 >/dev/null
        cp "$OVMF_VARS" "$VARS"
        start=$(date +%s)
        timeout --kill-after=5 "$TIMEOUT" qemu-system-x86_64 -machine q35 -m 256M $( [ -w /dev/kvm ] && echo -enable-kvm -cpu host ) \
            -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" -drive if=pflash,format=raw,file="$VARS" \
            -drive format=raw,file=out/files-boot.img -drive if=none,id=dd,format=raw,file="$DIMG" -device virtio-blk-pci,drive=dd \
            -serial file:"$FLOG" -display none -net none -no-reboot $QEMU_EXTRA >/dev/null 2>&1
        echo "   QEMU ran $(( $(date +%s) - start ))s (exit code $?)"
        FCLEAN=$(tr -d '\r' < "$FLOG" 2>/dev/null)
        f_check() { if grep -qF -- "$1" <<<"$FCLEAN"; then echo "PASS $2"; else echo "FAIL $2 (no \"$1\")"; fail=1; fi; }
        f_check "RESULT files OK checksum=73901eb4 drive=D"       "files on D: (FAT32 data disk)"
        f_check "[portals] files.exe exited with code 0 "          "files on D: exit code"
        f_check "RESULT files OK checksum=73901eb4 drive=C"       "files on C: next to D:"
        f_check "RESULT cwdtest OK"                               "current directory with two drives"
        f_check "kept by files.exe on D:"                         "shell: D: then type a relative name"
        f_check "RESULT exitcode returning 42"                     "a program from D:\TOOLS by its full path"
        f_check "[portals] X.EXE exited with code 42 "             "... and by name from the current folder D:\TOOLS"
        f_check "[portals] ACPI power off"                         "shutdown after the files run"
        if [ "$(grep -c 'X.EXE exited with code 42 ' <<<"$FCLEAN")" = 2 ]; then echo "PASS both runs of X.EXE"; else echo "FAIL X.EXE should run twice"; fail=1; fi
        python3 - out/files-boot.img out/files-esp.img <<'PYEOF'
import struct, sys
d = open(sys.argv[1], "rb")
d.seek(1024); e = d.read(128)                            # GPT entry 1 (table at LBA 2)
first, last = struct.unpack_from("<QQ", e, 32)
d.seek(first * 512); open(sys.argv[2], "wb").write(d.read((last - first + 1) * 512))
PYEOF
        for img in out/files-esp.img "$DIMG"; do
            out=$(fsck.fat -n -V "$img" 2>&1); rc=$?
            if [ $rc = 0 ] && ! grep -qiE "differ|wrong|invalid|lost|bad|orphan|free cluster summary" <<<"$out"; then
                echo "PASS fsck.fat -n: $img is clean after the files run"
            else echo "FAIL fsck.fat $img:"; echo "$out" | sed 's/^/     /' | head -20; fail=1; fi
        done
        if command -v mtype >/dev/null && mtype -i "$DIMG" ::/KEEP.TXT | grep -q "kept by files.exe on D:" &&
           mtype -i "$DIMG" ::/TOOLS/X.EXE | cmp -s - out/apps/exitcode.exe &&
           mtype -i out/files-esp.img ::/KEEPD.TXT | grep -q "kept by files.exe on D:"; then
            echo "PASS mtools reads what Portals wrote on C: and D:"
        else echo "FAIL mtools content check (D:\KEEP.TXT, D:\TOOLS\X.EXE, C:\KEEPD.TXT)"; fail=1; fi
        rm -f out/files-boot.img out/files-esp.img
    else echo "SKIP files run with D: (needs ./build.sh output and dosfstools)"; fi
fi

# ---- the registry: the same disk booted twice (no snapshot) --------------------------------
# regtest writes every value type in boot 1 and must read them back in boot 2.
if [ "${SKIP_REG:-0}" != 1 ]; then
    RIMG=out/portals-core-reg.img
    if [ -f "$RIMG" ]; then
        cp "$RIMG" out/reg-boot.img
        for n in 1 2; do
            cp "$OVMF_VARS" "$VARS"
            echo "== registry: boot $n of the same disk (out/reg-boot.img, no snapshot)"
            start=$(date +%s)
            timeout --kill-after=5 "$TIMEOUT" qemu-system-x86_64 -machine q35 -m 256M $( [ -w /dev/kvm ] && echo -enable-kvm -cpu host ) \
                -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" -drive if=pflash,format=raw,file="$VARS" \
                -drive format=raw,file=out/reg-boot.img -serial file:out/serial-reg$n.log -display none -net none -no-reboot \
                $QEMU_EXTRA >/dev/null 2>&1
            echo "   QEMU ran $(( $(date +%s) - start ))s"
        done
        R1=$(tr -d '\r' < out/serial-reg1.log 2>/dev/null); R2=$(tr -d '\r' < out/serial-reg2.log 2>/dev/null)
        r_check() { if grep -qF -- "$2" <<<"$1"; then echo "PASS $3"; else echo "FAIL $3 (no \"$2\")"; fail=1; fi; }
        r_check "$R1" "[registry] first start: default hives created" "registry boot 1: default hives written to C:\PORTALS\CONFIG"
        r_check "$R1" "RESULT regtest OK phase=1"                    "registry boot 1: all value types, enumeration, delete tree, notify, HKCR, NT API, tokens"
        r_check "$R1" "ProductName    REG_SZ    Portals"           "shell: reg query HKLM\...\CurrentVersion"
        r_check "$R1" "Binary    REG_BINARY    00017F80FEFF42"      "shell: reg query /s shows what regtest wrote"
        r_check "$R1" "RESULT kuser OK version=10.0.22631"           "KUSER_SHARED_DATA on the registry disk"
        r_check "$R2" "[registry] hives loaded from C:\PORTALS\CONFIG" "registry boot 2: hives loaded from the files"
        r_check "$R2" "RESULT regtest OK phase=2 persisted=7"        "registry boot 2: values written before the reboot read back"
        r_check "$R2" "[portals] ACPI power off"                     "registry boot 2: shutdown"
        python3 - out/reg-boot.img out/reg-esp.img <<'PYEOF'
import struct, sys
d = open(sys.argv[1], "rb")
d.seek(1024); e = d.read(128)
first, last = struct.unpack_from("<QQ", e, 32)
d.seek(first * 512); open(sys.argv[2], "wb").write(d.read((last - first + 1) * 512))
PYEOF
        if command -v fsck.fat >/dev/null; then
            out=$(fsck.fat -n -V out/reg-esp.img 2>&1); rc=$?
            if [ $rc = 0 ] && ! grep -qiE "differ|wrong|invalid|lost|bad|orphan|free cluster summary" <<<"$out"; then
                echo "PASS fsck.fat -n: the disk is clean after two registry boots"
            else echo "FAIL fsck.fat after the registry boots:"; echo "$out" | sed 's/^/     /' | head -20; fail=1; fi
        fi
        if command -v mdir >/dev/null && mdir -i out/reg-esp.img ::/PORTALS/CONFIG 2>/dev/null | grep -q NTUSER; then
            echo "PASS hive files in C:\PORTALS\CONFIG (mtools sees them)"
        else echo "FAIL no hive files in C:\PORTALS\CONFIG"; fail=1; fi
        rm -f out/reg-boot.img out/reg-esp.img
    else echo "SKIP registry boots (run ./build.sh)"; fi
fi

bad() { fail=1; echo "FAIL the suite tests/$1 ended with an error (its own checks: above)"; }
# ---- drivers and the desktop (each boots its own images; set SKIP_EXTRA=1 to leave out) ----
if [ "${SKIP_EXTRA:-0}" != 1 ]; then
    tests/storage/run-host.sh || bad storage/run-host
    tests/storage/run-qemu.sh || bad storage/run-qemu
    tests/net/run-host-tests.sh || bad net/run-host-tests   # network stack on the host: IPv4 + IPv6 golden bytes, TCP on a lossy link (v4/v6), Winsock
    tests/gpu/intel/run.sh || bad gpu/intel/run        # Intel display driver: register-level fake (host) + idle in QEMU
    python3 tests/net/net-test.py --img out/portals-core-test.img --log out --wsget || bad net/net-test   # every NIC: IPv4 + IPv6 (SLAAC, DHCPv6, ping6, AAAA, HTTP, PMTU), wsget.exe v4/v6
    tests/net/tls/run.sh out || bad net/tls/run      # TLS 1.2/1.3 + X.509 + crypto (vectors, OpenSSL interop), Schannel, WinHTTP/WinINet/urlmon, CNG, firewall (QEMU)
    tests/net/wifi/run.sh out || bad net/wifi/run     # Wi-Fi: crypto vectors (incl. IEEE SAE), fuzzing, station vs simulated access points (WPA2/WPA3, TCP on a bad radio, A-MPDU), Intel driver on a simulated card, wlanapi + `wifi` in QEMU
    tests/usb/run.sh out || bad usb/run          # xHCI: keyboard, mouse, tablet, hub, sticks, hot-plug
    tests/audio/run.sh out || bad audio/run        # sound: HD Audio, mixer, winmm (waveOut/In, PlaySound, Beep)
    tests/media/run.sh out || bad media/run        # sound + media 2: WASAPI/MMDevAPI, DirectSound, Media Foundation (MP3, MJPEG AVI), a player
    tests/com/run.sh out || bad com/run          # COM (regsvr32, CoCreateInstance, BSTR/VARIANT/SAFEARRAY), shell32 (known folders, ShellExecute)
    tests/security/run.sh out || bad security/run     # users + tokens + ACLs (two boots), services (SCM, sc, auto-start, failure restart), out-of-process COM, the UAC prompt
    tests/usb/run.sh out ehci-uhci ehci uhci ohci || bad usb/run   # the same on EHCI (+ UHCI companions), UHCI, OHCI
    tests/usb/host/run-host.sh || bad usb/host/run-host    # game controllers and USB sound on the host: descriptors, reports, fuzzing
    tests/usb/run-mice.sh out || bad usb/run-mice    # wireless mouse receivers (usbredir): two pointers, buttons apart, left in the boot protocol
    tests/usb/run-pads.sh out xhci ehci-uhci uhci ohci || bad usb/run-pads    # Xbox 360 / One, DualShock 4, DualSense, generic pads (usbredir): XInput, DirectInput 8, winmm, raw input, vibration, hot-plug
    tests/usb/run-sound.sh out xhci ehci-uhci uhci ohci || bad usb/run-sound   # USB sound: QEMU's card, a UAC1 headset, a UAC2 DAC with feedback; default device switching
    tests/setup/run.sh out || bad setup/run        # installing Portals to a disk: tables, formatters and power cuts (host), portals-setup.exe on virtio/AHCI/NVMe (QEMU)
    tests/live/run.sh out || bad live/run         # from a CD: C: in memory, the desktop, other disks untouched
    tests/acpi/run.sh out || bad acpi/run         # ACPI: AML interpreter (host, iasl), events/EC/power (host), q35 + pc with a fake battery SSDT: tray, WM_POWERBROADCAST, lid, power button, S5
    tests/input/run.sh || bad input/run            # touchpads (host): DesignWare I2C model, HID over I2C, Precision Touchpad gestures
    if [ "${GUI_TESTS:-1}" = 1 ]; then tests/gui/run.sh || bad gui/run; fi
    if [ "${DESKTOP_TESTS:-1}" = 1 ]; then tests/desktop/run.sh out || bad desktop/run; fi   # the Portals desktop (apps/): explorer.exe as shell and file manager, Settings, Task Manager, Notepad, the terminal, Run; two boots + the disk read back
    if [ "${WEB_TESTS:-1}" = 1 ]; then tests/web/run.sh || bad web/run; fi     # the web engine and Dimensions: page and script cases with ASan/UBSan, damaged input, the browser in QEMU against a local server
    if [ "${GPU_TESTS:-1}" = 1 ]; then tests/gpu/run.sh || bad gpu/run; fi   # display drivers: virtio-gpu, std VGA, VMware SVGA, GOP
    if [ "${GEN9_TESTS:-1}" = 1 ]; then tests/gpu/gen9/run.sh || bad gpu/gen9/run; fi   # 3D on Intel Gen9: shader compiler, batches and kernel submission on an interpreter (host; no real GPU)
    if [ "${REALAPPS_TESTS:-1}" = 1 ]; then tests/realapps/run.sh || bad realapps/run; fi   # programs we did not write (Rust, Go, Haskell, MSVC, mingw; Python, Node.js, Tk), downloaded on demand; SKIP when offline
    tests/msi/run.sh out || bad msi/run          # setup programs: Windows Installer packages, cabinets, NSIS, Settings > Apps
    if [ "${WOW64_TESTS:-1}" = 1 ]; then tests/wow64/run.sh out || bad wow64/run; fi   # 32-bit programs: the test programs, GUI tests and NSIS installers for i386, real ones (7-Zip, Inno Setup, Notepad++) on demand
    tests/nls/run.sh out || bad nls/run          # time zones, SNTP, regions, code pages, keyboard layouts
    if [ "${GL_TESTS:-1}" = 1 ]; then tests/opengl/run.sh || bad opengl/run; fi   # OpenGL: GLSL compiler, JIT vs interpreter, conformance against Mesa (host), the demos in QEMU
    if [ "${D3D_TESTS:-1}" = 1 ]; then tests/d3d/run.sh || bad d3d/run; fi     # Direct3D 9 / 11 + DXGI: shader translators, 13 scenes against OpenGL (host, our DLLs under Wine's loader), the demos in QEMU
    if [ "${D2D_TESTS:-1}" = 1 ]; then tests/d2d/run.sh || bad d2d/run; fi     # Direct2D + DirectWrite layout + WIC: geometry, line breaking and picture files (host), the interfaces (our DLLs under Wine's loader; again in QEMU), a picture through HWND, DXGI and DC targets
fi

if [ -n "${GITHUB_ACTIONS:-}" ]; then annotate; fi
if [ $fail != 0 ]; then
    echo "== FAILED. Serial log ($LOG):"
    echo "$CLEAN" | tail -n 60
    exit 1
fi
echo "== all tests passed"
