#!/usr/bin/env python3
"""run.py - real Windows programs on Portals Core (called by run.sh, see there).

Downloads the packages of manifest.txt (SHA-256 checked), unpacks them into a scratch folder, puts the
programs on a data disk (D:), boots out/BOOTX64.EFI in QEMU and compares what each program prints. The
programs run nowhere else than inside QEMU."""
import argparse, glob, hashlib, io, os, re, shutil, socket, subprocess, sys, tarfile, time, urllib.request, zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
CORE = os.path.dirname(os.path.dirname(HERE))
ap = argparse.ArgumentParser()
ap.add_argument('--cache', default=os.environ.get('REALAPPS_CACHE', CORE + '/out/realapps'))
ap.add_argument('--only', default='', help='comma separated: programs (first word of a case) to run')
ap.add_argument('--timeout', type=int, default=int(os.environ.get('TIMEOUT', '600')))
ap.add_argument('--keep', action='store_true', help='keep the downloads and the unpacked files')
a = ap.parse_args(None if __name__ == '__main__' else [])      # (net.py imports this file)
W = a.cache
os.makedirs(W, exist_ok=True)

MANIFEST = {}
for line in open(HERE + '/manifest.txt'):
    if line.strip() and line[0] != '#':
        n, h, u = line.split()
        MANIFEST[n] = (h, u)

class Skip(Exception): pass

def fetch(name):
    sha, url = MANIFEST[name]
    f = f'{W}/dl/{name}' + os.path.splitext(url)[1]
    if not os.path.exists(f):
        os.makedirs(W + '/dl', exist_ok=True)
        try:
            with urllib.request.urlopen(url, timeout=60) as r: data = r.read()
        except Exception as e: raise Skip(f'{name}: download failed ({e})')
        with open(f + '.part', 'wb') as o: o.write(data)
        os.replace(f + '.part', f)
    if hashlib.sha256(open(f, 'rb').read()).hexdigest() != sha:
        os.remove(f)
        raise SystemExit(f'FAIL {name}: the SHA-256 of the download is not the one in manifest.txt')
    d = f'{W}/ex/{name}'
    if os.path.isdir(d): return d
    os.makedirs(d + '.part', exist_ok=True)
    if f.endswith('.exe'): shutil.copy(f, d + '.part/' + url.split('/')[-1])                  # (a setup program as it is: tests/wow64/real.py)
    elif f.endswith('.tgz') or f.endswith('.bz2'):
        with tarfile.open(f) as t: t.extractall(d + '.part', filter='data')
    else:
        with zipfile.ZipFile(f) as z:
            if f.endswith('.conda'):
                pkg = next(n for n in z.namelist() if n.startswith('pkg-'))
                if not shutil.which('zstd'): raise Skip('conda packages need the zstd program')
                tar = subprocess.run(['zstd', '-dqc'], input=z.read(pkg), stdout=subprocess.PIPE, check=True).stdout
                with tarfile.open(fileobj=io.BytesIO(tar)) as t: t.extractall(d + '.part', filter='data')
            else: z.extractall(d + '.part')
    os.rename(d + '.part', d)
    return d

def one(pkg, pattern):
    d = fetch(pkg)
    m = sorted(glob.glob(d + '/' + pattern, recursive=True))
    if not m: raise SystemExit(f'FAIL {pkg}: no {pattern} in the package')
    return m

RT = [('conda-vc14_runtime', '**/vcruntime140.dll'), ('conda-vc14_runtime', '**/vcruntime140_1.dll'), ('conda-vc14_runtime', '**/msvcp140.dll')]
def C(name, toolchain, files, cmds, group='tools', rt=False, live=None, skip=()): return dict(name=name, toolchain=toolchain, files=files, cmds=cmds, group=group, rt=rt, live=live, skip=skip)      # skip: what a copied folder leaves out

def tk_live(q):
    """Type and click like a person, and look at the screen: the canvas must show its shapes, the entry its text."""
    m = q.wait(r'tk ready \S+ b=(\d+),(\d+) c=(\d+),(\d+)')
    if not m: return ['the window did not come up']
    bx, by, cx, cy = map(int, m.groups())
    for k in 'h i spc shift-x'.split(): q.mon('sendkey ' + k)
    time.sleep(3)
    px, bad = q.screen(), []
    for x, y, rgb, what in ((50, 50, (255, 165, 0), 'the orange circle'), (160, 70, (0, 128, 0), 'the green triangle'), (250, 60, (0, 0, 255), 'the blue square'), (5, 5, (255, 255, 255), 'the white canvas')):
        if px(cx + x, cy + y) != rgb: bad.append(f'{what} is not on the screen: {px(cx + x, cy + y)}')
    q.mon('sendkey ret')
    if not q.wait(r'entry=hi X'): bad.append('the typed text did not arrive')
    q.move(bx + 20, by + 20)
    q.mon('mouse_button 1'); q.mon('mouse_button 0')
    if not q.wait(r'button pressed'): bad.append('the click did not press the button')
    q.mon('sendkey q')
    return bad


