#!/usr/bin/env python3
"""nls-test.py - keyboard layouts, SNTP and the board's clock of Portals Core in QEMU, driven like a person (tests/nls/run.sh).
Boot 1: the first-start screen with a German keyboard chosen there; a password typed with it (z and y are swapped); lock,
the layout shown on the sign-in screen and changed there; dead keys, AltGr, Win+Space and Alt+Shift in a window; the time
from an SNTP server of this script that first sends replies that must not be believed. Boot 2: the board's clock has local
time (what Windows leaves behind), the zone and its daylight saving time are remembered."""
import argparse, importlib.util, os, random, re, socket, struct, subprocess, sys, tempfile, threading, time
ap = argparse.ArgumentParser()
for n in ('img', 'code', 'vars', 'log', 'out', 'gui'): ap.add_argument('--' + n, required=True)
ap.add_argument('--phase', type=int, default=1); ap.add_argument('--port', type=int, default=0); ap.add_argument('--timeout', type=int, default=int(os.environ.get('TIMEOUT', '600')))
a = ap.parse_args()
spec = importlib.util.spec_from_file_location('guitest', a.gui); g = importlib.util.module_from_spec(spec); spec.loader.exec_module(g)
AHEAD = 3 * 86400 + 3600                                             # the server's clock is this much ahead
seen = []
def sntp(sock):
    def ts(t): t += 2208988800; return struct.pack('>II', int(t) & 0xFFFFFFFF, int(t % 1 * 2 ** 32))
    while True:
        p, who = sock.recvfrom(1024)
        t = time.time() + AHEAD
        seen.append(p)
        bad = time.time() + 40 * 86400
        def reply(when, nonce=p[40:48], head=b'\x24\x02\x06\xec'): return head + bytes(8) + b'TEST' + ts(when - 60) + nonce + ts(when) + ts(when)
        sock.sendto(b'x' * 7, who); sock.sendto(os.urandom(48), who)                    # rubbish, a guess without our number, an echo of the question
        sock.sendto(reply(bad, os.urandom(8)), who); sock.sendto(p, who)
        sock.sendto(reply(t), who); sock.sendto(reply(bad), who)                          # the answer, and a late second one
results = []
def check(name, ok, detail=''): print('%s %s%s' % ('PASS' if ok else 'FAIL', name, ' (%s)' % detail if detail and not ok else ''), flush=True); results.append(bool(ok))
tmp = tempfile.mkdtemp(prefix='portals-nls-')
extra = ['-net', 'none']
if a.phase == 1:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(('127.0.0.1', a.port)); threading.Thread(target=sntp, args=(s,), daemon=True).start()
    extra = ['-nic', 'user,model=e1000']
else: extra += ['-rtc', 'base=2027-07-15T12:00:00,clock=vm']
q = subprocess.Popen(['qemu-system-x86_64', '-machine', 'q35', '-m', '512M', '-smp', '2', '-drive', 'if=pflash,format=raw,readonly=on,file=' + a.code, '-drive', 'if=pflash,format=raw,file=' + a.vars, '-drive', 'format=raw,file=' + a.img,
    *extra, '-display', 'none', '-no-reboot', '-chardev', f'socket,id=s,path={tmp}/ser,server=on,wait=on', '-serial', 'chardev:s', '-monitor', f'unix:{tmp}/mon,server=on,wait=off'], stdin=subprocess.DEVNULL)
