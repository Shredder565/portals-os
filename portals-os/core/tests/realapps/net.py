#!/usr/bin/env python3
"""net.py - pip, uv and npm install packages on Portals Core (called by run.sh after run.py).

QEMU has no internet here: this program downloads the packages of manifest-net.txt (SHA-256 checked) and offers them to the
guest over HTTPS as a small PyPI ("simple" index, HTML and JSON) and an npm registry, with a certificate of the test PKI
(tests/net/tls/mkcerts.py) whose root the guest first adds to its own root store with certutil. Names come from a DNS server
of ours. The installed programs run nowhere else than inside QEMU."""
import hashlib, html, http.server, importlib.util, io, json, os, re, shutil, socket, ssl, subprocess, sys, tarfile, threading, time, zipfile
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, '..', 'net')]
sys.argv, argv = sys.argv[:1], sys.argv[1:]
import run
from run import C, R, W, Skip
import argparse
ap = argparse.ArgumentParser()
ap.add_argument('--only', default='')
ap.add_argument('--keep', action='store_true')
a = ap.parse_args(argv)
run.a.timeout = run.a.timeout * 5 // 2                             # (a group installs many packages in one boot)
for line in open(HERE + '/manifest-net.txt'):
    if line.strip() and line[0] != '#':
        n, h, u = line.split(); run.MANIFEST[n] = (h, u)
spec = importlib.util.spec_from_file_location('nettest', os.path.join(HERE, '..', 'net', 'net-test.py'))
nettest = importlib.util.module_from_spec(spec); spec.loader.exec_module(nettest)
HOST = 'portals-tls.example'
PYPI, NPM = {}, {}                # project -> [(file name, bytes, metadata)], package -> {version: (tgz, package.json)}

def blob(name):
    """the downloaded file itself (run.fetch checks the hash, but unpacks: these are served as they are)"""
    sha, url = run.MANIFEST[name]
    f = f'{W}/dl/' + re.sub(r'[^\w.-]', '_', name) + os.path.splitext(url)[1]
    if not os.path.exists(f):
        import urllib.request
        os.makedirs(W + '/dl', exist_ok=True)
        try:
            with urllib.request.urlopen(url, timeout=60) as r: d = r.read()
        except Exception as e: raise Skip(f'{name}: download failed ({e})')
        open(f + '.part', 'wb').write(d); os.replace(f + '.part', f)
    d = open(f, 'rb').read()
    if hashlib.sha256(d).hexdigest() != sha: os.remove(f); raise SystemExit(f'FAIL {name}: the SHA-256 of the download is not the one in manifest-net.txt')
    return os.path.basename(url), d

def tgz(files):
    b = io.BytesIO()
    with tarfile.open(fileobj=b, mode='w:gz') as t:
        for n, d in files.items():
            i = tarfile.TarInfo(n); i.size = len(d); i.mtime = 1700000000; t.addfile(i, io.BytesIO(d))
    return b.getvalue()

