"""wificrypto.py - the Wi-Fi cryptography again, in Python, written separately
from the C code and on other primitives (hashlib/hmac, the `cryptography`
package's AES-CCM / CMAC / key wrap, Python integers for P-256). The simulated
access point (simap.py) and crosscheck.py use it, so the C supplicant is
tested against an implementation that shares no code with it."""
import hashlib, hmac, os, struct
from cryptography.hazmat.primitives.ciphers.aead import AESCCM
from cryptography.hazmat.primitives.cmac import CMAC
from cryptography.hazmat.primitives.ciphers import algorithms
from cryptography.hazmat.primitives.keywrap import aes_key_wrap, aes_key_unwrap

AKM_PSK, AKM_PSK_SHA256, AKM_SAE = 2, 6, 8

def pmk_from_passphrase(passphrase, ssid):
    return hashlib.pbkdf2_hmac('sha1', passphrase.encode(), ssid, 4096, 32)

def prf_sha1(key, label, data, n):
    out, i = b'', 0
    while len(out) < n:
        out += hmac.new(key, label + b'\0' + data + bytes([i]), hashlib.sha1).digest()
        i += 1
    return out[:n]

def kdf_sha256(key, label, data, n):
    out, i = b'', 1
    while len(out) < n:
        out += hmac.new(key, struct.pack('<H', i) + label + data + struct.pack('<H', n * 8), hashlib.sha256).digest()
        i += 1
    return out[:n]

def derive_ptk(pmk, aa, spa, anonce, snonce, akm):
    d = min(aa, spa) + max(aa, spa) + min(anonce, snonce) + max(anonce, snonce)
    f = prf_sha1 if akm == AKM_PSK else kdf_sha256
    k = f(pmk, b"Pairwise key expansion", d, 48)
    return k[:16], k[16:32], k[32:48]          # KCK, KEK, TK

def cmac(key, data):
    c = CMAC(algorithms.AES(key)); c.update(data); return c.finalize()

def eapol_mic(kck, ver, frame):
    if ver == 2: return hmac.new(kck, frame, hashlib.sha1).digest()[:16]
    return cmac(kck, frame)

def key_ver(akm): return 2 if akm == AKM_PSK else 3 if akm == AKM_PSK_SHA256 else 0

# ---- CCMP ----------------------------------------------------------------------
def _aad_nonce(hdr, pn):
    fc = struct.unpack('<H', hdr[:2])[0]
    mgmt = (fc & 0x0C) == 0
    qos = (not mgmt) and (fc & 0x80)
    a4 = (not mgmt) and (fc & 0x300) == 0x300
    afc = fc & ~0x3800
    if not mgmt: afc &= ~0x0070
    if qos: afc &= ~0x8000
    afc |= 0x4000
    aad = struct.pack('<H', afc) + hdr[4:22] + bytes([hdr[22] & 0x0F, 0])
    tid = 0
    if a4: aad += hdr[24:30]
    if qos:
        tid = hdr[30 if a4 else 24] & 0x0F
        aad += bytes([tid, 0])
    nonce = bytes([tid | (0x10 if mgmt else 0)]) + hdr[10:16] + pn.to_bytes(6, 'big')
    return aad, nonce

def ccmp_encrypt(tk, frame, hdrlen, pn, keyid=0):
    hdr = bytearray(frame[:hdrlen]); hdr[1] |= 0x40
    aad, nonce = _aad_nonce(bytes(hdr), pn)
    p = pn.to_bytes(6, 'little')
    ch = bytes([p[0], p[1], 0, 0x20 | keyid << 6, p[2], p[3], p[4], p[5]])
    return bytes(hdr) + ch + AESCCM(tk, tag_length=8).encrypt(nonce, bytes(frame[hdrlen:]), aad)

def ccmp_decrypt(tk, frame, hdrlen):
    """-> (pn, plaintext frame) or raises"""
    ch = frame[hdrlen:hdrlen + 8]
    pn = int.from_bytes(bytes([ch[0], ch[1], ch[4], ch[5], ch[6], ch[7]]), 'little')
    aad, nonce = _aad_nonce(frame[:hdrlen], pn)
    return pn, frame[:hdrlen] + AESCCM(tk, tag_length=8).decrypt(nonce, bytes(frame[hdrlen + 8:]), aad)

def bip_protect(igtk, frame, ipn, keyid=4):
    fc = struct.unpack('<H', frame[:2])[0] & ~0x3800
    mmie = bytes([76, 16]) + struct.pack('<H', keyid) + ipn.to_bytes(6, 'little')
    mic = cmac(igtk, struct.pack('<H', fc) + frame[4:22] + frame[24:] + mmie + bytes(8))[:8]
    return frame + mmie + mic

# ---- SAE on P-256 -------------------------------------------------------------------
P = 0xffffffff00000001000000000000000000000000ffffffffffffffffffffffff
R = 0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551
B = 0x5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b
A = P - 3

def ec_add(p, q):
    if p is None: return q
    if q is None: return p
    if p[0] == q[0]:
        if (p[1] + q[1]) % P == 0: return None
        l = (3 * p[0] * p[0] + A) * pow(2 * p[1], -1, P) % P
    else:
        l = (q[1] - p[1]) * pow(q[0] - p[0], -1, P) % P
    x = (l * l - p[0] - q[0]) % P
    return x, (l * (p[0] - x) - p[1]) % P