try:
    ser = g.Serial(tmp + '/ser', a.log); mon = g.Monitor(tmp + '/mon'); d = g.Desktop(mon, tmp, a.out); pos = 0
    def wait(pattern, t=60):
        global pos
        m, p = ser.wait_re(pattern, t, pos)
        if m: pos = p
        return m
    def keys(*ks):
        for k in ks: d.key(k); time.sleep(0.05)
    def chars(*ks):                                                   # what the window got for these keys
        global pos
        pos = len(ser.text()); keys(*ks); time.sleep(1.2)
        return re.findall(r'KBD (?:sys)?(char|dead) ([0-9A-F]+)', ser.text()[pos:])
    if a.phase == 1:
        m = wait(r'\[logon\] screen oobe .*f0=(\d+),(\d+) f1=(\d+),(\d+) f2=(\d+),(\d+)', 300); k = wait(r'\[logon\] keyboard US, previous=(\d+),(\d+) next=(\d+),(\d+)', 10)
        check('the first-start screen shows the keyboard layout', bool(m and k))
        time.sleep(1); d.home()
        for _ in range(8):
            d.click(int(k[3]), int(k[4])); n = wait(r'\[logon\] keyboard ([^\r\n]+)', 10)
            if n and n[1].startswith('German'): break
        check('... and changes it (German)', n and n[1].startswith('German'), n and n[1])
        d.screenshot('nls-1-first-start')
        d.click(int(m[1]), int(m[2])); keys('m', 'a', 'x')
        PW = ['z', 'y', 'minus', 'alt_r-q', 'semicolon', 'equal', 'e']                      # on a German keyboard: y z ß @ ö é
        for f in (3, 5): d.click(int(m[f]), int(m[f + 1])); keys(*PW)
        keys('ret')
        check('an account whose password was typed with it', wait(r'max signed in', 90) is not None)
        m = wait(r'KBD ready user max layouts (\d) active (\S+)', 60)
        check("the new user's layouts: German first, then US", m and m[1] == '2' and m[2] == '00000407', m and m[0])
        check('SendInput with KEYEVENTF_UNICODE', wait(r'KBD char 4E2D', 20) is not None)
        time.sleep(1)
        def codes(s): return [('char', '%04X' % ord(c)) for c in s]
        got = chars('y', 'z', 'shift-7', 'semicolon', 'alt_r-e', 'alt_r-q'); check('German: z y / ö and AltGr: € @', got == codes('zy/ö€@'), got)
        got = chars('equal', 'e', 'grave_accent', 'a', 'grave_accent', 'x', 'grave_accent', 'spc')
        check('dead keys: é â, ^ and x where there is no such letter, ^ and space', [x for x in got if x[0] == 'char'] == codes('éâ^x^') and [x[1] for x in got if x[0] == 'dead'] == ['00B4', '005E', '005E', '005E'], got)
        got = chars('ctrl-c', 'ctrl-y'); check('Ctrl+C, Ctrl+Z follow the letters of the layout', got == [('char', '0003'), ('char', '001A')], got)
        pos = len(ser.text()); keys('meta_l-spc'); m = wait(r'KBD layout 04090409 00000409', 15); got = chars('y', 'z', 'alt_r-e')
        check('Win+Space: the next layout, the window gets WM_INPUTLANGCHANGE', m is not None and got[:2] == codes('yz'), got)
        pos = len(ser.text()); keys('alt-shift'); check('Alt+Shift: back again', wait(r'KBD layout 04070407 00000407', 15) is not None)
        got = chars('caps_lock', 'semicolon', 'shift-semicolon', '1', 'caps_lock'); check('Caps Lock: letters only', got == codes('Öö1'), got)
        # the sign-in screen
        pos = len(ser.text()); keys('meta_l-l'); wait(r'\[logon\] screen lock', 30); time.sleep(1); keys('spc')
        m = wait(r'\[logon\] screen signin', 30); k = wait(r'\[logon\] keyboard (\S+) at (\d+),(\d+)', 10); time.sleep(1.5)
        check('the sign-in screen shows the layout', k and k[1] == 'German', k and k[0])
        d.screenshot('nls-2-sign-in')
        d.click(int(k[2]), int(k[3])); n = wait(r'\[logon\] keyboard ([^\r\n]+)', 10); check('... a click takes the next one', n and n[1].strip() == 'US', n and n[1])
        m = re.findall(r'\[logon\] screen signin .*password=(\d+),(\d+)', ser.text())[-1]
        d.click(int(m[0]), int(m[1])); keys(*PW, 'ret'); check('the same keys on the US layout are another password', wait(r'The password is incorrect', 60) is not None)
        time.sleep(3); keys('meta_l-spc'); time.sleep(0.5); keys(*PW, 'ret'); check('Win+Space back to German, and the password is right', wait(r'the session of max is unlocked', 60) is not None)
        # the time
        m = re.search(r'10\.0\.2\.2:%d: the clock was (\d+)\.\d+ s slow' % a.port, ser.text()) or wait(r'10\.0\.2\.2:%d: the clock was (\d+)\.\d+ s slow' % a.port, 60)
        check('SNTP: the clock is set; replies that are not ours, rubbish and a second answer are not believed', m and abs(int(m[1]) - AHEAD) < 20, m and m[0])
        check('SNTP: the question tells nobody our clock', seen and all(len(p) == 48 and p[0] == 0x23 and p[1:40] == bytes(39) and any(p[40:48]) for p in seen))
        mon.cmd('system_powerdown')
    else:
        m = wait(r'TIME utc (\S+ \S+) local (\S+)', 300)
        check('the board has local time (12:00 in Berlin, summer): 10:00 UTC', m and m[1].startswith('2027-07-15 10:0') and m[2].startswith('12:0'), m and m[0])
        m = wait(r'TIME utc (\S+ \S+) local (\S+)', 60)
        check('... a zone change keeps UTC and moves the local time', m and m[1].startswith('2027-07-15 10:0') and m[2].startswith('06:0'), m and m[0])
    check('shutdown', wait(r'ACPI power off', 120) is not None)
    check('no crash', 'crashed' not in ser.text())
finally:
    try: q.wait(10)
    except subprocess.TimeoutExpired: q.kill()
print('%d of %d checks passed' % (sum(results), len(results)))
sys.exit(0 if all(results) and results else 1)
