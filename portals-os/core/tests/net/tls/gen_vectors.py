#!/usr/bin/env python3
"""gen_vectors.py OUT - cross-check vectors for test_crypto.c, made with the
host's Python 'cryptography' package (OpenSSL underneath): random AES-GCM,
ChaCha20-Poly1305, X25519, P-256/P-384 ECDH and deterministic ECDSA
(RFC 6979), RSA PKCS #1 v1.5 (deterministic) and PSS signatures of 2048,
3072 and 4096-bit keys, HKDF, PBKDF2. One test per line:
    kind hex hex ...
Fixed seed: the same file every run."""
import random, sys
from cryptography.hazmat.primitives.ciphers.aead import AESGCM, ChaCha20Poly1305
from cryptography.hazmat.primitives.asymmetric import x25519, ec, rsa, padding, utils
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
from cryptography.hazmat.primitives.kdf.pbkdf2 import PBKDF2HMAC

R = random.Random(20261221)
def rb(n): return bytes(R.getrandbits(8) for _ in range(n))
def h(b): return b.hex() if b else "-"
out = open(sys.argv[1], "w")
def emit(*a): out.write(" ".join(str(x) for x in a) + "\n")

for i in range(60):
    klen = (16, 24, 32)[i % 3]
    key, iv = rb(klen), rb(12 if i % 7 else 16)
    pt, aad = rb(R.choice((0, 1, 15, 16, 17, 31, 64, 100, 255, 1000))), rb(R.choice((0, 5, 16, 20, 33)))
    ct = AESGCM(key).encrypt(iv, pt, aad)
    emit("gcm", h(key), h(iv), h(aad), h(pt), h(ct))
for i in range(30):
    key, iv = rb(32), rb(12)
    pt, aad = rb(R.choice((0, 1, 63, 64, 65, 200, 1500))), rb(R.choice((0, 12, 13)))
    emit("chacha", h(key), h(iv), h(aad), h(pt), h(ChaCha20Poly1305(key).encrypt(iv, pt, aad)))
for i in range(20):
    a = x25519.X25519PrivateKey.from_private_bytes(rb(32))
    b = x25519.X25519PrivateKey.from_private_bytes(rb(32))
    pa = a.public_key().public_bytes_raw()
    emit("x25519", h(a.private_bytes_raw()), h(pa), h(b.public_key().public_bytes_raw()), h(a.exchange(b.public_key())))
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat
for name, curve, size, hs in (("p256", ec.SECP256R1(), 32, (hashes.SHA256(), hashes.SHA384())),
                              ("p384", ec.SECP384R1(), 48, (hashes.SHA384(), hashes.SHA256(), hashes.SHA512()))):
    for i in range(12):
        k = ec.generate_private_key(curve)
        p = ec.generate_private_key(curve)
        d = k.private_numbers().private_value.to_bytes(size, "big")
        pub = k.public_key().public_bytes(Encoding.X962, PublicFormat.UncompressedPoint)
        ppub = p.public_key().public_bytes(Encoding.X962, PublicFormat.UncompressedPoint)
        emit("ecdh", name, h(d), h(pub), h(ppub), h(k.exchange(ec.ECDH(), p.public_key())))
        hh = hs[i % len(hs)]
        msg = rb(R.randint(0, 100))
        try:
            sig = k.sign(msg, ec.ECDSA(hh, deterministic_signing=True))
        except TypeError:                                  # python3-cryptography before 42 (Ubuntu 24.04): no comparison of signatures
            continue
        r, s = utils.decode_dss_signature(sig)
        emit("ecdsa", name, hh.name, h(d), h(pub), h(msg), h(r.to_bytes(size, "big")), h(s.to_bytes(size, "big")))
for bits in (2048, 3072, 4096):
    for i in range(2):
        k = rsa.generate_private_key(65537, bits)
        n = k.private_numbers()
        nb = (bits + 7) // 8
        def x(v): return h(v.to_bytes((v.bit_length() + 7) // 8, "big"))
        emit("rsakey", x(n.public_numbers.n), x(n.public_numbers.e), x(n.d), x(n.p), x(n.q), x(n.dmp1), x(n.dmq1), x(n.iqmp))
        for hh in (hashes.SHA256(), hashes.SHA384(), hashes.SHA512()):
            msg = rb(40)
            emit("pkcs1", hh.name, h(msg), h(k.sign(msg, padding.PKCS1v15(), hh)))
            emit("pss", hh.name, h(msg), h(k.sign(msg, padding.PSS(padding.MGF1(hh), hh.digest_size), hh)))
for i in range(10):
    hh = (hashes.SHA256(), hashes.SHA384(), hashes.SHA512())[i % 3]
    ikm, salt, info, L = rb(R.randint(1, 80)), rb(R.randint(0, 80)), rb(R.randint(0, 80)), R.randint(1, 200)
    emit("hkdf", hh.name, h(ikm), h(salt), h(info), h(HKDF(hh, L, salt or None, info).derive(ikm)))
for i in range(4):
    hh = (hashes.SHA1(), hashes.SHA256())[i % 2]
    pw, salt, it, L = rb(R.randint(1, 30)), rb(16), R.randint(1, 3000), R.randint(10, 70)
    emit("pbkdf2", hh.name, h(pw), h(salt), it, h(PBKDF2HMAC(hh, L, salt, it).derive(pw)))
out.close()
