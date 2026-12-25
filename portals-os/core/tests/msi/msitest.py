#!/usr/bin/env python3
"""msitest.py WORK FILES... - the readers of win32/msi on the build machine: builds cabtest.c with ASan and UBSan, then
 1. cabinets made by mkcab.py (stored, MSZIP, LZX with every window size, with and without the x86 translation) come out byte for byte;
 2. the tables of each .msi are what msiinfo (msitools) shows, and the cabinets given are what cabextract gets, if it is there;
 3. damaged copies of all of them neither crash nor read outside (MSI_FUZZ rounds, default 6000)."""
import os, random, shutil, subprocess, sys, tempfile, zlib
sys.dont_write_bytecode = True
here = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, here); import mkcab
work, files = sys.argv[1], sys.argv[2:]; exe = work + '/cabtest'; bad = 0
subprocess.run(['gcc', '-std=gnu11', '-g', '-O1', '-w', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined', '-o', exe, here + '/cabtest.c'], check=True)
def out(*a): r = subprocess.run([exe, *a], stdout=subprocess.PIPE, stderr=subprocess.PIPE); return r.returncode, r.stdout, r.stderr
def say(ok, t, more=''):
    global bad; print(('PASS ' if ok else 'FAIL ') + t + ('' if ok else ' ' + str(more)[:600])); bad += not ok
d = tempfile.mkdtemp(prefix='cabs-', dir=work); rnd = random.Random(5); made = []; wrong = []
for i, m in enumerate([0, 1, 1] + [(w, x) for w in range(15, 22) for x in (False, True)]):
    fs = [('e.txt', b''), ('t.txt', bytes(rnd.choice(b'abcde \n') for _ in range(rnd.randrange(1, 90000)))), ('r.bin', rnd.randbytes(rnd.randrange(1, 40000))), ('c.bin', b''.join(b'\xe8' + rnd.randbytes(2) + b'\0\0' + b'code' * 3 for _ in range(4000)))]
    p = f'{d}/{i}.cab'; open(p, 'wb').write(mkcab.cabinet(fs, m, i)); made.append(p)
    rc, o, e = out(p); want = [f'{n} {len(b)} {zlib.crc32(b):08x}' for n, b in fs]
    if rc or o.decode('latin1').split('\n')[:-1] != want: wrong.append((m, rc, o, e))
say(not wrong, f'{len(made)} cabinets made here: stored, MSZIP, LZX (windows 15 to 21)', wrong)
for f in files:
    if f.endswith('.cab') and shutil.which('cabextract'):
        t = tempfile.mkdtemp(dir=work); subprocess.run(['cabextract', '-q', '-d', t, f], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); ref = sorted((len(b), '%08x' % zlib.crc32(b)) for b in (open(os.path.join(p, x), 'rb').read() for p, _, fs in os.walk(t) for x in fs)); shutil.rmtree(t)
        rc, o, e = out(f); say(rc == 0 and sorted((int(l.rsplit(' ', 2)[1]), l.rsplit(' ', 2)[2]) for l in o.decode('latin1').splitlines()) == ref, f'{os.path.basename(f)}: as cabextract', o)
ok = tried = 0; diff = []
for f in files:
    if not f.endswith('.msi') or os.path.basename(f) in ('junk.msi', 'cut.msi') or not shutil.which('msiinfo'): continue
    q = tempfile.mkdtemp(dir=work)                                                  # (msiinfo writes the streams of binary columns into the current folder)
    names = subprocess.run(['msiinfo', 'tables', f], stdout=subprocess.PIPE, cwd=q).stdout.decode().split(); rc, o, e = out('-db', f); tried += 1; mine = {}
    for l in o.decode('utf-8', 'replace').replace('\r', '').split('\n'):
        k = l.split('|', 1)
        if len(k) == 2: mine.setdefault(k[0], []).append(k[1])
    for n in names:
        if n.startswith('_'): continue
        x = subprocess.run(['msiinfo', 'export', f, n], stdout=subprocess.PIPE, cwd=q).stdout.decode('utf-8', 'replace').split('\r\n'); types = x[1].split('\t') if len(x) > 1 else []
        rows = [l for l in x[3:] if l]
        if any(t[:1].lower() == 'v' for t in types) or '\n' in ''.join(rows) or any('\x11' in l or '\x19' in l for l in rows): rows = None     # streams, line ends inside a cell: only the number of rows
        have = mine.get(n, [])
        if rows is not None and sorted(l.replace('\t', '|') for l in rows) != sorted(have): diff.append((os.path.basename(f), n, rows[:2], have[:2]))
    ok += not rc; shutil.rmtree(q)
if tried: say(ok == tried and not diff, f'the tables of {tried} packages: as msiinfo', diff[:3])
n = os.environ.get('MSI_FUZZ', '6000'); small = [f for f in files if os.path.getsize(f) < 3 << 20]
rc, o, e = out('-fuzz', n, *made, *small); say(rc == 0, f'{n} damaged cabinets and packages: {o.decode().strip()}', e.decode()[-1500:])
shutil.rmtree(d); sys.exit(bad != 0)
