# uses what pip installed: pure Python, C, Cython-like and Rust extension modules, a web server and client
import threading, urllib.request, sys
from flask import Flask
import markupsafe, yaml
from markupsafe import _speedups
from cryptography.fernet import Fernet
from cffi import FFI
print('markupsafe', markupsafe.escape('<a & b>'), _speedups.__file__.endswith('.pyd'))
print('yaml', yaml.load('a: [1, 2, {b: c}]', Loader=yaml.CSafeLoader))
try: import numpy as np                   # (installed by uv only: pip compiles all its files, which takes minutes in QEMU)
except ImportError: np = None
if np: a = np.arange(12.0).reshape(3, 4); print('numpy', (a @ a.T).sum(), np.linalg.det(np.array([[2.0, 1], [1, 3]])).round(6), np.fft.fft([1, 0, 0, 0]).real.tolist())
k = Fernet(Fernet.generate_key()); print('cryptography', k.decrypt(k.encrypt(b'secret')))
ffi = FFI(); ffi.cdef('int abs(int);'); print('cffi', ffi.dlopen('ucrtbase.dll').abs(-42))
app = Flask('x')
@app.route('/hi/<n>')
def hi(n): return {'hello': n}
from werkzeug.serving import make_server
s = make_server('127.0.0.1', 0, app); threading.Thread(target=s.serve_forever, daemon=True).start()
print('flask', urllib.request.urlopen('http://127.0.0.1:%d/hi/portals' % s.server_port).read().decode().strip())
s.shutdown()