def places(q, rx):
    """the line that says where the controls are: {name: (x, y)}"""
    m = q.wait(rx)
    return {k: (int(x), int(y)) for k, x, y in re.findall(r'(\w+)=(\d+),(\d+)', m[0])} if m else {}
def expect(q, bad, what, rx):
    if not q.wait(rx, 60): bad.append(what)
def near(p, rgb, tol=3): return all(abs(a_ - b) <= tol for a_, b in zip(p, rgb))

def qt_live(q):
    at = places(q, r'qt ready .*')
    if not at: return ['the window did not come up']
    bad, px = [], q.screen()
    x, y = at['canvas']
    for dx, dy, rgb, what in ((50, 50, (255, 165, 0), 'the orange circle'), (140, 50, (0, 0, 255), 'the blue square'), (5, 110, (255, 255, 255), 'the white canvas')):
        if not near(px(x + dx, y + dy), rgb): bad.append(f'{what} is not on the screen: {px(x + dx, y + dy)}')
    q.keys('shift-h i spc x ret'); expect(q, bad, 'the typed text did not arrive', r'entry=Hi x')
    q.click(at['button'], 20, 12); expect(q, bad, 'the button did not answer', r'button pressed')
    q.click(at['check'], 12, 12); expect(q, bad, 'the check box did not answer', r'check True')
    q.click(at['combo'], 20, 12); time.sleep(1); q.keys('down ret'); expect(q, bad, 'the combo box did not answer', r'combo two')
    q.click(at['list'], 40, 40); expect(q, bad, 'the list did not answer', r'list item 1')
    q.keys('ctrl-h'); expect(q, bad, 'the shortcut did not arrive', r'menu hello')
    q.keys('alt-f'); time.sleep(1); q.keys('d'); time.sleep(3); q.keys('ret'); expect(q, bad, 'the message box did not answer', r'answer Yes')
    q.keys('alt-f'); time.sleep(1); q.keys('q'); expect(q, bad, 'the window did not close', r'closing')
    return bad

def wx_live(q):
    at = places(q, r'wx ready .*')
    if not at: return ['the window did not come up']
    bad = []
    q.keys('shift-h i ret'); expect(q, bad, 'EDIT: the typed text did not arrive', r'entry=Hi')
    q.keys('alt-p'); expect(q, bad, 'BUTTON: Alt+P did not press it', r'button')
    q.click(at['c'], 6, 7); expect(q, bad, 'BUTTON: the check box did not answer', r'check True')
    q.click(at['ch'], 20, 12); time.sleep(1); q.keys('down ret'); expect(q, bad, 'COMBOBOX did not answer', r'choice two')
    q.click(at['sp'], 30, 6); expect(q, bad, 'msctls_updown32 did not answer', r'spin 6')
    q.click(at['tr'], 80, 60); expect(q, bad, 'SysTreeView32 did not answer', r'tree Apple')
    q.click(at['l'], 60, 64); expect(q, bad, 'SysListView32 did not answer', r'list file 1')
    q.click(at['cl'], 8, 42); expect(q, bad, 'LISTBOX (owner drawn) did not answer', r'checklist 2 True')
    q.click(at['rb'], 85, 28); expect(q, bad, 'the radio buttons did not answer', r'radio Green')
    q.click(at['sl'], 200, 12); expect(q, bad, 'msctls_trackbar32 did not answer', r'slider \d+')
    q.click(at['nb'], 15, -20); expect(q, bad, 'ToolbarWindow32 did not answer', r'tool 1')
    q.keys('ctrl-h'); expect(q, bad, 'the accelerator did not arrive', r'menu hello')
    q.keys('alt-f'); time.sleep(1); q.keys('m'); time.sleep(3); q.keys('ret'); expect(q, bad, 'the message box did not answer', r'answer yes')
    q.click(at['nb'], 115, 15); expect(q, bad, 'SysTabControl32 did not answer', r'page 1')
    time.sleep(3)
    px, (x, y) = q.screen(), at['nb']
    for dx, dy, rgb, what in ((84, 118, (255, 165, 0), 'the circle'), (64, 280, (0, 255, 255), 'the region'), (94, 270, (255, 255, 255), 'the hole in the region')):
        if not near(px(x + dx, y + dy), rgb): bad.append(f'{what} is not on the screen: {px(x + dx, y + dy)}')
    q.keys('alt-f4'); expect(q, bad, 'the window did not close', r'closing')
    return bad

