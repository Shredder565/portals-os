#!/usr/bin/env bash
# run.sh [OUT_DIR] - the web engine (core/web) and the browser Dimensions (core/apps/dimensions):
#   1. on this machine, the engine compiled with ASan and UBSan: tests/web/js/core.js (the language),
#      tests/web/cases/*.txt (parser, style, layout, pixels, forms, scripts, requests; the format is told in basic.txt)
#   2. a fuzz loop over damaged pages, scripts, style sheets, pictures and answers (WEB_FUZZ seconds, default 60; WEB_SEED)
#   3. Dimensions in QEMU against tests/web/server.py (browser-test.py): TLS, pictures, scripts, links, history, find, forms,
#      cookies, wrong certificates, http only after a question, tabs, a hanging script. WEB_QEMU=0 leaves this out.
# Work files and screenshots: $W (default /tmp/web-test); TIMEOUT (seconds, default 1200) bounds the QEMU part.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
O=$(cd "${1:-$core/out}" 2>/dev/null && pwd) || O="$core/out"
W=${W:-/tmp/web-test}
HOSTCC=${HOSTCC:-gcc}
rm -rf "$W"; mkdir -p "$W/obj" "$W/corpus" "$W/shots"
rc=0
echo "== web: the engine on this machine (ASan + UBSan)"
python3 "$core/web/tools/mkjs.py"
FL=(-std=gnu11 -g -O1 -Wall -Wextra -Wno-trigraphs -Wno-format-truncation -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
cc_() { "$HOSTCC" "${FL[@]}" "$@" || { echo "FAIL web: $* does not compile"; exit 1; }; }
for f in "$core"/web/*.c; do cc_ -c "$f" -o "$W/obj/$(basename "${f%.c}").o"; done
cc_ -DPNG_HOST_TEST -I"$core/tests/gui" -c "$core/win32/gui/user/png.c" -o "$W/obj/png.o"
cc_ -DPORTALS_WEB_BUILD -c "$core/win32/mf/user/jpegdec.c" -o "$W/obj/jpegdec.o"
cc_ -c "$core/net/http/inflate.c" -o "$W/obj/inflate.o"
cc_ "$here/webtest.c" "$W"/obj/*.o -lm -o "$W/webtest"
part() { local name=$1; shift; if "$@" > "$W/$name.log" 2>&1; then echo "PASS web $name: $(tail -1 "$W/$name.log")"; else echo "FAIL web $name:"; head -60 "$W/$name.log"; rc=1; fi; }
part javascript "$W/webtest" js "$here/js/core.js"
part pages "$W/webtest" cases "$here"/cases/*.txt
cp "$here"/cases/*.txt "$here"/js/*.js "$here"/corpus/* "$W/corpus/" 2>/dev/null
seed=${WEB_SEED:-$([ -n "${GITHUB_ACTIONS:-}" ] && echo 1 || date +%s)}     # a release build is judged on the same input every time
WEB_FUZZ_OUT="$W/last-input.bin" part fuzz timeout 900 "$W/webtest" fuzz "${WEB_FUZZ:-60}" "$seed" "$W/corpus"
grep -h "^fuzz:" "$W/fuzz.log"
[ "${WEB_QEMU:-1}" = 1 ] || exit $rc

OVMF_CODE=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
for t in mformat mcopy qemu-system-x86_64 python3; do command -v $t >/dev/null || { echo "SKIP web (QEMU): missing $t"; exit $rc; }; done
python3 -c 'import cryptography' 2>/dev/null || { echo "SKIP web (QEMU): python3-cryptography is needed for the test certificates"; exit $rc; }
for f in BOOTX64.EFI system/explorer.exe apps/dimensions.exe apps/run.exe apps/certutil.exe; do [ -f "$O/$f" ] || { echo "FAIL web: $O/$f not found (run ./build.sh)"; exit 1; }; done
echo "== web: Dimensions in QEMU ($W)"
python3 "$core/tests/net/tls/mkcerts.py" "$W/pki" http://portals-tls.example:1 >/dev/null || { echo "FAIL web: no certificates"; exit 1; }
cp "$W/pki/roots.pem" "$W/TESTROOT.PEM"
img="$W/esp.img"
truncate -s 48M "$img"
mformat -i "$img" -T 98304 -h 64 -s 32 -v PORTALS ::
mmd -i "$img" ::/EFI ::/EFI/BOOT ::/PORTALS ::/PORTALS/APPS ::/PORTALS/SYSTEM ::/PORTALS/FONTS
mcopy -i "$img" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$img" "$O"/apps/{dimensions,run,settings,terminal,taskmgr,notepad,certutil}.exe "$W/TESTROOT.PEM" ::/PORTALS/APPS/
mcopy -i "$img" "$O"/system/explorer.exe "$O"/system/*.dll ::/PORTALS/SYSTEM/
[ -f "$O/system/certs.pem" ] && mcopy -i "$img" "$O/system/certs.pem" ::/PORTALS/SYSTEM/
ls "$O"/fonts/*.ttf >/dev/null 2>&1 && mcopy -i "$img" "$O"/fonts/* ::/PORTALS/FONTS/
printf 'ver\r\n' > "$W/startup.txt"
mcopy -i "$img" "$W/startup.txt" ::/PORTALS/STARTUP.TXT
python3 "$core/tools/mkgpt.py" "$W/web.img" "$img" >/dev/null
rm -f "$img"
cp "$OVMF_VARS" "$W/vars.fd"
timeout -k 20 "${TIMEOUT:-1200}" python3 "$here/browser-test.py" --img "$W/web.img" --work "$W" --code "$OVMF_CODE" --vars "$W/vars.fd" || rc=1
exit $rc