def ec_mul(k, p):
    r = None
    while k:
        if k & 1: r = ec_add(r, p)
        p = ec_add(p, p); k >>= 1
    return r

def ec_neg(p): return p[0], (P - p[1]) % P
def on_curve(p): return (p[1] * p[1] - (p[0] ** 3 + A * p[0] + B)) % P == 0
def is_square(v): return v == 0 or pow(v, (P - 1) // 2, P) == 1
def sqrt(v): return pow(v, (P + 1) // 4, P)
def pt_bytes(p): return p[0].to_bytes(32, 'big') + p[1].to_bytes(32, 'big')
def pt_from(b): return int.from_bytes(b[:32], 'big'), int.from_bytes(b[32:64], 'big')

def sae_pwe_hnp(a1, a2, password):
    addrs = max(a1, a2) + min(a1, a2)
    found = None
    for counter in range(1, 41):
        seed = hmac.new(addrs, password.encode() + bytes([counter]), hashlib.sha256).digest()
        val = int.from_bytes(kdf_sha256(seed, b"SAE Hunting and Pecking", P.to_bytes(32, 'big'), 32), 'big')
        if val < P and is_square((val ** 3 + A * val + B) % P) and found is None:
            found = (val, seed)
    x, seed = found
    y = sqrt((x ** 3 + A * x + B) % P)
    if (y & 1) != (seed[31] & 1): y = P - y
    return x, y

def hkdf_extract(salt, ikm): return hmac.new(salt, ikm, hashlib.sha256).digest()
def hkdf_expand(prk, info, n):
    out, t, i = b'', b'', 1
    while len(out) < n:
        t = hmac.new(prk, t + info + bytes([i]), hashlib.sha256).digest(); out += t; i += 1
    return out[:n]

def sswu(u):
    z = P - 10
    m = (z * z * pow(u, 4, P) + z * u * u) % P
    if m == 0: x1 = B * pow(z * A, -1, P) % P
    else: x1 = (-B * pow(A, -1, P)) * (1 + pow(m, -1, P)) % P
    gx1 = (x1 ** 3 + A * x1 + B) % P
    x2 = z * u * u * x1 % P
    gx2 = (x2 ** 3 + A * x2 + B) % P
    x, v = (x1, gx1) if is_square(gx1) else (x2, gx2)
    y = sqrt(v)
    if (u & 1) != (y & 1): y = P - y
    return x, y

def sae_pt(ssid, password):
    seed = hkdf_extract(ssid, password.encode())
    u1 = int.from_bytes(hkdf_expand(seed, b"SAE Hash to Element u1 P1", 48), 'big') % P
    u2 = int.from_bytes(hkdf_expand(seed, b"SAE Hash to Element u2 P2", 48), 'big') % P
    return ec_add(sswu(u1), sswu(u2))

def sae_pwe_h2e(pt, a1, a2):
    val = int.from_bytes(hmac.new(bytes(32), max(a1, a2) + min(a1, a2), hashlib.sha256).digest(), 'big') % (R - 1) + 1
    return ec_mul(val, pt)

class Sae:
    """one side of the exchange"""
    def __init__(self, own, peer, password, ssid=b'', h2e=False, rand=None, mask=None):
        self.pwe = sae_pwe_h2e(sae_pt(ssid, password), own, peer) if h2e else sae_pwe_hnp(own, peer, password)
        self.rand = rand or (int.from_bytes(os.urandom(32), 'big') % (R - 2) + 2)
        self.mask = mask or (int.from_bytes(os.urandom(32), 'big') % (R - 2) + 2)
        self.scalar = (self.rand + self.mask) % R
        self.elem = ec_neg(ec_mul(self.mask, self.pwe))
        self.sc = 0
    def commit(self): return struct.pack('<H', 19) + self.scalar.to_bytes(32, 'big') + pt_bytes(self.elem)
    def rx_commit(self, body):
        if struct.unpack('<H', body[:2])[0] != 19: return False
        self.pscalar = int.from_bytes(body[2:34], 'big'); self.pelem = pt_from(body[34:98])
        if not (1 < self.pscalar < R) or not on_curve(self.pelem): return False
        k = ec_mul(self.rand, ec_add(ec_mul(self.pscalar, self.pwe), self.pelem))
        if k is None: return False
        keyseed = hmac.new(bytes(32), k[0].to_bytes(32, 'big'), hashlib.sha256).digest()
        s = ((self.scalar + self.pscalar) % R).to_bytes(32, 'big')
        out = kdf_sha256(keyseed, b"SAE KCK and PMK", s, 64)
        self.kck, self.pmk, self.pmkid = out[:32], out[32:], s[:16]
        return True
    def confirm(self):
        self.sc += 1
        c = struct.pack('<H', self.sc)
        return c + hmac.new(self.kck, c + self.scalar.to_bytes(32, 'big') + pt_bytes(self.elem) +
                            self.pscalar.to_bytes(32, 'big') + pt_bytes(self.pelem), hashlib.sha256).digest()
    def rx_confirm(self, body):
        want = hmac.new(self.kck, body[:2] + self.pscalar.to_bytes(32, 'big') + pt_bytes(self.pelem) +
                        self.scalar.to_bytes(32, 'big') + pt_bytes(self.elem), hashlib.sha256).digest()
        return hmac.compare_digest(want, body[2:34])