def load_packages():
    for n in run.MANIFEST:
        if n.startswith('pypi:'):
            f, d = blob(n)
            PYPI.setdefault(re.sub(r'[-_.]+', '-', f.split('-')[0]).lower(), []).append((f, d))
        elif n.startswith('npm:'):
            f, d = blob(n)
            with tarfile.open(fileobj=io.BytesIO(d)) as t:
                pj = json.load(t.extractfile(next(m for m in t if re.fullmatch(r'[^/]+/package\.json', m.name))))
            NPM.setdefault(pj['name'], {})[pj['version']] = (d, pj)
    # a source package of our own: built by setuptools on Portals; a deep folder with a path of over 260 characters; a command
    deep = 'portalspkg/' + '/'.join('a_rather_long_folder_name_%02d' % i for i in range(8))
    py = {'pyproject.toml': b'[build-system]\nrequires = ["setuptools", "wheel"]\nbuild-backend = "setuptools.build_meta"\n[project]\nname = "portalspkg"\nversion = "1.0"\n'
          b'dependencies = ["six"]\n[project.scripts]\nportalscmd = "portalspkg:main"\n[tool.setuptools]\ninclude-package-data = true\npackages = ["portalspkg"]\n'
          b'[tool.setuptools.package-data]\nportalspkg = ["**/*.txt"]\n',
          'PKG-INFO': b'Metadata-Version: 2.1\nName: portalspkg\nVersion: 1.0\n', 'MANIFEST.in': b'recursive-include portalspkg *.txt\n',
          'portalspkg/__init__.py': ('import os, sys, six\ndef main():\n    p = os.path.join(os.path.dirname(__file__), *%r)\n    print("portalscmd", sys.argv[1:], open(p).read(), len(os.path.abspath(p)) > 260)\n    return 3\n' % (deep.split('/')[1:] + ['deep.txt'],)).encode(),
          deep + '/deep.txt': b'found the deep file'}
    PYPI['portalspkg'] = [('portalspkg-1.0.tar.gz', tgz({'portalspkg-1.0/' + k: v for k, v in py.items()}))]
    PYPI['badhash'] = [('badhash-1.0-py3-none-any.whl', b'PK not what the index promised')]
    # npm: lifecycle scripts through cmd.exe, and a command
    many = {'package/many/d%02d/f%02d.js' % (i, j): b'module.exports=%d\n' % (i * 100 + j) for i in range(30) for j in range(30)}
    pj = {'name': 'portals-hooks', 'version': '1.2.0', 'bin': {'portals-hook': 'cli.js'}, 'scripts': {
        'preinstall': 'echo preinstall of %npm_package_name%>"%INIT_CWD%\\hook.txt" && node -e "console.log(\'in\', process.env.npm_lifecycle_event)"',
        'postinstall': 'node post.js && echo done>>"%INIT_CWD%\\hook.txt"'}}
    files = {'package/package.json': json.dumps(pj).encode(), 'package/cli.js': b'#!/usr/bin/env node\nconsole.log("cli", process.argv.slice(2).join("|"));process.exit(4)\n',
             'package/post.js': b'const fs=require("fs");let n=0;for(let i=0;i<30;i++)for(let j=0;j<30;j++)if(require("./many/d"+String(i).padStart(2,"0")+"/f"+String(j).padStart(2,"0"))===i*100+j)n++;\n'
             b'fs.appendFileSync(process.env.INIT_CWD+"\\\\hook.txt","postinstall "+process.env.npm_package_version+" files "+n+"\\n")\n', **many}
    NPM['portals-hooks'] = {'1.2.0': (tgz(files), pj)}

