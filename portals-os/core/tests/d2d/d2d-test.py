#!/usr/bin/env python3
"""d2d-test.py - boot the Direct2D test image in QEMU and check it: the "D2DTEST PASS/FAIL" lines of d2dtest.exe on the serial
console, then the picture that d2ddemo.exe draws through an HWND target, a DXGI swap chain and a DC target (a screendump of
each -> OUT/NAME.png, pixels at known places). Prints PASS/FAIL lines; exits 1 on any failure. QEMU is always ended (only
the process started here). Standard library only."""
import argparse, os, re, shlex, socket, struct, subprocess, sys, tempfile, threading, time, zlib

def connect(path, timeout=30):
    end = time.time() + timeout
    while True:
        try: s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); s.connect(path); return s
        except OSError:
            if time.time() > end: raise
            time.sleep(0.05)
class Serial:
    def __init__(self, path, log):
        self.sock = connect(path); self.log = open(log, 'wb'); self.buf = b''; self.lock = threading.Lock(); threading.Thread(target=self._read, daemon=True).start()
    def _read(self):
        while True:
            try: d = self.sock.recv(4096)
            except OSError: return
            if not d: return
            with self.lock: self.buf += d; self.log.write(d); self.log.flush()
    def text(self):
        with self.lock: return self.buf.decode('utf-8', 'replace').replace('\r', '')
    def wait(self, rx, timeout, alive):
        end = time.time() + timeout
        while time.time() < end:
            m = re.search(rx, self.text())
            if m: return m
            if not alive(): time.sleep(0.5); return re.search(rx, self.text())
            time.sleep(0.2)
        return None
class Monitor:
    def __init__(self, path): self.sock = connect(path); self._prompt()
    def _prompt(self):
        d = b''; self.sock.settimeout(60)
        while not d.endswith(b'(qemu) '):
            c = self.sock.recv(4096)
            if not c: break
            d += c
    def cmd(self, c): self.sock.sendall(c.encode() + b'\n'); self._prompt()
def read_ppm(path):
    d = open(path, 'rb').read(); m = re.match(rb'P6\s+(\d+)\s+(\d+)\s+(\d+)\s', d); w, h = int(m[1]), int(m[2]); return w, h, d[m.end():m.end() + w * h * 3]
def write_png(path, w, h, px):
    raw = b''.join(b'\0' + px[y * w * 3:(y + 1) * w * 3] for y in range(h)); ch = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + ch(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) + ch(b'IDAT', zlib.compress(raw, 6)) + ch(b'IEND', b''))
results = []
def check(ok, name, detail=''): results.append(bool(ok)); print('%s d2d %s%s' % ('PASS' if ok else 'FAIL', name, ' (' + detail + ')' if detail else ''), flush=True)

# places in the picture (d2ddemo.cpp, scene::draw) and their colours
SPOTS = [((40, 160), 0xD03020, 'a red rectangle'), ((95, 200), 0x686838, 'half green over it'), ((145, 245), 0x7ACAA0, 'half green over the background'), ((250, 180), 0x2060C0, 'a rounded rectangle'), ((191, 141), 0xF4F4F0, 'its round corner'),
         ((250, 235), 0x202020, 'the outline of a rectangle'), ((250, 245), 0xF4F4F0, 'nothing inside the outline'), ((500, 200), 0x8AAAD8, 'a layer of half opacity'), ((540, 200), 0xFAFAF8, 'the next shape in the layer'), ((465, 145), 0xF4F4F0, 'outside the mask of the layer'),
         ((400, 303), 0xE0D0F0, 'a bitmap brush in a clip'), ((360, 303), 0xF4F4F0, 'outside the clip'), ((5, 0), 0x3A6EA5, 'where the gradient begins'), ((5, 60), 0x85A9CD, 'its middle'), ((250, 450), 0xFFFFFF, 'the page of the paragraph')]
