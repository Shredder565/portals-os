#!/usr/bin/env python3
"""mkpkg.py OUT_DIR - makes the .msi packages of the tests with wixl and msibuild (msitools). ca.dll and ca.exe must be in OUT_DIR."""
import os, random, struct, subprocess, sys
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mkcab
O = os.path.abspath(sys.argv[1]); W = O + '/src'; os.makedirs(W, exist_ok=True)
G = lambda n: '%08X-1111-4222-8333-0123456789AB' % n
UP = G(0xAA)
rnd = random.Random(7)
data = {'readme.txt': b'Read me, version 1\r\n', 'readme2.txt': b'Read me, version 2\r\n', 'big.dat': bytes(rnd.choice(b'abcdefgh ') for _ in range(300000)), 'rnd.dat': rnd.randbytes(70000), 'empty.dat': b'', 'extra.txt': b'the extra feature\r\n', 'rare.txt': b'rare', 'old.txt': b'only in 1.0', 'new.txt': b'only in 2.0', 'keep.txt': b'permanent'}
for n, d in data.items(): open(f'{W}/{n}', 'wb').write(d)

def package(name, ver, code, comps, extra='', seq='', media='<Media Id="1" Cabinet="a.cab" EmbedCab="yes"/>', scope='perMachine', up=UP, root='ProgramFiles64Folder', features=None, title='Portals Test'):
    ids = [c.split('Id="')[1].split('"')[0] for c in comps]
    if features is None: features = '<Feature Id="Main" Title="Main" Level="1">' + ''.join(f'<ComponentRef Id="{i}"/>' for i in ids) + '</Feature>'

    x = f'''<?xml version="1.0"?><Wix xmlns="http://schemas.microsoft.com/wix/2006/wi"><Product Id="{{{code}}}" Name="{title}" Language="1033" Version="{ver}" Manufacturer="Portals Tests" UpgradeCode="{{{up}}}">
<Package InstallerVersion="500" Compressed="yes" InstallScope="{scope}"/>{media}
<Directory Id="TARGETDIR" Name="SourceDir"><Directory Id="{root}"><Directory Id="INSTALLDIR" Name="MsiTest"><Directory Id="SUB" Name="Sub folder"/>{"".join(c for c in comps if 'INDIR="SUB"' not in c)}</Directory></Directory><Directory Id="ProgramMenuFolder"/></Directory>
{features}{extra}<InstallExecuteSequence>{seq}</InstallExecuteSequence></Product></Wix>'''
    open(f'{W}/{name}.wxs', 'w').write(x)
    subprocess.run(['wixl', '-a', 'x64', '-o', f'{O}/{name}.msi', f'{name}.wxs'], check=True, cwd=W)
def comp(i, n, body, perm=''): return f'<Component Id="{i}" Guid="{{{G(n)}}}" Win64="yes"{perm}>{body}</Component>'
def fil(i, src, name=None, key='yes', more=''): return f'<File Id="{i}" Source="{src}" Name="{name or src}" KeyPath="{key}">{more}</File>'
def table(msi, name, cols, types, key, rows):
    p = f'{W}/{name}.idt'
    open(p, 'w', newline='').write('\t'.join(cols) + '\r\n' + '\t'.join(types) + '\r\n' + '\t'.join([name] + key) + '\r\n' + ''.join('\t'.join(map(str, r)) + '\r\n' for r in rows))
    subprocess.run(['msibuild', f'{O}/{msi}.msi', '-i', p], check=True, stdout=subprocess.DEVNULL)

reg = '''<RegistryKey Root="HKLM" Key="SOFTWARE\\MsiTest"><RegistryValue Name="Dir" Type="string" Value="[INSTALLDIR]"/><RegistryValue Name="File" Type="string" Value="[#readme]"/><RegistryValue Name="Num" Type="integer" Value="42"/>
<RegistryValue Name="FromDll" Type="string" Value="[FROMDLL]"/></RegistryKey>'''
base = [comp('cReadme', 1, fil('readme', 'readme.txt') + '<Shortcut Id="s1" Directory="ProgramMenuFolder" Name="Msi Test" Description="A test" Target="[INSTALLDIR]readme.txt" WorkingDirectory="INSTALLDIR"/>'), comp('cBig', 2, fil('big', 'big.dat') + fil('rnd', 'rnd.dat', key='no') + fil('empty', 'empty.dat', key='no')),
        comp('cReg', 3, reg), comp('cOld', 4, fil('oldf', 'old.txt')), comp('cKeep', 5, fil('keep', 'keep.txt'))]