class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    conns = set()
    def log_message(self, f, *x): self.server.log.write((f % x) + '\n'); self.server.log.flush()
    def reply(self, body, ctype='application/octet-stream', code=200):
        if isinstance(body, str): body = body.encode()
        tag = '"' + hashlib.sha1(body).hexdigest() + '"'
        if self.headers.get('If-None-Match') == tag: code, body = 304, b''
        rng = re.fullmatch(r'bytes=(\d*)-(\d*)', self.headers.get('Range', ''))
        self.send_response(206 if rng and code == 200 else code)
        if rng and code == 200:              # uv reads only the end of a wheel (its directory) with range requests
            n = len(body)
            lo, hi = (int(rng[1]), int(rng[2] or n - 1)) if rng[1] else (n - int(rng[2]), n - 1)
            self.send_header('Content-Range', f'bytes {lo}-{min(hi, n - 1)}/{n}'); body = body[lo:hi + 1]
        self.send_header('Content-Type', ctype); self.send_header('Content-Length', str(len(body)))
        self.send_header('ETag', tag); self.send_header('Accept-Ranges', 'bytes'); self.end_headers()
        if self.command != 'HEAD': self.wfile.write(body)
    do_HEAD = lambda self: self.do_GET()
    def do_POST(self):
        self.rfile.read(int(self.headers.get('Content-Length') or 0))
        self.reply('{}', 'application/json')
    def do_GET(self):
        p = self.path.split('?')[0].replace('%2f', '/').replace('%2F', '/')
        base = 'https://%s:%d' % (HOST, self.server.server_port)
        if p.startswith('/simple/'):
            n = re.sub(r'[-_.]+', '-', p.split('/')[2]).lower()
            if n not in PYPI: return self.reply('not found', 'text/plain', 404)
            fs = [(f, 'ab' * 32 if n == 'badhash' else hashlib.sha256(d).hexdigest()) for f, d in PYPI[n]]
            if 'application/vnd.pypi.simple.v1+json' in self.headers.get('Accept', ''):
                return self.reply(json.dumps({'meta': {'api-version': '1.0'}, 'name': n, 'files': [{'filename': f, 'url': base + '/files/' + f, 'hashes': {'sha256': h}} for f, h in fs]}), 'application/vnd.pypi.simple.v1+json')
            return self.reply('<!DOCTYPE html><html><body>' + ''.join('<a href="/files/%s#sha256=%s">%s</a><br>' % (f, h, html.escape(f)) for f, h in fs) + '</body></html>', 'text/html')
        if p.startswith('/files/'):
            for fs in PYPI.values():
                for f, d in fs:
                    if f == p[7:]: return self.reply(d)
        if p.startswith('/npm/'):
            m = re.fullmatch(r'(.+)/-/.*-(\d[^/]*)\.tgz', p[5:])
            if m and m[1] in NPM and m[2] in NPM[m[1]]: return self.reply(NPM[m[1]][m[2]][0])
            if p[5:] in NPM:
                import base64
                opt = lambda pj: {'optionalDependencies': {k: v for k, v in pj['optionalDependencies'].items() if k in NPM}} if 'optionalDependencies' in pj else {}       # (only what is here)
                vs = {v: {**pj, **opt(pj), 'dist': {'tarball': f'{base}/npm/{p[5:]}/-/{p[5:].split("/")[-1]}-{v}.tgz', 'integrity': 'sha512-' + base64.b64encode(hashlib.sha512(d).digest()).decode()}} for v, (d, pj) in NPM[p[5:]].items()}
                return self.reply(json.dumps({'name': p[5:], 'dist-tags': {'latest': max(vs, key=lambda v: [int(x) for x in v.split('-')[0].split('.')])}, 'versions': vs}), 'application/json')
        self.reply('{"error":"not found"}', 'application/json', 404)

PYDLLS = [('conda-python', x) for x in ('python.exe', 'pythonw.exe', 'python315.dll', 'python3.dll')] + [('conda-libzlib', '**/zlib.dll'), ('conda-openssl', '**/libcrypto-3-x64.dll'), ('conda-openssl', '**/libssl-3-x64.dll'),
    ('conda-libexpat', '**/libexpat.dll'), ('conda-libffi', '**/ffi-8.dll'), ('conda-bzip2', '**/libbz2.dll'), ('conda-libmpdec', '**/libmpdec-4.dll'), ('conda-libsqlite', '**/sqlite3.dll'),
    ('conda-liblzma', '**/liblzma.dll'), ('conda-zstd', '**/zstd.dll')]
