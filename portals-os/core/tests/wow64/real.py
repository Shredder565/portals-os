#!/usr/bin/env python3
"""real.py HELLO32.EXE - 32-bit Windows programs we did not write, on Portals Core in QEMU (called by run.sh, see there).

Setup programs (7-Zip's own, Inno Setup, NSIS) install, what they installed runs, and is removed again; command-line
programs; a GUI program typed into. The machinery (downloads with a pinned SHA-256, disks, log) is that of
tests/realapps/run.py; the list of files is manifest.txt here. Nothing runs outside QEMU. Options: --only, --keep, --timeout."""
import importlib.util, os, shutil, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
CORE = os.path.dirname(os.path.dirname(HERE))
hello = os.path.abspath(sys.argv.pop(1))
spec = importlib.util.spec_from_file_location('realapps_run', CORE + '/tests/realapps/run.py')
R = importlib.util.module_from_spec(spec); spec.loader.exec_module(R)
R.a = R.ap.parse_args(); R.W = R.a.cache = R.a.cache if os.environ.get('REALAPPS_CACHE') else CORE + '/out/wow64real'
os.makedirs(R.W, exist_ok=True)
for line in open(HERE + '/manifest.txt'):
    if line.strip() and line[0] != '#':
        n, h, u = line.split(); R.MANIFEST[n] = (h, u)

def inno_live(q):
    """the wizard of a setup program made with Inno Setup: folder, tasks, ready, finished. It is Delphi's, so nothing in the log
    says which page is there; Alt+N, Alt+I and Alt+F (Next, Install, Finish) each do something on their own pages only"""
    if not q.wait(r'window \S+ "WizardForm" .*hello-setup|hello-setup\.exe /LOG(?:.*\n)*?.*"WizardForm"'): return ['the wizard did not come up']
    end = min(q.end, time.time() + 300)
    while time.time() < end and q.proc.poll() is None:
        time.sleep(1.5); q.mon('screendump ' + q.out + '/inno.ppm')
        for k in ('alt-n', 'alt-i', 'alt-f'): q.keys(k)
        if q.wait(r'hello-setup\.exe exited', 1): return []
    return ['the wizard did not end']

PF = 'C:\\Program Files (x86)\\'
def until(q, what, cond, secs=240):
    end = min(q.end, time.time() + secs)
    while time.time() < end and q.proc.poll() is None:
        if cond(): return []
        time.sleep(1)
    return [what]

def npp_live(q):
    """Notepad++: its window (a large white page), typing, saving with Ctrl+S, closing with Alt+F4"""
    if not q.wait(r'@@CASE npp\n(?:.*\n)*?.*@@CASE npp\n.*notepad\+\+\.exe'): return ['the installer did not finish']
    def white():
        px = q.screen(); return sum(min(px(x, y)) >= 250 for x in range(200, 700, 50) for y in range(250, 450, 25)) >= 60
    bad = until(q, 'the window did not come up', white)
    q.keys('h e l l o spc 3 2 ret'); time.sleep(2)
    q.mon('screendump ' + q.out + '/npp.ppm'); q.keys('ctrl-s'); time.sleep(3); q.keys('alt-f4')
    if not q.wait(r'notepad\+\+\.exe exited'):
        q.mon('screendump ' + q.out + '/npp-end.ppm'); bad.append('the window did not close')
    return bad

# (an uninstaller goes on in a copy of itself after the program has ended)
def gone(p): return (f'cmd /c for /l %i in (1,1,60) do if exist "{PF}{p}" (D:\\w32\\sleep.exe >nul) else (echo it is gone & exit 0)', 0, ['it is gone'])

I = '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART'
CASES = [
    R.C('ripgrep-32', 'Rust, i686 MSVC', [('ripgrep-i686', '**/rg.exe')], [(r'%D\rg.exe --version', 0, ['ripgrep 14.1.1']), (r'%D\rg.exe -c def D:\w\a.py', 0, []), (r'%D\rg.exe -j2 -l AppName D:\w32', 0, ['hello.iss'])]),
    R.C('jq-32', 'C, i686 mingw', [('jq-i386', '*.exe')], [(r'%D\jq-windows-i386.exe -n "[1,2,3]|add"', 0, ['\n6\n'])]),
    R.C('7zip-32', 'its own setup program; C++, MSVC', [('7zip-x86', '*.exe')], [
        (r'%D\7z2409.exe /S', 0, []),
        (f'run "{PF}7-Zip\\7z.exe" a -mx=1 C:\\t.7z D:\\w', 0, ['Everything is Ok']),
        (f'run "{PF}7-Zip\\7z.exe" t C:\\t.7z', 0, ['Everything is Ok']),
        ('reg query "HKLM\\Software\\WOW6432Node\\7-Zip"', None, ['Program Files (x86)\\7-Zip']),
        (f'run "{PF}7-Zip\\Uninstall.exe" /S', 0, []),
        gone('7-Zip\\7z.exe')]),
    R.C('innosetup', 'Inno Setup 6: Delphi, Pascal script; its compiler, and the wizard of what that makes', [('innosetup', '*.exe')], [
        (r'%D\innosetup-6.3.3.exe ' + I + r' /LOG=C:\inno.log', 0, []),
        (r'cmd /c type C:\inno.log', 0, ['Installation process succeeded.']),
        (f'run "{PF}Inno Setup 6\\ISCC.exe" D:\\w32\\hello.iss', 0, ['Successful compile']),
        (r'C:\T\hello-setup.exe /LOG=C:\T\h.log', 0, []),
        (r'cmd /c type C:\T\h.log', 0, ['Installation process succeeded.', 'Pascal script runs, Win64=1']),
        (f'run "{PF}Hello Inno\\hello.exe"', 0, ['RESULT hello OK']),
        ('reg query "HKLM\\Software\\WOW6432Node\\Hello Inno"', None, ['Program Files (x86)\\Hello Inno']),
        (f'run "{PF}Hello Inno\\unins000.exe" {I}', 0, []),
        gone('Hello Inno')], live=inno_live),
    R.C('npp', 'NSIS; a GUI program in C++, MSVC', [('npp-x86', '*.exe')], [
        (r'%D\npp.8.7.1.installer.exe /S', 0, []),
        (f'run "{PF}Notepad++\\notepad++.exe" -nosession C:\\n.txt', 0, []),
        (r'cmd /c type C:\n.txt', 0, ['hello 32']),
        (f'run "{PF}Notepad++\\uninstall.exe" /S _?={PF}Notepad++', 0, []),
        gone('Notepad++\\notepad++.exe')], live=npp_live),
]

def prep(disk):
    os.makedirs(disk + '/w32')
    shutil.copy(hello, disk + '/w32/hello.exe'); shutil.copy(CORE + '/out/apps/sleep.exe', disk + '/w32/sleep.exe'); shutil.copy(HERE + '/hello.iss', disk + '/w32/hello.iss')

only = set(R.a.only.split(',')) - {''}
res = R.boot('wow64', [c for c in CASES if not only or c['name'] in only], 1024, prep=prep, pre=('mkdir C:\\T', 'cmd /c echo x > C:\\n.txt'), room=64, c_mb=256)
if not R.a.keep: shutil.rmtree(R.W + '/ex', ignore_errors=True)
if not res: print('SKIP real 32-bit programs: nothing could be downloaded'); sys.exit(0)
print(f'{sum(res)} of {len(res)} real 32-bit programs passed')
sys.exit(0 if all(res) else 1)
