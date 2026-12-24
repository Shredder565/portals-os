#!/usr/bin/env bash
# run.sh [OUT_DIR] - the Wi-Fi tests of Portals Core. No virtual machine has a
# Wi-Fi card, so nearly everything runs on the build machine:
#
#  1. test_vectors      the cryptography against published vectors (IEEE 802.11
#                       Annex J: PBKDF2, PRF, CCMP; RFC 3610, 3394, 4493), frame
#                       parsing/building, data frame conversion, A-MSDU
#  2. crosscheck.py     the same C code against Python (hashlib + `cryptography`)
#                       on random inputs: PMK, PTK, MICs, CCMP, CMAC, key wrap,
#                       BIP, and SAE against a separate big-integer model
#  3. simtest.py        the station (802.11 stack + TCP/IP stack) against
#                       simulated access points whose cryptography is Python's:
#                       scan, open, WPA2, WPA2+PMF, WPA3-SAE (both PWE methods),
#                       DHCP + ping through CCMP, wrong passphrase, group rekey,
#                       deauth/reconnect, replay, KRACK, A-MSDU, roaming, beacon
#                       loss, power save - with a fake driver, with the stack's
#                       own scanning, and with the REAL Intel driver on a
#                       register-level simulation of three cards (AX200 old
#                       API, AX201 new API, AX210 with image loader and PNVM)
#  4. QEMU (if OUT_DIR has a kernel): two boots of one disk with the virtual
#     adapter ("wifi sim"): shell commands, wlanapi.dll (wlantest.exe), saved
#     networks in the registry, automatic reconnection after a reboot
# Real hardware is NOT tested by any of this - see drivers/net/wifi/iwl/README.md.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../../.." && pwd)
O=${1:-$core/out}
W=${W:-/tmp/wifi-test}
CC=${HOSTCC:-gcc}
rc=0
rm -rf "$W"; mkdir -p "$W/apps"
FLAGS=(-std=gnu11 -O1 -g -Wall -Wextra -DNET_HOST -fsanitize=address,undefined -fno-sanitize-recover=all)
STACK=("$here/wifi_host.c" "$core"/net/wifi/{frames,scan,sta,ccmp,wpa,sae}.c "$core"/net/tls/{hash,aes}.c "$core"/net/{net,eth,ip,ip6,nd6,udp,tcp,dhcp,dhcp6,dns,fw}.c)
echo "== wifi: building the host tests (gcc, AddressSanitizer + UBSan)"
"$CC" "${FLAGS[@]}" -o "$W/test_vectors" "$here/test_vectors.c" "${STACK[@]}" || { echo "FAIL wifi: test_vectors does not build"; exit 1; }
"$CC" "${FLAGS[@]}" -o "$W/sta_host" "$here"/{sta_host,fakedrv,iwlsim}.c "$core"/drivers/net/wifi/iwl/{iwl_fw,iwl_trans,iwl_mvm}.c "${STACK[@]}" || { echo "FAIL wifi: sta_host does not build"; exit 1; }

"$CC" "${FLAGS[@]}" -o "$W/test_fuzz" "$here/test_fuzz.c" "${STACK[@]}" || { echo "FAIL wifi: test_fuzz does not build"; exit 1; }

echo "== wifi: published test vectors, frames"
out=$("$W/test_vectors"); r=$?
echo "$out" | grep -v "^ok" | sed 's/^/   /'
if [ $r = 0 ]; then echo "PASS wifi crypto vectors + frames ($(echo "$out" | tail -1))"; else echo "FAIL wifi test vectors"; rc=1; fi

# The firmware loader on REAL Intel firmware files - only if somebody points us at some (we ship none; on a Linux
# machine: WIFI_FW_DIR=/lib/firmware, files may be .zst-compressed there: unpack them first).
"$CC" "${FLAGS[@]}" -o "$W/fwinfo" "$here/fwinfo.c" "$core"/drivers/net/wifi/iwl/iwl_fw.c "$here/wifi_host.c" "$core"/net/tls/hash.c || { echo "FAIL wifi: fwinfo does not build"; exit 1; }
if [ -n "${WIFI_FW_DIR:-}" ] && ls "$WIFI_FW_DIR"/iwlwifi-*.ucode >/dev/null 2>&1; then
    echo "== wifi: the firmware loader on the real files in $WIFI_FW_DIR"
    "$W/fwinfo" "$WIFI_FW_DIR"/iwlwifi-*.ucode $(ls "$WIFI_FW_DIR"/iwlwifi-*.pnvm 2>/dev/null) > "$W/fwinfo.log" 2>&1; fr=$?
    grep "^RESULT" "$W/fwinfo.log" | sed 's/^RESULT /   /'
    if [ $fr = 0 ]; then echo "PASS wifi firmware loader: $(grep -c "^RESULT.*parsed" "$W/fwinfo.log") real firmware files parsed (TLV records, sections, command versions, PNVM blocks)"
    else echo "FAIL wifi firmware loader on real files (log: $W/fwinfo.log)"; rc=1; fi