PY, V = r'%D\python.exe', r'D:\venv\Scripts'
CASES = [
    C('python-pip', 'MSVC C, UCRT DLLs', PYDLLS, [
        (PY + r' D:\w\netmods.py %B/simple/six/', 0, ['OpenSSL 3.5.9', '53048e2681941ef9', "sqlite (500, 'row 99') ('wal',)", 'ctypes [1, 3, 5, 7, 9] True', 'comp True True', 'zstd True',
            'dec 0.1428571428571428571428571429 x', 'roots from the Windows store: True', 'https 200 True']),
        (PY + r' -m venv D:\venv', 0, []),
        (V + r'\python.exe -m pip --version', 0, ['pip 26.3 from D:\\venv\\', '(python 3.15)']),
        (V + r'\python.exe -m pip install --upgrade pip', 0, ['Successfully installed pip-26.3.1']),
        (V + r'\pip.exe install flask markupsafe pyyaml cffi cryptography colorama==0.4.5', 0, ['Successfully installed', 'flask-3.1.3', 'cryptography-51.0.1', 'colorama-0.4.5']),
        (V + r'\python.exe D:\w\pkgtest.py', 0, ['markupsafe &lt;a &amp; b&gt; True', "yaml {'a': [1, 2, {'b': 'c'}]}", "cryptography b'secret'", 'cffi 42', 'flask {"hello":"portals"}']),
        (V + r'\flask.exe --version', 0, ['Flask 3.1.3', 'Python 3.15.3']),
        (V + r'\pip.exe install --upgrade colorama', 0, ['Uninstalling colorama-0.4.5', 'Successfully installed colorama-0.4.6']),
        (V + r'\pip.exe install portalspkg', 0, ['Building wheel for portalspkg', 'Successfully installed portalspkg-1.0 six-1.17.0']),
        (V + r'\portalscmd.exe "two words" x', 3, ["portalscmd ['two words', 'x'] found the deep file True"]),
        (V + r'\python.exe D:\w\inuse.py', 0, ['reinstall 0', 'still works', 'new one &lt;new&gt;']),
        (V + r'\pip.exe check', 0, ['No broken requirements found.']),
        (V + r'\pip.exe uninstall -y portalspkg flask', 0, ['Successfully uninstalled portalspkg-1.0', 'Successfully uninstalled Flask-3.1.3']),
        (V + r'\pip.exe install badhash', 1, ['THESE PACKAGES DO NOT MATCH THE HASHES']),
        (V + r'\pip.exe install no-such-package', 1, ['No matching distribution found for no-such-package'])], 'pip', rt=True),
    C('python-uv', 'Rust (MSVC)', [('uv', '**/uv.exe')] + PYDLLS, [
        (r'%D\uv.exe venv --python %D\python.exe D:\uvenv', 0, ['Creating virtual environment']),
        (r'%D\uv.exe pip install --python D:\uvenv\Scripts\python.exe flask markupsafe pyyaml numpy cffi cryptography', 0, ['+ flask==3.1.3', '+ numpy==2.5.5']),
        (r'D:\uvenv\Scripts\python.exe D:\w\pkgtest.py', 0, ['numpy 1134.0', "cryptography b'secret'", 'flask {"hello":"portals"}']),
        (r'D:\uvenv\Scripts\flask.exe --version', 0, ['Flask 3.1.3']),
        (r'%D\uv.exe pip install --python D:\uvenv\Scripts\python.exe portalspkg', 0, ['+ portalspkg==1.0']),
        (r'D:\uvenv\Scripts\portalscmd.exe a', 3, ["portalscmd ['a'] found the deep file True"])], 'uv', rt=True),
    C('node-npm', 'MSVC C++ (V8), static CRT', [('conda-nodejs', 'node.exe'), ('conda-nodejs', 'npm.cmd'), ('conda-nodejs', 'npx.cmd'), ('conda-nodejs', 'node_modules/npm', 'node_modules/npm')], [
        (r'cmd /c npm.cmd --version', 0, [R(r'^\d+\.\d+\.\d+$', re.M)]),
        (r'cmd /c cd /d D:\proj && npm install', 0, [R(r'added \d\d packages')]),
        (r'cmd /c cd /d D:\proj && node app.js', 0, ['lodash 3 helloBigWorld', 'hooks preinstall of portals-hooks  postinstall 1.2.0 files 900 done', 'express 200 {"sum":42}']),
        (r'cmd /c cd /d D:\proj && npm run build', 0, ['console.log', 'post build of proj']),
        (r'cmd /c cd /d D:\proj && npx portals-hook "a b" c', 4, ['cli a b|c']),
        (r'cmd /c cd /d D:\proj && npm ls lodash', 0, ['lodash@4.18.1']),
        (r'cmd /c cd /d D:\proj && npm ci', 0, [R(r'added \d\d packages')]),
        (r'cmd /c cd /d D:\proj && npm uninstall lodash && if not exist node_modules\lodash echo lodash is gone', 0, [R(r'removed 1 package'), 'lodash is gone']),
        (r'cmd /c cd /d D:\proj && npm run fail', 7, ['before the failure'])], 'npm'),
]

