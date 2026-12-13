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
check missing  "called KERNEL32.dll!Beep, which Portals does not implement yet" -1073741511

if grep -qF "big.exe is larger than 2 MB" <<<"$CLEAN"; then echo "PASS big (over 2 MB, refused)"
else echo "FAIL big: a file over 2 MB was not refused"; fail=1; fi

step_check() {   # step_check NAME DESCRIPTION: a step of tools/qemu-test.py
    if grep -qF "STEP $1 ok" <<<"$STEPS"; then echo "PASS $2"; else echo "FAIL $2"; fail=1; fi
}
line_check() {   # line_check TEXT DESCRIPTION: a line in the serial log
    if grep -qF -- "$1" <<<"$CLEAN"; then echo "PASS $2"; else echo "FAIL $2 (no \"$1\")"; fail=1; fi
}
line_check "Portals Core"                       "boot banner"
line_check "ExitBootServices ok"                "ExitBootServices"
line_check "own GDT, TSS and IDT loaded"        "own GDT/TSS/IDT"
line_check "1000 Hz"                            "local APIC timer"
line_check "keyboard: PS/2"                     "PS/2 keyboard driver"
step_check serial-input                         "serial console input runs a program"
step_check ps2-input                            "PS/2 keyboard input runs a program"
line_check "RESULT input ps2 line=[Hello, PS/2 World]" "PS/2 typed text (US layout, Shift)"
step_check screenshot                           "framebuffer screenshot ($SCREEN)"
line_check "[portals] ACPI power off"           "ACPI power off requested"
if grep -qF "did not work" <<<"$CLEAN"; then echo "FAIL ACPI power off did not work (firmware fallback used)"; fail=1; fi
step_check acpi-poweroff                        "QEMU powered off by itself"

if [ $fail != 0 ]; then
    echo "== FAILED. Serial log ($LOG):"
    echo "$CLEAN" | tail -n 60
    exit 1
fi
echo "== all tests passed"