def sdl_live(q):
    if not q.wait(r'sdl ready'): return ['the window did not come up']
    bad = []
    m = re.search(r'class pygame, process \d+\) at .* client at (\d+),(\d+)', q.log())
    x, y = int(m[1]), int(m[2])
    px = q.screen()
    if px(x + 100, y + 280) != (0, 200, 0): bad.append(f'the rectangle is not on the screen: {px(x + 100, y + 280)}')
    q.keys('shift-z'); expect(q, bad, 'the key did not arrive', r"key z 'Z'")
    q.click((x, y), 200, 30); expect(q, bad, 'the click did not arrive', r'click \(200, 30\) 1')
    q.keys('f'); expect(q, bad, 'no full screen', r'display mode 640x480'); time.sleep(3)
    px = q.screen()
    if px(100, 280) != (0, 200, 0) or px(320, 470) != (90, 20, 20): bad.append(f'full screen: the picture does not fill it: {px(100, 280)} {px(320, 470)}')
    q.keys('f'); expect(q, bad, 'the display mode did not come back', r'display mode (?!640x480)')
    q.keys('esc'); expect(q, bad, 'the program did not end', r'bye')
    return bad

# cmds: (command line, exit code, [text that must be in the output, or a compiled regular expression])
# %D = the program's folder on D:, D:\w = the files/ folder
R = re.compile
PY = [('conda-python', 'python.exe'), ('conda-python', 'python315.dll'), ('conda-python', 'python3.dll'), ('conda-libzlib', '**/zlib.dll')]
SITE = 'lib/python/site-packages/'
CASES = [
    C('ninja', 'MSVC C++, static CRT', [('ninja', '**/ninja.exe')], [
        (r'%D\ninja.exe --version', 0, ['1.13.2']),
        (r'%D\ninja.exe -C D:\w', 0, ['built c.txt', '[3/3]']),
        (r'%D\ninja.exe -C D:\w', 0, ['ninja: no work to do.'])]),
    C('ripgrep', 'Rust (MSVC)', [('ripgrep', '**/rg.exe')], [
        (r'%D\rg.exe --version', 0, ['ripgrep 1']),
        (r'%D\rg.exe -n --no-heading --color never return D:\w\a.py D:\w\a.c', 0, ['a.py:3:  return x', 'a.c:1:int main']),
        (r'%D\rg.exe nothinglikethis D:\w\a.py', 1, [])]),
    C('ruff', 'Rust (MSVC)', [('ruff', '**/ruff.exe')], [
        (r'%D\ruff.exe --version', 0, ['ruff 0.17.8']),
        (r'%D\ruff.exe check --no-cache --select F --output-format concise D:\w\a.py', 1, ['F401', '`os` imported but unused', 'Found 1 error']),
        (r'%D\ruff.exe format --no-cache --diff D:\w\a.py', 1, ['def f(x):', '1 file would be reformatted'])], 'big'),
    C('uv', 'Rust (MSVC)', [('uv', '**/uv.exe')], [
        (r'%D\uv.exe --version', 0, ['uv 0.14.0']),
        (r'%D\uv.exe --color never --offline python list', 0, ['cpython-3.14', '<download available>'])], 'big'),
    C('just', 'Rust (MSVC)', [('rust-just', '**/just.exe')], [
        (r'%D\just.exe --shell cmd.exe --shell-arg /c -f D:\w\justfile', 0, ['hello from just'])]),
    C('ast-grep', 'Rust (MSVC)', [('ast-grep-cli', '**/sg.exe')], [
        (r'%D\sg.exe run --color never -p "console.log($A)" -r "alert($A)" D:\w\a.ts', 0, ['alert(x+a)'])], 'big'),
    C('fd', 'Rust (MSVC)', [('conda-fd-find', '**/fd.exe')], [(r'%D\fd.exe --color never -e py . D:\w', 0, [r'D:\w\a.py'])]),
    C('hexyl', 'Rust (MSVC)', [('conda-hexyl', '**/hexyl.exe')], [(r'%D\hexyl.exe --color never --border ascii -n 16 D:\w\a.py', 0, ['69 6d 70 6f 72 74 20 6f', 'import o'])]),
    C('dust', 'Rust (MSVC)', [('conda-dust', '**/dust.exe')], [(r'%D\dust.exe -c D:\w', 0, ['a.py', R(r'\u2534 w ')])]),
    C('starship', 'Rust (MSVC)', [('conda-starship', '**/starship.exe')], [(r'%D\starship.exe --version', 0, ['starship 1.28.1'])]),
    C('esbuild', 'Go', [('esbuild', '**/esbuild.exe')], [
        (r'%D\esbuild.exe --version', 0, ['0.28.2']),
        (r'%D\esbuild.exe D:\w\a.ts --minify', 0, ['let o=3;export const f=e=>{console.log(e+o)};f(4);']),
        (r'%D\esbuild.exe D:\w\a.ts --bundle --outfile=C:\bundle.js', 0, ['Done in'])]),
    C('shfmt', 'Go', [('shfmt-py', '**/shfmt.exe')], [(r'%D\shfmt.exe -i 2 D:\w\a.sh', 0, ['if true; then\n  echo hi\nfi'])]),
    C('lefthook', 'Go', [('lefthook', '**/bin/*/lefthook.exe')], [(r'%D\lefthook.exe version', 0, ['2.3.3'])]),
    C('shellcheck', 'Haskell (GHC, mingw)', [('shellcheck-py', '**/shellcheck.exe')], [(r'%D\shellcheck.exe D:\w\a.sh', 1, ['SC2148'])]),
    C('clang-format', 'MSVC C++, vcruntime/msvcp DLLs', [('clang-format', '**/clang-format.exe')], [(r'%D\clang-format.exe D:\w\a.c', 0, ['int main() {\n  int a = 1;\n  return a;\n}'])], rt=True),
    C('lua', 'MSVC C, UCRT DLLs', [('conda-lua', '**/bin/lua.exe'), ('conda-lua', '**/bin/lua.dll')], [
        (r'%D\lua.exe D:\w\lua.lua', 0, ['Lua 5.5\t1,4,9,16,25\t3.142    42|ab   |', 'false\ttable: ', 'popen works', '10\ttrue\tnil\tnosuchfile: No such file or directory'])]),
    C('sqlite3', 'MSVC C, UCRT DLLs', [('conda-sqlite', '**/sqlite3.exe'), ('conda-libsqlite', '**/sqlite3.dll'), ('conda-libzlib', '**/zlib.dll')], [
        (r'cmd /c %D\sqlite3.exe -list C:\q.db ".read D:/w/q.sql"', 0, ['3|6', 'x-y-z']),
        (r'%D\sqlite3.exe -list C:\q.db "select max(a) from t;"', 0, [R(r'^3$', re.M)])]),
    C('7za', 'MSVC C++, vcruntime DLLs', [('conda-7zip', '**/7za.exe')], [
        (r'%D\7za.exe a C:\o.7z D:\w', 0, ['Everything is Ok']),
        (r'%D\7za.exe t C:\o.7z', 0, ['Everything is Ok', R(r'Files: \d\d')]),
        (r'%D\7za.exe x -y -oC:\x7 C:\o.7z w\a.c', 0, ['Everything is Ok']),
        (r'cmd /c type C:\x7\w\a.c', 0, ['int main( ){int  a=1;return a;}']),
        (r'%D\7za.exe t C:\nosuch.7z', 2, ['ERROR'])]),
    C('gperf', 'MSVC C++, vcruntime DLLs', [('conda-gperf', '**/gperf.exe')], [(r'%D\gperf.exe D:\w\words.gperf', 0, ['in_word_set', '#define TOTAL_KEYWORDS 3'])]),
    C('nasm', 'MSVC C, UCRT DLLs', [('conda-nasm', '**/nasm.exe'), ('conda-nasm', '**/ndisasm.exe')], [
        (r'%D\nasm.exe -f bin -o C:\a.bin D:\w\a.asm', 0, []), (r'%D\ndisasm.exe -b 16 C:\a.bin', 0, ['mov eax,0x2a', 'ret'])]),
    C('win_flex', 'MSVC C, UCRT DLLs', [('conda-winflexbison', '**/win_flex.exe')], [(r'%D\win_flex.exe -oC:\lex.c D:\w\a.l', 0, []), (r'cmd /c type C:\lex.c', 0, ['yy_create_buffer'])]),
    C('zstd', 'MSVC C, UCRT DLLs', [('conda-zstd', '**/zstd.exe'), ('conda-zstd', '**/zstd.dll'), ('conda-libzlib', '**/zlib.dll'), ('conda-liblzma', '**/liblzma.dll')], [
        (r'%D\zstd.exe -q -f D:\w\a.py -o C:\a.zst', 0, []), (r'%D\zstd.exe -q -dc C:\a.zst', 0, ['def f( x ):'])]),
    C('xz', 'MSVC C, UCRT DLLs', [('conda-xz-tools', '**/xz.exe'), ('conda-liblzma', '**/liblzma.dll')], [
        (r'%D\xz.exe -k -f D:\w\a.py', 0, []), (r'%D\xz.exe -l D:\w\a.py.xz', 0, ['CRC64']), (r'%D\xz.exe -dc D:\w\a.py.xz', 0, ['def f( x ):'])]),
    C('make', 'mingw-w64 GCC, UCRT', [('conda-make', '**/bin/make.exe'), ('conda-libgcc', '**/libgcc_s_seh-1.dll'), ('conda-libwinpthread', '**/libwinpthread-1.dll')], [
        (r'%D\make.exe -C D:\w', 0, ['hello from make', "Leaving directory 'D:/w'"])]),
    C('less', 'MSVC C, UCRT DLLs', [('conda-less', '**/less.exe')], [(r'cmd /c %D\less.exe D:\w\a.py > C:\l.txt & type C:\l.txt', 0, ['def f( x ):'])]),
    C('tcl', 'MSVC C, UCRT DLLs', [('conda-tcl', '**/tclsh90.exe'), ('conda-libtcl', '**/tcl90.dll'), ('conda-libtommath', '**/tommath.dll'), ('conda-libzlib', '**/zlib.dll')], [
        (r'%D\tclsh90.exe D:\w\t.tcl', 0, ['tcl 9.0.4 Windows NT 42', 'Thu Jan 01 00:00:00 GMT 1970', 'from cmd', 'got hi', 'bye'])]),
    C('tk', 'MSVC C, UCRT DLLs; a GUI program', [('conda-tk', '**/wish90.exe', 'bin'), ('conda-libtk', '**/tcl9tk90.dll', 'bin'), ('conda-libtk', '**/lib/tk9.0', 'lib/tk9.0'), ('conda-libtcl', '**/tcl90.dll', 'bin'),
        ('conda-libtommath', '**/tommath.dll', 'bin'), ('conda-libzlib', '**/zlib.dll', 'bin')], [
        (r'%D\bin\wish90.exe D:\w\tk.tcl', 5, ['tk ready 9.0.4', 'entry=hi X', 'button pressed', 'bye'])], 'gui', live=tk_live),
    C('python', 'MSVC C, UCRT DLLs', [('conda-python', 'python.exe'), ('conda-python', 'python315.dll'), ('conda-python', 'python3.dll'), ('conda-libzlib', '**/zlib.dll')], [
        (r'%D\python.exe --version', 0, ['Python 3.15.3']),
        (r'%D\python.exe D:\w\python.py', 0, ['3.15.3 win32', '[0, 1, 4, 9, 16]', 'child', '42', "3 ['x.txt']", '900150983cd24fb0d6963f7d28e17f72 True', "b'hi'", "b'yo'", 'caught division by zero'])], 'python', rt=True),
    C('python-qt', 'Qt 6.12 Widgets (PySide6; MSVC C++); a GUI program', PY + [('shiboken6', 'shiboken6', SITE + 'shiboken6'), *(('pyside6-essentials', 'PySide6/' + f, SITE + 'PySide6') for f in ('Qt6Core.dll', 'Qt6Gui.dll', 'Qt6Widgets.dll', 'QtCore.pyd', 'QtGui.pyd',
        'QtWidgets.pyd', 'pyside6.abi3.dll', '__init__.py', '_config.py', '_git_pyside_version.py', 'msvcp140.dll', 'msvcp140_1.dll', 'msvcp140_2.dll', 'msvcp140_codecvt_ids.dll')),
        ('pyside6-essentials', 'PySide6/plugins/platforms/qwindows.dll', SITE + 'PySide6/plugins/platforms'), ('pyside6-essentials', 'PySide6/plugins/styles', SITE + 'PySide6/plugins/styles')],
        [(r'%D\python.exe D:\w\qt_t.py', 0, ['qt core 6.12.1', 'app windows windows11', 'bye 0'])], 'qt', rt=True, live=qt_live, skip=('include', '*.lib', '*.pyi')),
    C('python-wx', 'wxWidgets 3.4 (wxPython; MSVC C++), native controls; a GUI program', PY + [('wxpython', 'wx', SITE + 'wx')],
        [(r'%D\python.exe D:\w\wx_t.py', 0, ['wx 4.4.0 msw', 'bye'])], 'wx', rt=True, live=wx_live, skip=('include', 'locale', 'py', 'tools', 'svg', '*.pyi', '*ribbon*', '*webview*', '*html2*', 'libcairo*', 'WebView2*')),
    C('python-sdl', 'SDL 2.32 (pygame-ce; MSVC C); a GUI program', PY + [('pygame-ce', 'pygame', SITE + 'pygame')],
        [(r'%D\python.exe D:\w\sdl_t.py', 0, ['driver windows', 'fullscreen (640, 480) True', 'fullscreen (640, 480) False', 'key escape', 'bye'])], 'sdl', rt=True, live=sdl_live, skip=('tests', 'docs', 'examples', '*.pyi')),
    C('msi-ccswitch', "a Windows Installer package made with WiX 3 (x64, per user), by our msiexec; its program is not started: it needs WebView2", [('cc-switch-setup', '**/*.msi')], [
        (r'C:\PORTALS\SYSTEM\msiexec.exe /i %D\cc-switch-v4.0.47-windows.msi /qn INSTALLDIR=D:\ccs WVRTINSTALLED=1', 0, []),
        (r'cmd /c dir D:\ccs', 0, ['cc-switch.exe', R(r'56\D?966\D?144')]),
        (r'C:\PORTALS\SYSTEM\msiexec.exe /x %D\cc-switch-v4.0.47-windows.msi /qn', 0, []),
        (r'cmd /c if exist D:\ccs\cc-switch.exe (exit 1) else exit 0', 0, [])], 'msi'),
    C('node', 'MSVC C++ (V8), static CRT', [('conda-nodejs', 'node.exe')], [
        (r'%D\node.exe --version', 0, ['v24.24.0']),
        (r'%D\node.exe D:\w\node.js', 0, ['win32 10.0.22631', 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad', 'from cmd', 'worker 6', 'served /x', 'async 33', 'timer', 'exit 0', '1. Januar 1970'])], 'node'),
]

def sh(*c): subprocess.run(c, check=True, stdout=subprocess.DEVNULL)

class Live:
    """the running machine: its serial log, and the QEMU monitor for keys, the mouse and the screen"""
    def __init__(self, out, proc):
        self.out, self.proc, self.pos, self.end = out, proc, 0, time.time() + a.timeout
        self.s = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try: self.s.connect(out + '/mon'); break
            except OSError: time.sleep(0.1)
        self.s.settimeout(0.5)
    def log(self):
        if not os.path.exists(self.out + '/serial.log'): return ''
        return open(self.out + '/serial.log', 'rb').read().decode('utf-8', 'replace').replace('\r', '')
    def wait(self, rx, secs=300):
        limit = min(self.end, time.time() + secs)
        while True:
            over = time.time() >= limit or self.proc.poll() is not None        # looked at before the log: the machine may write its last line and power off in between
            m = re.compile(rx).search(self.log(), self.pos)
            if m: self.pos = m.end(); return m
            if over: return None
            time.sleep(0.5)
    def mon(self, c):
        try:
            self.s.sendall((c + '\n').encode()); time.sleep(0.4)
            self.s.recv(65536)
        except OSError: pass
    def move(self, x, y):
        for _ in range(14): self.mon('mouse_move -100 -100')      # to the corner first, in steps the PS/2 mouse can report
        while x > 0 or y > 0:
            dx, dy = min(x, 100), min(y, 100)
            self.mon(f'mouse_move {dx} {dy}'); x -= dx; y -= dy
    def click(self, at, dx=0, dy=0): self.move(at[0] + dx, at[1] + dy); self.mon('mouse_button 1'); self.mon('mouse_button 0'); time.sleep(0.5)
    def keys(self, ks):
        for k in ks.split(): self.mon('sendkey ' + k)
    def screen(self):
        f = self.out + '/screen.ppm'
        self.mon('screendump ' + f); time.sleep(2)
        d = open(f, 'rb').read()
        h = re.match(rb'P6\s+(\d+)\s+(\d+)\s+255\s', d)
        w, o = int(h[1]), h.end()
        return lambda x, y: tuple(d[o + 3 * (y * w + x):o + 3 * (y * w + x) + 3])

def boot(group, cases, mem, prep=None, pre=(), net=('-net', 'none'), room=24, c_mb=96):
    """prep(folder of the data disk), pre: first lines of the script, net: QEMU's network, room: free MB on D: (net.py), c_mb: size of C:"""
    out = f'{W}/{group}'
    shutil.rmtree(out, ignore_errors=True)
    disk = out + '/d'
    os.makedirs(disk + '/w')
    for f in os.listdir(HERE + '/files'): shutil.copy(HERE + '/files/' + f, disk + '/w/' + f)
    run = []
    for c in cases:
        try:
            d = f"{disk}/{c['name']}"
            os.makedirs(d)
            for pkg, pat, *sub in c['files'] + (RT if c['rt'] else []):
                f, t = one(pkg, pat)[0], d + '/' + (sub[0] if sub else '')
                if os.path.isdir(f): shutil.copytree(f, t, ignore=shutil.ignore_patterns(*c['skip'], '__pycache__')); continue
                os.makedirs(t, exist_ok=True)
                shutil.copy(f, t + '/' + (os.path.basename(f) if sub else os.path.basename(f).lower()))
            if c['name'].startswith('python'):
                shutil.copytree(one('conda-python', 'lib/python')[0], d + '/lib/python', dirs_exist_ok=True, ignore=shutil.ignore_patterns('test', 'idlelib', 'Tools', '__pycache__', 'config-*', 'lib2to3', 'turtledemo', *([] if prep else ['ensurepip'])))
            run.append(c)
        except Skip as e: print(f"SKIP {c['name']}: {e}")
    if not run: return []
    if prep: prep(disk)
    script = ['set NO_COLOR=1', *pre]
    for c in run:
        for cmd, _, _ in c['cmds']: script.append('echo @@CASE ' + c['name']); script.append(cmd.replace('%D', 'D:\\' + c['name']))
    script += ['echo @@CASE end', 'mem', 'shutdown']
    esp = out + '/esp.img'
    sh('truncate', '-s', f'{c_mb}M', esp)
    sh('mformat', '-i', esp, '-T', str(c_mb * 2048), '-h', '64', '-s', '32', '-v', 'PORTALS', '::')
    sh('mmd', '-i', esp, '::/EFI', '::/EFI/BOOT', '::/PORTALS', '::/PORTALS/APPS', '::/PORTALS/SYSTEM')
    sh('mcopy', '-i', esp, CORE + '/out/BOOTX64.EFI', '::/EFI/BOOT/BOOTX64.EFI')
    sh('mcopy', '-i', esp, CORE + '/out/apps/cmd.exe', *([CORE + '/out/apps/certutil.exe', CORE + '/out/apps/regsvr32.exe'] if prep else []), '::/PORTALS/APPS/')
    if prep and os.path.exists(CORE + '/out/system/certs.pem'): sh('mcopy', '-i', esp, CORE + '/out/system/certs.pem', '::/PORTALS/SYSTEM/')
    if group in ('qt', 'wx', 'sdl', 'msi', 'wow64'):                          # the fonts and the DLLs beside the built-in ones, as on an installed system
        sh('mmd', '-i', esp, '::/PORTALS/FONTS')
        sh('mcopy', '-i', esp, *glob.glob(CORE + '/out/fonts/*'), '::/PORTALS/FONTS/')
        sh('mcopy', '-i', esp, *glob.glob(CORE + '/out/system/*.dll'), CORE + '/out/system/msiexec.exe', '::/PORTALS/SYSTEM/')
    if group == 'wow64':                                                 # what 32-bit programs need
        sh('mmd', '-i', esp, '::/PORTALS/SYSWOW64')
        sh('mcopy', '-i', esp, *glob.glob(CORE + '/out/syswow64/*'), '::/PORTALS/SYSWOW64/')
    open(out + '/startup.txt', 'w').write('\n'.join(script) + '\n')
    sh('mcopy', '-i', esp, out + '/startup.txt', '::/PORTALS/STARTUP.TXT')
    sh('python3', CORE + '/tools/mkgpt.py', out + '/c.img', esp)
    os.remove(esp)
    size = sum(os.path.getsize(os.path.join(r, f)) + 8192 for r, _, fs in os.walk(disk) for f in fs)
    sh('mkfs.fat', '-C', '-F', '32', '-n', 'DATA', out + '/d.img', str(max(66 << 10, size * 11 // 10240 + (room << 10))))
    sh('bash', '-c', 'mcopy -s -i "$0" "$1"/* ::/', out + '/d.img', disk)
    shutil.rmtree(disk)
    code = os.environ.get('OVMF_CODE', '/usr/share/OVMF/OVMF_CODE_4M.fd')
    shutil.copy(os.environ.get('OVMF_VARS', '/usr/share/OVMF/OVMF_VARS_4M.fd'), out + '/vars.fd')
    # (numpy needs more than QEMU's default CPU. No AVX2: QEMU 8.2 without KVM reads all of VPMASKMOVD's 32 bytes, also those masked
    # out, and so faults at the end of a buffer where a processor does not; the search functions of Node's C++ library use it)
    q = ['qemu-system-x86_64', '-machine', 'q35', '-m', str(mem), '-smp', '2', *(['-cpu', 'max,-avx2'] if prep else []), '-drive', f'if=pflash,format=raw,readonly=on,file={code}', '-drive', f'if=pflash,format=raw,file={out}/vars.fd',
         '-drive', f'format=raw,file={out}/c.img', '-drive', f'if=none,id=dd,format=raw,file={out}/d.img', '-device', 'virtio-blk-pci,drive=dd', '-serial', f'file:{out}/serial.log',
         '-display', 'none', *net, '-no-reboot', '-monitor', f'unix:{out}/mon,server,nowait'] + os.environ.get('QEMU_EXTRA', '').split()
    p = subprocess.Popen(q, stdout=subprocess.DEVNULL, stderr=open(out + '/qemu.err', 'w'))
    t0 = time.time()
    live = {}
    for c in run:
        if c['live']: live[c['name']] = c['live'](Live(out, p))
    try: p.wait(max(5, a.timeout - (time.time() - t0))); late = False
    except subprocess.TimeoutExpired: late = True; p.kill(); p.wait()
    log = open(out + '/serial.log', 'rb').read().decode('utf-8', 'replace').replace('\r', '')
    print(f'== {group}: {len(run)} programs, {mem} MB, {time.time() - t0:.0f}s' + (' (TIMEOUT)' if late else ''))
    if 'KERNEL PANIC' in log: print('FAIL the kernel panicked'); print(log[-3000:])
    parts = re.split(r'^@@CASE (\S+)\n', log, flags=re.M)[1:]
    texts = {}
    for i in range(0, len(parts) - 1, 2): texts.setdefault(parts[i], []).append(parts[i + 1])
    res = []
    strip = lambda s: re.sub(r'\x1b\[[0-9;?]*[A-Za-z]', '', s)
    for c in run:
        bad = list(live.get(c['name'], []))
        for k, (cmd, code_, want) in enumerate(c['cmds']):
            t = strip(texts.get(c['name'], [])[k]) if k < len(texts.get(c['name'], [])) else ''
            t = t.replace('\nportals> echo', '\n')
            exe = 'cmd.exe' if cmd.startswith('cmd ') else re.match(r'(?:run "[^"]*|\S*)\\([^\s\\"]+)', cmd)[1] if code_ is not None else ''
            ex = re.findall(r'\[portals\] ' + re.escape(exe) + r' exited with code (-?\d+)', t)
            if code_ is not None and (not ex or int(ex[-1]) != code_): bad.append(f'{cmd}: exit code {ex[-1] if ex else "none"}, expected {code_}')
            for w in want:
                if not (w.search(t) if hasattr(w, 'search') else w in t): bad.append(f'{cmd}: no {w.pattern if hasattr(w, "search") else w!r}')
        if bad and not texts.get(c['name']): bad = ['did not run']
        print(('FAIL ' if bad else 'PASS ') + f"{c['name']} ({c['toolchain']}, {len(c['cmds'])} runs)")
        for b in bad: print('     ' + b)
        if bad and texts.get(c['name']): print('\n'.join('     | ' + l[:200] for t in texts[c['name']] for l in strip(t).split('\n')[:25]))
        res.append(not bad)
    for f in ('c.img', 'd.img', 'vars.fd'): os.path.exists(f'{out}/{f}') and os.remove(f'{out}/{f}')
    if late or 'KERNEL PANIC' in log: res.append(False)
    return res

def main():
    only = set(a.only.split(',')) - {''}
    res = []
    for group, mem in (('tools', 1024), ('big', 1024), ('gui', 1024), ('qt', 1024), ('wx', 1024), ('sdl', 1024), ('msi', 1024), ('python', 1024), ('node', 512)):
        cs = [c for c in CASES if c['group'] == group and (not only or c['name'] in only)]
        if cs: res += boot(group, cs, mem, room=160 if group == "msi" else 24)
    if not a.keep: shutil.rmtree(W + '/ex', ignore_errors=True)
    if not res: print('SKIP real programs: nothing could be downloaded'); return 0
    print(f'{sum(res)} of {len(res)} real programs passed')
    return 0 if all(res) else 1

if __name__ == '__main__': sys.exit(main())