def main():
    try: load_packages()
    except Skip as e: print('SKIP pip, uv and npm installs:', e); return 0
    pki = W + '/pki'
    if subprocess.run([sys.executable, os.path.join(HERE, '..', 'net', 'tls', 'mkcerts.py'), pki], stdout=subprocess.DEVNULL).returncode: print("SKIP pip, uv and npm installs: Python's cryptography module is not installed"); return 0
    srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    srv.daemon_threads = True
    srv.log = open(W + '/net-server.log', 'w')
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(pki + '/leaf-rsa-chain.pem', pki + '/leaf-rsa.key')
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True, do_handshake_on_connect=False)
    srv.handle_error = lambda *x: srv.log.write('error %r\n' % (sys.exc_info()[1],))
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    base = 'https://%s:%d' % (HOST, srv.server_port)
    nettest.NAMES[HOST] = (bytes([10, 0, 2, 2]), None)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(('127.0.0.1', 0))
    dns = s.getsockname()[1]
    threading.Thread(target=nettest.dns_server, args=(s,), daemon=True).start()
    def prep(disk):
        shutil.copy(pki + '/roots.pem', disk + '/w/roots.pem')
        os.makedirs(disk + '/proj')
        shutil.copy(HERE + '/files/app.js', disk + '/proj/app.js'); shutil.copy(HERE + '/files/a.ts', disk + '/proj/a.ts')
        json.dump({'name': 'proj', 'version': '1.0.0', 'private': True, 'dependencies': {'express': '^5.0.0', 'lodash': '^4.17.0', 'portals-hooks': '^1.0.0'}, 'devDependencies': {'esbuild': '0.28.2', 'rimraf': '^6.0.0'},
                   'scripts': {'build': 'rimraf dist && esbuild a.ts --bundle --outfile=dist/a.js && type dist\\a.js', 'postbuild': 'echo post build of %npm_package_name%', 'fail': 'echo before the failure&& exit 7'},
                   'allowScripts': {'portals-hooks': True, 'esbuild': True}}, open(disk + '/proj/package.json', 'w'))
        open(disk + '/npmrc', 'w').write(f'registry={base}/npm/\ncache=D:\\npmcache\nupdate-notifier=false\nfund=false\naudit=false\nprogress=false\n')
    pre = ['dns 10.0.2.2 %d' % dns, r'certutil -addstore root D:\w\roots.pem', f'set PIP_INDEX_URL={base}/simple/', f'set UV_DEFAULT_INDEX={base}/simple/', 'set UV_NATIVE_TLS=1', 'set UV_SYSTEM_CERTS=1', r'set UV_CACHE_DIR=D:\uvcache',
           'set NODE_OPTIONS=--use-system-ca', r'set NPM_CONFIG_USERCONFIG=D:\npmrc', r'set PATH=D:\node-npm;C:\PORTALS\APPS;C:\PORTALS\SYSTEM', 'set PIP_PROGRESS_BAR=off']
    only, res = set(a.only.split(',')) - {''}, []
    for c in CASES: c['cmds'] = [(x.replace('%B', base), y, z) for x, y, z in c['cmds']]
    for group, mem in (('pip', 1024), ('uv', 1024), ('npm', 1024)):
        cs = [c for c in CASES if c['group'] == group and (not only or group in only)]
        if cs: res += run.boot(group, cs, mem, prep, pre, ('-netdev', 'user,id=n', '-device', 'virtio-net-pci,netdev=n'), 400)
    if not a.keep: shutil.rmtree(W + '/ex', ignore_errors=True)
    if not res: print('SKIP pip, uv and npm installs: nothing could be downloaded'); return 0
    print(f'{sum(res)} of {len(res)} installers passed (pip, uv, npm over the network)')
    return 0 if all(res) else 1

if __name__ == '__main__': sys.exit(main())