opt = [comp('cExtra', 6, fil('extra', 'extra.txt')), comp('cRare', 7, fil('rare', 'rare.txt'))]
feats = '<Feature Id="Main" Title="Main" Level="1">' + ''.join(f'<ComponentRef Id="{i}"/>' for i in ('cReadme', 'cBig', 'cReg', 'cOld', 'cKeep')) + '<Feature Id="Extra" Title="Extra" Level="1"><ComponentRef Id="cExtra"/></Feature><Feature Id="Rare" Title="Rare" Level="1000"><ComponentRef Id="cRare"/></Feature></Feature>'
ca = '''<Binary Id="cadll" SourceFile="../ca.dll"/><CustomAction Id="SetIt" BinaryKey="cadll" DllEntry="SetIt"/><CustomAction Id="WriteIt" BinaryKey="cadll" DllEntry="WriteIt" Execute="deferred" Impersonate="no"/>
<CustomAction Id="UndoIt" BinaryKey="cadll" DllEntry="UndoIt" Execute="rollback" Impersonate="no"/>'''
caseq = '<Custom Action="SetIt" After="CostFinalize">NOT Installed</Custom><Custom Action="WriteIt" After="InstallFiles">NOT Installed</Custom>'
rmdef = '<MajorUpgrade DowngradeErrorMessage="A newer version of [ProductName] is already installed."/>'
def query(msi, q): subprocess.run(['msibuild', f'{O}/{msi}.msi', '-q', q], check=True, stdout=subprocess.DEVNULL)
def tables(msi):
    for i, n, v in (('rBin', 'Bin', '#x0A1BFF'), ('rExp', 'Exp', '#%%SystemRoot%\\x'), ('rMul', 'Multi', 'one[~]two'), ('rHash', 'Hash', '##5')):
        query(msi, f"INSERT INTO `Registry` (`Registry`, `Root`, `Key`, `Name`, `Value`, `Component_`) VALUES ('{i}', 2, 'SOFTWARE\\MsiTest', '{n}', '{v}', 'cReg')")
    query(msi, "UPDATE `Component` SET `Attributes`=272 WHERE `Component`='cKeep'")            # permanent
    table(msi, 'IniFile', ['IniFile', 'FileName', 'DirProperty', 'Section', 'Key', 'Value', 'Action', 'Component_'], ['s72', 'l255', 'S72', 'l96', 'l128', 'l255', 'i2', 's72'], ['IniFile'],
          [('i1', 'test.ini', 'INSTALLDIR', 'Main', 'Path', '[INSTALLDIR]x', 0, 'cReadme'), ('i2', 'test.ini', 'INSTALLDIR', 'Main', 'Tag', 'b', 3, 'cReadme')])
    table(msi, 'Environment', ['Environment', 'Name', 'Value', 'Component_'], ['s72', 'l255', 'L255', 's72'], ['Environment'], [('e1', '=-*MSITEST_HOME', '[INSTALLDIR]', 'cReadme'), ('e2', '=-*Path', '[~];[INSTALLDIR]', 'cReadme')])
    for a, n in (('WriteIniValues', 5150), ('RemoveIniValues', 3050), ('WriteEnvironmentStrings', 5160), ('RemoveEnvironmentStrings', 3060)):
        subprocess.run(['msibuild', f'{O}/{msi}.msi', '-q', f"INSERT INTO `InstallExecuteSequence` (`Action`, `Sequence`) VALUES ('{a}', {n})"], check=True, stdout=subprocess.DEVNULL)