else
    echo "SKIP wifi firmware loader on real firmware files (none here; WIFI_FW_DIR=<folder with iwlwifi-*.ucode> to try)"
fi

echo "== wifi: hostile frames (fuzzing the parsers, the supplicant, SAE and the station in every state)"
for seed in 0x2545F491 $(( (RANDOM << 15 | RANDOM) | 1 )); do
    if "$W/test_fuzz" ${WIFI_FUZZ_ITERS:-100000} $seed > "$W/fuzz.log" 2>&1; then
        grep "^ok  \|^     " "$W/fuzz.log" | sed 's/^/   /' | cut -c1-230
        echo "PASS wifi fuzzing, seed $seed: no crash, no out-of-bounds access (AddressSanitizer + UBSan)"
    else
        grep -v "^\[wifi\]\|^\[net\]" "$W/fuzz.log" | tail -25 | sed 's/^/   /'
        echo "FAIL wifi fuzzing with seed $seed (log: $W/fuzz.log; repeat: $W/test_fuzz ${WIFI_FUZZ_ITERS:-100000} $seed)"; rc=1
    fi
done

if python3 -c "import cryptography" 2>/dev/null; then
    echo "== wifi: C against Python on random inputs"
    if python3 "$here/crosscheck.py" "$W/test_vectors" 300 > "$W/crosscheck.log" 2>&1; then
        sed 's/^/   /' "$W/crosscheck.log" | grep -v "crosscheck:"; echo "PASS wifi crypto matches Python hashlib/cryptography and the SAE model"
    else sed 's/^/   /' "$W/crosscheck.log" | head -30; echo "FAIL wifi crosscheck"; rc=1; fi
    for cfg in "fake" "fake --soft-scan" "ax200" "ax201" "ax210"; do
        name=${cfg// --/, }
        drv=${cfg%% *}; extra=${cfg#"$drv"}
        if timeout 900 python3 "$here/simtest.py" "$W/sta_host" --driver $drv $extra > "$W/sim-${cfg// /}.log" 2>&1; then
            echo "PASS wifi station vs simulated access points [$name]: $(tail -1 "$W/sim-${cfg// /}.log" | sed 's/.*: //')"
        else
            grep -E "FAIL|SIM-ERROR|Error" "$W/sim-${cfg// /}.log" | head -20 | sed 's/^/   /'
            echo "FAIL wifi station vs simulated access points [$name] (log: $W/sim-${cfg// /}.log)"; rc=1
        fi
    done
else
    echo "SKIP wifi crosscheck and access point simulation: python3 'cryptography' package missing (pip install cryptography)"
fi

# ---- QEMU: the kernel side with the virtual adapter -------------------------------------------
OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
MCC=${CC_WIN:-x86_64-w64-mingw32-gcc}
if [ "${WIFI_QEMU:-1}" != 1 ] || [ ! -f "$O/BOOTX64.EFI" ] || ! command -v qemu-system-x86_64 >/dev/null || ! command -v mformat >/dev/null || ! command -v "$MCC" >/dev/null || [ ! -f "$OVMF_CODE" ]; then
    echo "SKIP wifi in QEMU (needs $O/BOOTX64.EFI from ./build.sh, QEMU, OVMF, mtools, mingw-w64)"
    exit $rc
fi
O=$(cd "$O" && pwd)
"$MCC" -O2 -s -Wall -o "$W/apps/wlantest.exe" "$here/apps/wlantest.c" || { echo "FAIL wifi: wlantest.exe does not build"; exit 1; }
truncate -s 32M "$W/esp.img"
mformat -i "$W/esp.img" -T 65536 -h 64 -s 32 -v PORTALS ::
mmd -i "$W/esp.img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS
mcopy -i "$W/esp.img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$W/esp.img" "$W/apps/wlantest.exe" ::/PORTALS/APPS/
mcopy -i "$W/esp.img" "$here/STARTUP-WIFI.TXT" ::/PORTALS/STARTUP.TXT
python3 "$core/tools/mkgpt.py" "$W/wifi.img" "$W/esp.img" >/dev/null
rm -f "$W/esp.img"
for n in 1 2; do
    cp "$OVMF_VARS" "$W/vars.fd"
    echo "== wifi: QEMU boot $n of the same disk (virtual adapter, serial log $W/serial$n.log)"
    start=$(date +%s)
    timeout --kill-after=10 ${WIFI_TIMEOUT:-400} qemu-system-x86_64 -machine q35 -m 512M $( [ -w /dev/kvm ] && echo -enable-kvm -cpu host ) \
        -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" -drive if=pflash,format=raw,file="$W/vars.fd" \
        -drive format=raw,file="$W/wifi.img" -serial file:"$W/serial$n.log" -display none -net none -no-reboot ${QEMU_EXTRA:-} >"$W/qemu$n.out" 2>&1
    echo "   QEMU ran $(( $(date +%s) - start ))s"
    tr -d '\r' < "$W/serial$n.log" > "$W/clean$n.log"
done
lc() { if grep -qF -- "$2" "$W/clean$1.log"; then echo "PASS $3"; else echo "FAIL $3 (boot $1: no \"$2\")"; rc=1; fi; }
lc 1 "Wi-Fi: no adapter this system has a driver for." "no Wi-Fi hardware in the VM: \"wifi status\" says so"
lc 1 "RESULT wlantest OK interfaces=0" "wlanapi: WlanEnumInterfaces finds no interface"
lc 1 "[wifi] virtual adapter up" "wifi sim: the virtual adapter starts (wifi thread, wlan0)"
lc 1 "RESULT wlanwait not connected" "boot 1: no saved networks, nothing connects by itself"
lc 1 "Portals-WPA2" "wifi scan lists the simulated networks"
lc 1 "not connected: wrong passphrase" "wrong passphrase: reported, no endless retries"
lc 1 "[wifi] connected to \"Portals-WPA2\"" "wifi connect: WPA2-PSK 4-way handshake in the kernel"
lc 1 "IP 10.77.2.100" "DHCP over the encrypted link (wlan0 gets 10.77.2.100)"
lc 1 "RESULT wlantest OK interfaces=1 networks=3 secure=2 connected=1 profiles=1" "wlanapi: interface, 3 networks, the connected one, 1 profile"
lc 1 "[wifi] connected to \"Portals-WPA3\"" "WPA3-SAE in the kernel (P-256 from net/tls)"
lc 1 "RESULT wlanconnect OK ssid=Portals-Open auth=1 cipher=0" "wlanapi: WlanConnect to an open network"
lc 1 "RESULT wlanconnect OK ssid=Portals-WPA2 auth=7 cipher=4" "wlanapi: WlanConnect with a temporary profile (passphrase in the XML)"
lc 1 "RESULT wlanprofile OK set=1 exists=1 protected=1 leaked=0 manual=1 xml=1 connected=1 deleted=1 notif_start=1 notif_complete=1 notif_scan=1 notif_disconnected=1" "wlanapi: WlanSetProfile, WlanGetProfile (key protected, never the passphrase), connect by profile name, notifications, WlanDeleteProfile"
if grep -q "portals123" <(sed -n '/reg query HKLM.SAM.Wlan/,$p' "$W/clean1.log" | grep -v "^wifi\|^wlantest\|^C:\|connect "); then echo "FAIL the passphrase is readable in the registry dump"; rc=1; else echo "PASS the registry holds no passphrase in the clear (machine-key obfuscation)"; fi
lc 1 "reply from 10.77.2.1: time=" "ping the gateway behind the WPA2 access point (CCMP both ways, through wlan0 and the IP stack)"
lc 1 "reply from 10.77.3.1: time=" "ping behind the WPA3 access point"
lc 1 "reply from 10.77.1.1: time=" "ping behind the open access point"
lc 1 "Security    REG_DWORD" "saved networks in HKLM\\SOFTWARE\\Portals\\Wlan\\Profiles"
lc 1 "StateName    REG_SZ    connected" "status in HKLM\\SOFTWARE\\Portals\\Wlan\\Status"
lc 1 "forgot \"Portals-Open\"" "wifi forget"
lc 2 "saved network \"Portals-WPA2\" is in range: connecting" "boot 2: the saved network is joined by itself (PMK from the registry, no passphrase)"
lc 2 "RESULT wlanwait connected ssid=Portals-WPA2" "boot 2: wlanapi sees the automatic connection"
lc 2 "[portals] ACPI power off" "boot 2: shutdown"
if grep -q "panic\|PANIC\|crashed: CPU exception" "$W/clean1.log" "$W/clean2.log"; then echo "FAIL wifi: a crash in the QEMU logs"; rc=1; fi
[ $rc = 0 ] && echo "== wifi: all tests passed" || echo "== wifi: FAILED"
exit $rc
