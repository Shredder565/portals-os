#!/usr/bin/env python3
"""crosscheck.py - compare the C Wi-Fi cryptography (test_vectors --oracle) with
wificrypto.py (Python, other primitives) on random inputs: PMK, PTK (PRF-SHA1
and KDF-SHA256), EAPOL-Key MICs (HMAC-SHA1-128, AES-CMAC), CCMP frames in both
directions (data, QoS data, 4-address, management), AES-CMAC, AES key wrap,
BIP, and SAE (hunting-and-pecking, hash-to-element, the whole exchange).
usage: crosscheck.py <path to test_vectors> [rounds]"""
import os, random, struct, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wificrypto as wc
from cryptography.hazmat.primitives.keywrap import aes_key_wrap

p = subprocess.Popen([sys.argv[1], '--oracle'], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 200
rnd = random.Random(20261222)
rb = lambda n: bytes(rnd.getrandbits(8) for _ in range(n))
def ask(*a):
    p.stdin.write(' '.join(x if isinstance(x, str) else (x.hex() or '-') for x in a) + '\n'); p.stdin.flush()
    return p.stdout.readline().strip()
fails = 0
def check(name, got, want):
    global fails
    if got != want:
        fails += 1
        if fails < 10: print(f"FAIL {name}\n  C      {got}\n  Python {want}")
count = {}
def tally(n): count[n] = count.get(n, 0) + 1

# wpa_supplicant's own wpa_passphrase (if installed: apt install wpasupplicant), an implementation that is
# neither ours nor Python's: passphrase + SSID -> PMK
import shutil
if shutil.which('wpa_passphrase'):
    for i in range(8):
        pw = ''.join(rnd.choice('abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 !#$%&()*+,-./:;<=>?@[]^_{|}~') for _ in range([8, 63, 9, 20, 32, 33, 62, 15][i]))
        ssid = ''.join(rnd.choice('abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 _-.') for _ in range([1, 32, 7, 13, 31, 2, 20, 8][i]))
        if ssid.startswith('-'): ssid = 'x' + ssid[1:]
        out = subprocess.run(['wpa_passphrase', ssid, pw], capture_output=True, text=True).stdout
        psk = [l.strip()[4:] for l in out.splitlines() if l.strip().startswith('psk=')]
        if not psk: fails += 1; print("FAIL wpa_passphrase gave no psk= line:", out[:200]); continue
        check('pmk vs wpa_passphrase', ask('pmk', pw.encode(), ssid.encode()), psk[0]); tally("PBKDF2 PMK against wpa_supplicant's wpa_passphrase")
else: print("   (wpa_passphrase not installed: PMKs are compared with Python's hashlib only)")

for i in range(rounds):
    # passphrase -> PMK (few: 4096 rounds each)
    if i < 6:
        pw = ''.join(rnd.choice('abcdefghijklmnopqrstuvwxyzABCDEF0123456789 !#') for _ in range(rnd.randint(8, 63)))
        ssid = rb(rnd.randint(1, 32))
        check('pmk', ask('pmk', pw.encode(), ssid), wc.pmk_from_passphrase(pw, ssid).hex()); tally('PBKDF2 PMK')
    pmk, aa, spa, an, sn = rb(32), rb(6), rb(6), rb(32), rb(32)
    for akm in (2, 6, 8):
        kck, kek, tk = wc.derive_ptk(pmk, aa, spa, an, sn, akm)
        check(f'ptk akm {akm}', ask('ptk', pmk, aa, spa, an, sn, bytes([akm])), (kck + kek + tk).hex()); tally('PTK')
        fr = rb(rnd.randint(99, 300))
        ver = wc.key_ver(akm)
        check(f'mic ver {ver}', ask('mic', kck, bytes([ver]), fr), wc.eapol_mic(kck, ver, fr).hex()); tally('EAPOL MIC')
    # CCMP: every header shape
    kind = i % 5
    fc = [0x0108, 0x0188, 0x0208, 0x0388, 0x00C0][kind] | rnd.choice([0, 0x0800, 0x1000, 0x2000, 0x3800])
    hdr = struct.pack('<H', fc) + rb(2) + rb(18) + struct.pack('<H', rnd.getrandbits(16))
    if (fc & 0x300) == 0x300: hdr += rb(6)
    if fc & 0x80 and (fc & 0x0C) == 8: hdr += bytes([rnd.getrandbits(4) | rnd.choice([0, 0x80, 0x60]), rnd.getrandbits(8)])
    body = rb(rnd.randint(1, 1500))
    pn = rnd.getrandbits(48)
    enc = wc.ccmp_encrypt(tk, hdr + body, len(hdr), pn)
    check('ccmp encrypt', ask('ccmp', tk, pn.to_bytes(6, 'big'), bytes([len(hdr)]), hdr + body), enc.hex()); tally('CCMP encrypt')
    h2 = bytearray(hdr); h2[1] |= 0x40
    check('ccmp decrypt', ask('unccmp', tk, bytes([len(hdr)]), enc), '%012x ' % pn + (bytes(h2) + body).hex()); tally('CCMP decrypt')
    bad = bytearray(enc); bad[rnd.randrange(len(hdr) + 8, len(bad))] ^= 1 << rnd.randrange(8)
    check('ccmp tamper', ask('unccmp', tk, bytes([len(hdr)]), bytes(bad)), 'bad'); tally('CCMP tamper rejected')
    m = rb(rnd.randint(0, 200))
    check('cmac', ask('cmac', kck, m), wc.cmac(kck, m).hex()); tally('AES-CMAC')
    kd = rb(8 * rnd.randint(2, 40))
    w = aes_key_wrap(kek, kd)
    check('wrap', ask('wrap', kek, kd), w.hex()); check('unwrap', ask('unwrap', kek, w), kd.hex()); tally('AES key wrap')
    mg = struct.pack('<H', 0x00C0) + rb(2) + b'\xff' * 6 + rb(12) + rb(2) + rb(2)
    ipn = rnd.getrandbits(48)
    check('bip', ask('bip', kck, ipn.to_bytes(6, 'big'), mg), wc.bip_protect(kck, mg, ipn).hex()); tally('BIP MMIE')

# SAE
for i in range(max(4, rounds // 20)):
    a1, a2 = rb(6), rb(6)
    pw = ''.join(rnd.choice('abcdefghijklmnopqrstuvwxyz0123456789') for _ in range(rnd.randint(8, 30)))
    ssid = rb(rnd.randint(1, 32))
    check('sae hunting-and-pecking PWE', ask('sae_hnp', a1, a2, pw.encode()), wc.pt_bytes(wc.sae_pwe_hnp(a1, a2, pw)).hex()); tally('SAE PWE (hunting and pecking)')
    pt = wc.sae_pt(ssid, pw)
    check('sae PT', ask('sae_pt', ssid, pw.encode()), wc.pt_bytes(pt).hex()); tally('SAE PT (hash to element)')
    check('sae h2e PWE', ask('sae_h2e', ssid, pw.encode(), a1, a2), wc.pt_bytes(wc.sae_pwe_h2e(pt, a1, a2)).hex()); tally('SAE PWE (hash to element)')
    for h2e in (0, 1):
        ap = wc.Sae(a2, a1, pw, ssid, h2e)
        rand, mask = rnd.randrange(2, wc.R), rnd.randrange(2, wc.R)
        mine = wc.Sae(a1, a2, pw, ssid, h2e, rand, mask)
        mine.rx_commit(ap.commit()); ap.rx_commit(mine.commit())
        want = ' '.join([mine.scalar.to_bytes(32, 'big').hex(), wc.pt_bytes(mine.elem).hex(), mine.kck.hex(), mine.pmk.hex(), mine.confirm().hex()])
        got = ask('sae', a1, a2, pw.encode(), rand.to_bytes(32, 'big'), mask.to_bytes(32, 'big'), bytes([h2e]), ssid, ap.commit()[2:])
        check('sae exchange', got, want); tally('SAE exchange (scalar, element, KCK, PMK, confirm)')
        if got == want and not ap.rx_confirm(bytes.fromhex(got.split()[4])): check('sae confirm accepted by the Python AP', 'no', 'yes')
        if ap.pmk != mine.pmk: check('sae both sides same PMK', ap.pmk.hex(), mine.pmk.hex())
p.stdin.close()
for k, v in count.items(): print(f"   {k}: {v} cases")
print("crosscheck: %s" % ("all match" if not fails else f"{fails} MISMATCHES"))
sys.exit(1 if fails else 0)