# 1.0 and 2.0 (a major upgrade) of a product for the whole computer
package('v1', '1.0.0', G(0x100), base + opt, ca + rmdef, caseq, features=feats); tables('v1')
v2 = [c.replace('readme.txt" Name="readme.txt"', 'readme2.txt" Name="readme.txt"') for c in base if 'cOld' not in c] + [comp('cNew', 8, fil('newf', 'new.txt'))]
package('v2', '2.0.0', G(0x200), v2, ca + rmdef, caseq); tables('v2')
# for damage: everything but the DLL (whose code would run damaged, too)
package('plain', '1.0.0', G(0x400), base + opt, rmdef, '', features=feats, up=G(0x405)); tables('plain')
# the same upgrade, whose last action fails: 1.0 must come back
fail = '<CustomAction Id="Fail" BinaryKey="cadll" DllEntry="{}" Execute="deferred" Impersonate="no"/>'
package('v2bad', '2.0.1', G(0x201), v2, ca + rmdef + fail.format('Fail'), caseq + '<Custom Action="Fail" Before="InstallFinalize">NOT Installed</Custom>'); tables('v2bad')
query('v2bad', "UPDATE `InstallExecuteSequence` SET `Sequence`=1501 WHERE `Action`='RemoveExistingProducts'")      # within the transaction
one = lambda n: [comp('cA', n, fil('a', 'readme.txt', 'a.txt')), comp('cB', n + 1, fil('b', 'big.dat', 'b.dat'))]
def small(name, n, **k): package(name, '1.0', G(n), one(n + 1), up=G(n + 5), title='Msi ' + name, **k)
small('fail', 0x300, extra=ca + fail.format('Fail'), seq=caseq + '<Custom Action="UndoIt" Before="WriteIt">NOT Installed</Custom><Custom Action="Fail" Before="InstallFinalize">NOT Installed</Custom>')
small('crash', 0x310, extra=ca + fail.format('Crash'), seq='<Custom Action="Fail" Before="InstallFinalize">NOT Installed</Custom>')
small('user', 0x320, scope='perUser', root='LocalAppDataFolder')
small('script', 0x330); 
table('script', 'CustomAction', ['Action', 'Type', 'Source', 'Target'], ['s72', 'i2', 'S72', 'S255'], ['Action'], [('Script', 38, '', 'MsgBox 1')])
subprocess.run(['msibuild', f'{O}/script.msi', '-q', "INSERT INTO `InstallExecuteSequence` (`Action`, `Sequence`) VALUES ('Script', 4100)"], check=True, stdout=subprocess.DEVNULL)
small('exe', 0x340, extra='<Binary Id="caexe" SourceFile="../ca.exe"/>')
table('exe', 'CustomAction', ['Action', 'Type', 'Source', 'Target'], ['s72', 'i2', 'S72', 'S255'], ['Action'], [('Run', 0xC02, 'caexe', '"[INSTALLDIR]exe.txt" "ran [ProductVersion]"')])
query('exe', "INSERT INTO `InstallExecuteSequence` (`Action`, `Condition`, `Sequence`) VALUES ('Run', 'NOT Installed', 4100)")
small('launch', 0x350, extra='<Condition Message="[ProductName] needs FEATURE_X.">Installed OR FEATURE_X</Condition>')
small('external', 0x360, media='<Media Id="1" Cabinet="ext.cab" EmbedCab="no"/>')
open(f'{O}/ext.cab', 'wb').write(mkcab.cabinet([('a', data['readme.txt']), ('b', data['big.dat'])], 1, 4))
small('lzx', 0x370)
open(f'{W}/lzx.cab', 'wb').write(mkcab.cabinet([('a', data['readme.txt']), ('b', data['big.dat'])], (17, False), 3))
subprocess.run(['msibuild', f'{O}/lzx.msi', '-a', 'a.cab', f'{W}/lzx.cab'], check=True, stdout=subprocess.DEVNULL)
small('missing', 0x380); subprocess.run(['msibuild', f'{O}/missing.msi', '-q', "UPDATE `Media` SET `Cabinet`='gone.cab' WHERE `DiskId`=1"], check=True, stdout=subprocess.DEVNULL)
# a hostile package: names that would leave the folder
small('evil', 0x390); subprocess.run(['msibuild', f'{O}/evil.msi', '-q', "UPDATE `File` SET `FileName`='..\\..\\evil.txt' WHERE `File`='a'"], check=True, stdout=subprocess.DEVNULL)
small('evil2', 0x3A0); subprocess.run(['msibuild', f'{O}/evil2.msi', '-q', "UPDATE `Directory` SET `DefaultDir`='..\\..\\EvilDir' WHERE `Directory`='INSTALLDIR'"], check=True, stdout=subprocess.DEVNULL)
b = bytearray(open(f'{O}/v1.msi', 'rb').read()); open(f'{O}/cut.msi', 'wb').write(b[:len(b) // 2])
for i in range(600, len(b), 997): b[i] ^= 0x5A
open(f'{O}/junk.msi', 'wb').write(b)
# 64-bit NSIS installers (NSIS 3 with its amd64-unicode stubs)
import shutil
if shutil.which('makensis') and os.path.exists('/usr/share/nsis/Stubs/lzma_solid-amd64-unicode'):
    open(f'{W}/license.txt', 'wb').write(b'Test licence\r\n\r\n' + b''.join(b'%d. You may use this installer to test Portals and for nothing else at all.\r\n' % i for i in range(1, 40)))
    shutil.copy(f'{O}/ca.exe', W); shutil.copy(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'setup.nsi'), W)
    for n, c, x in (('nsis-lzma', 'lzma', []), ('nsis-zlib', 'zlib', []), ('nsis-bzip2', 'bzip2', []), ('nsis-user', 'lzma', ['-DUSER'])):
        subprocess.run(['makensis', '-V2', f'-DOUT={O}/{n}.exe', f'-DCOMP={c}', *x, 'setup.nsi'], check=True, cwd=W)
else: print('SKIP the NSIS installers (no makensis with amd64-unicode stubs)')
print('packages:', ' '.join(sorted(f for f in os.listdir(O) if f.endswith('.msi') or f.startswith('nsis-'))))