def picture(name, w, h, px):
    X0, Y0 = 61, 72                                          # the client area: the window is at (60, 40), its frame 1 pixel, its caption 32
    def at(x, y): i = ((Y0 + y) * w + X0 + x) * 3; return px[i], px[i + 1], px[i + 2]
    wrong = []
    for (x, y), c, what in SPOTS:
        p = at(x, y)
        if max(abs(p[0] - (c >> 16)), abs(p[1] - (c >> 8 & 255)), abs(p[2] - (c & 255))) > 3: wrong.append('%s at (%d, %d): %02x%02x%02x, expected %06x' % ((what, x, y) + p + (c,)))
    check(not wrong, '%s: %d places of the picture have their colours' % (name, len(SPOTS)), '; '.join(wrong))
    def count(x0, y0, x1, y1, f): return sum(1 for y in range(y0, y1) for x in range(x0, x1) if f(*at(x, y)))
    n = count(160, 15, 480, 105, lambda r, g, b: min(r, g, b) > 240); check(1200 < n < 4000, '%s: the heading' % name, '%d white pixels' % n)
    dark = count(25, 305, 335, 400, lambda r, g, b: max(r, g, b) < 90); red = count(25, 305, 335, 400, lambda r, g, b: r > 180 and g < 110 and b < 100); check(900 < dark < 4500 and 40 < red < 600, '%s: the paragraph, one word of it red' % name, '%d dark, %d red pixels' % (dark, red))
    line = max(count(25, y, 335, y + 1, lambda r, g, b: max(r, g, b) < 60) for y in range(305, 400)); check(line >= 60, '%s: a word is underlined' % name, 'longest row %d pixels' % line)

def main():
    ap = argparse.ArgumentParser()
    for a in ('--img', '--code', '--vars', '--out'): ap.add_argument(a, required=True)
    ap.add_argument('--timeout', type=int, default=900); ap.add_argument('--extra', default=''); ap.add_argument('--smp', default='2'); a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True); tmp = tempfile.mkdtemp(prefix='portals-d2d-'); sp, mp = tmp + '/serial', tmp + '/monitor'
    cmd = ['qemu-system-x86_64', '-machine', 'q35', '-m', '512M', '-smp', a.smp, '-drive', 'if=pflash,format=raw,readonly=on,file=' + a.code, '-drive', 'if=pflash,format=raw,file=' + a.vars, '-drive', 'format=raw,snapshot=on,file=' + a.img,
           '-display', 'none', '-net', 'none', '-no-reboot', '-chardev', 'socket,id=ser,path=%s,server=on,wait=off' % sp, '-serial', 'chardev:ser', '-monitor', 'unix:%s,server,nowait' % mp] + shlex.split(a.extra)
    if os.access('/dev/kvm', os.W_OK): cmd += ['-enable-kvm', '-cpu', 'host']
    q = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); alive = lambda: q.poll() is None; end = time.time() + a.timeout; left = lambda: max(30, end - time.time())
    try:
        ser = Serial(sp, a.out + '/serial.log'); mon = Monitor(mp)
        m = ser.wait(r'D2DTEST RESULT ok=(\d+) failed=(\d+)', left(), alive); fails = re.findall(r'D2DTEST FAIL ([^\n]*)', ser.text())
        check(m and m[2] == '0' and int(m[1]) >= 180, 'd2dtest.exe: %s checks passed, %s failed' % ((m[1], m[2]) if m else ('?', '?')), '; '.join(fails[:12]) if m else 'no result line; the log ends: ' + ' | '.join(ser.text().strip().split('\n')[-4:]))
        for name in ('hwnd', 'dxgi', 'dc'):
            m = ser.wait(r'D2DTEST demo-%s (?:done frames=(\d+) ms=([\d.]+)|FAIL ([^\n]*))' % name, left(), alive)
            if not m or m[3]: check(False, '%s: the demo draws its frames' % name, m[3] if m else 'no line; the log ends: ' + ' | '.join(ser.text().strip().split('\n')[-3:])); continue
            check(True, '%s: %s frames, %s ms each' % (name, m[1], m[2])); time.sleep(2.5)                                # the compositor shows the last one
            ppm = tmp + '/%s.ppm' % name; mon.cmd('screendump ' + ppm); time.sleep(0.5); w, h, px = read_ppm(ppm); write_png(a.out + '/%s.png' % name, w, h, px); picture(name, w, h, px)
            m = ser.wait(r'D2DTEST demo-%s (?:exit refs=(\d+),(\d+)|FAIL ([^\n]*))' % name, min(90, left()), alive); check(m and m[1] == '0' and m[2] == '0', '%s: resized, and everything released' % name, m[0] if m else 'no exit line')
        check(ser.wait(r'ACPI power off', min(120, left()), alive), 'shutdown')
        try: q.wait(timeout=30)
        except subprocess.TimeoutExpired: pass
    finally:
        if q.poll() is None: q.kill()
        q.wait()
    print('== d2d in QEMU: %d of %d checks passed' % (sum(results), len(results)), flush=True); sys.exit(0 if results and all(results) else 1)
main()
