#!/bin/sh
# Boot the Portals ISO in QEMU with UEFI firmware and check it reaches a login prompt.
# Usage: scripts/boot-test.sh out/portals-amd64.hybrid.iso [timeout-seconds]
# Leaves out/boot-serial.log and out/boot-screen.ppm for inspection.
set -eu

iso=${1:?usage: boot-test.sh ISO [TIMEOUT]}
timeout=${2:-600}
out=$(dirname "$iso")
serial="$out/boot-serial.log"
monitor="$out/qemu-monitor.sock"

ovmf_code=/usr/share/OVMF/OVMF_CODE_4M.fd
test -f "$ovmf_code" || ovmf_code=/usr/share/OVMF/OVMF_CODE.fd
ovmf_vars="$out/OVMF_VARS.fd"
cp "$(dirname "$ovmf_code")/$(basename "$ovmf_code" | sed 's/CODE/VARS/')" "$ovmf_vars"

accel=tcg
test -w /dev/kvm && accel=kvm

rm -f "$serial" "$monitor"
qemu-system-x86_64 \
	-machine q35,accel=$accel -m 4096 -smp 2 \
	-drive if=pflash,format=raw,readonly=on,file="$ovmf_code" \
	-drive if=pflash,format=raw,file="$ovmf_vars" \
	-cdrom "$iso" -boot d \
	-device virtio-vga -display none \
	-serial file:"$serial" \
	-monitor unix:"$monitor",server,nowait \
	-daemonize -pidfile "$out/qemu.pid"

# Press Enter at the boot menu in case it waits for a choice.
sleep 20
printf 'sendkey ret\n' | socat - UNIX-CONNECT:"$monitor" >/dev/null 2>&1 || true

start=$(date +%s)
result=fail
while [ $(( $(date +%s) - start )) -lt "$timeout" ]; do
	if grep -q 'login:' "$serial" 2>/dev/null; then
		result=pass
		break
	fi
	sleep 10
done

# Give the desktop a moment, then save a screenshot for the record.
sleep 30
printf 'screendump %s\n' "$out/boot-screen.ppm" | socat - UNIX-CONNECT:"$monitor" >/dev/null 2>&1 || true
sleep 2
printf 'quit\n' | socat - UNIX-CONNECT:"$monitor" >/dev/null 2>&1 || true

echo "boot test: $result (accel=$accel)"
tail -n 20 "$serial" || true
[ "$result" = pass ]
