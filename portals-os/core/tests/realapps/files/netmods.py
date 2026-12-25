# Python's extension modules that need DLLs of others: OpenSSL, SQLite, libffi, expat, bzip2, liblzma, zstd, libmpdec
import sys, ssl, hashlib, sqlite3, ctypes, bz2, lzma, decimal, os, xml.etree.ElementTree as ET
print(ssl.OPENSSL_VERSION)
print(hashlib.new('sha512_256', b'abc').hexdigest()[:16], hashlib.scrypt(b'p', salt=b's', n=16, r=1, p=1).hex()[:16])
db = sqlite3.connect('D:/net.db')
db.execute('create table if not exists t(a integer primary key, b text)')
with db: db.executemany('insert into t(b) values(?)', [('row %d' % i,) for i in range(500)])
print('sqlite', db.execute('select count(*), max(b) from t').fetchone(), db.execute('pragma journal_mode=wal').fetchone())
with db: db.execute('delete from t where a > 100')
db.close()
cb = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int))
a = (ctypes.c_int * 5)(5, 3, 9, 1, 7)
ctypes.CDLL('ucrtbase').qsort(a, 5, 4, cb(lambda x, y: x[0] - y[0]))
print('ctypes', list(a), ctypes.windll.kernel32.GetCurrentProcessId() == os.getpid())
d = b'portals ' * 5000
print('comp', bz2.decompress(bz2.compress(d)) == d, lzma.decompress(lzma.compress(d)) == d)
from compression import zstd
print('zstd', zstd.decompress(zstd.compress(d)) == d)
print('dec', decimal.Decimal(1) / 7, ET.fromstring('<a><b>x</b></a>')[0].text)
ctx = ssl.create_default_context()
print('roots from the Windows store:', len(ctx.get_ca_certs()) > 100)
import urllib.request
with urllib.request.urlopen(sys.argv[1]) as r: print('https', r.status, len(r.read()) > 100)
