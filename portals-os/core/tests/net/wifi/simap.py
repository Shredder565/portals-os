"""simap.py - simulated access points and the "air" for the Wi-Fi host tests.

The station under test is a process (sta_host: the real 802.11 stack, TCP/IP
stack and a driver); this module plays everything else, in lock step with its
millisecond clock: access points that beacon, answer probes, authenticate
(open or SAE), associate, run the 4-way and group key handshakes as the
authenticator, encrypt/decrypt CCMP, and behind them a tiny LAN (DHCP server,
ARP, ping). The cryptography comes from wificrypto.py, not from the C code."""
import os, random, struct, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wificrypto as wc

BCAST = b'\xff' * 6
def mac(s): return bytes.fromhex(s.replace(':', ''))
def ip4(s): return bytes(int(x) for x in s.split('.'))
def csum(b):
    if len(b) & 1: b += b'\0'
    s = sum(struct.unpack('>%dH' % (len(b) // 2), b))
    while s >> 16: s = (s & 0xffff) + (s >> 16)
    return (~s) & 0xffff
RFC1042 = b'\xaa\xaa\x03\x00\x00\x00'

class Station:
    """the process under test + the lock-step protocol"""
    def __init__(self, exe, args=(), echo=False):
        self.p = subprocess.Popen([exe, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1 << 16)
        self.air, self.now, self.out, self.results, self.events, self.log, self.echo = None, 0, [], [], [], [], echo
        self.mac, self.name = None, ''
    def tick(self):
        while True:
            line = self.p.stdout.readline()
            if not line: raise RuntimeError("the station process ended:\n" + '\n'.join(self.log[-30:]))
            line = line.rstrip('\n')
            if line.startswith('t '):
                self.now = int(line[2:]); break
            if line.startswith('tx '):
                if line[3:5] == '40': self.events.append('probe')        # a probe request, in order with the 'chan N' events
                self.air.on_tx(bytes.fromhex(line[3:]))
            elif line.startswith('scan '):
                f = line.split()
                self.air.on_scan(int(f[1]), b'' if f[2] == '-' else bytes.fromhex(f[2]))
            elif line.startswith('res '): self.results.append(line[4:])
            elif line.startswith('ev '):
                self.events.append(line[3:])
                if line.startswith('ev ready'):
                    self.mac = bytes.fromhex(line.split()[2]); self.name = ' '.join(line.split()[3:])
            else:
                self.log.append(line)
                if self.echo: print('    | ' + line)
        self.air.tick(self.now)
        self.p.stdin.write(''.join(l + '\n' for l in self.out) + '.\n'); self.p.stdin.flush()
        self.out = []
    def run(self, ms):
        for _ in range(ms): self.tick()
    def until(self, pred, ms):
        for _ in range(ms):
            if pred(): return True
            self.tick()
        return pred()
    def cmd(self, text, ms=20000):
        n = len(self.results)
        self.out.append('cmd ' + text)
        if not self.until(lambda: len(self.results) > n, ms): raise RuntimeError('no answer to: ' + text)
        return self.results[-1]
    def status(self): return dict(kv.split('=', 1) for kv in self.cmd('status').split())
    def stats(self): return {k: int(v) for k, v in (kv.split('=') for kv in self.cmd('stats').split())}
    def connect(self, ssid, passphrase=None):
        return self.cmd('connect %s %s' % (ssid.encode().hex(), passphrase.encode().hex() if passphrase else '-'))
    def state(self): return int(self.status()['state'])
    def wait_state(self, st, ms):
        for _ in range(ms // 20 + 1):
            if self.state() == st: return True
            self.run(20)
        return False
    def close(self):
        self.sim_errors = None
        try: self.sim_errors = int(self.cmd('simerr', 100))
        except Exception: pass
        try: self.cmd('quit', 100)
        except Exception: pass
        self.p.stdin.close(); self.p.wait(timeout=5)

class Air:
    def __init__(self, sta):
        self.sta, self.aps, self.now, self.later = sta, [], 0, []
        self.tx_log = []          # every frame the station sent
        # a bad radio for DATA frames, both directions: impair = dict(loss=, reorder=, dup=) probabilities
        self.impair, self.rng, self.to_ap = None, random.Random(4711), []
        self.lost, self.reordered, self.replayed = 0, 0, 0
        sta.air = self
    def bad_radio(self, f):
        """-> list of delays for this frame ([] = lost; two entries = it is also replayed later)"""
        if not self.impair or (f[0] & 0x0c) != 8 or (f[0] & 0x40): return [0]
        im, r = self.impair, self.rng
        if r.random() < im.get('loss', 0): self.lost += 1; return []
        d = [0]
        if r.random() < im.get('reorder', 0): self.reordered += 1; d = [r.randint(2, 6)]
        if r.random() < im.get('dup', 0): self.replayed += 1; d.append(d[0] + r.randint(1, 8))
        return d
    def deliver(self, ap, frame, delay=1):
        for extra in self.bad_radio(frame):
            self.later.append((self.now + delay + extra, 'rx %d %d %s' % (ap.channel, ap.rssi, frame.hex())))
    def on_tx(self, f):
        self.tx_log.append(f)
        for extra in self.bad_radio(f):
            if extra: self.to_ap.append((self.now + extra, f)); continue
            for ap in self.aps:
                if ap.up: ap.rx(f)
    def on_scan(self, passive, probe):
        for ap in self.aps:
            if not ap.up: continue
            if probe: ap.rx(probe)
            if not ap.hidden or passive: self.deliver(ap, ap.beacon(), 5)
        self.later.append((self.now + 30, 'scandone'))
    def tick(self, now):
        self.now = now
        due = [f for t, f in self.to_ap if t <= now]
        self.to_ap = [(t, f) for t, f in self.to_ap if t > now]
        for f in due:
            for ap in self.aps:
                if ap.up: ap.rx(f)
        for ap in self.aps: ap.tick(now); ap.tcp_tick(now)
        due = [l for t, l in self.later if t <= now]
        self.later = [(t, l) for t, l in self.later if t > now]
        self.sta.out += due

KI_PAIRWISE, KI_INSTALL, KI_ACK, KI_MIC, KI_SECURE, KI_ENC = 0x08, 0x40, 0x80, 0x100, 0x200, 0x1000

class AP:
    def __init__(self, air, ssid, bssid, channel=6, rssi=-50, security='open', passphrase=None, hidden=False, ip='10.0.0.1', sta_ip='10.0.0.50'):
        self.air, self.ssid, self.bssid, self.channel, self.rssi = air, ssid.encode(), mac(bssid), channel, rssi
        self.security, self.passphrase, self.hidden = security, passphrase, hidden
        self.ip, self.sta_ip = ip4(ip), ip4(sta_ip)
        self.up, self.seq, self.beacons = True, 0, 0
        self.akms = {'open': [], 'wpa2': [2], 'wpa2-pmf': [6], 'wpa3': [8], 'wpa3-h2e': [8], 'wpa2wpa3': [2, 8], 'wpa1': [], 'wpa2-tkip-group': [2], 'enterprise': [1]}[security]
        self.mfpc = security in ('wpa2-pmf', 'wpa3', 'wpa3-h2e', 'wpa2wpa3')
        self.mfpr = security in ('wpa2-pmf', 'wpa3', 'wpa3-h2e')
        self.h2e = security in ('wpa3-h2e',)
        self.pmk_psk = wc.pmk_from_passphrase(passphrase, self.ssid) if passphrase and (2 in self.akms or 6 in self.akms) else None
        self.gtk, self.gtk_idx, self.gtk_pn = os.urandom(16), 1, 0
        self.igtk, self.igtk_idx, self.ipn = os.urandom(16), 4, 0
        self.reset_sta()
        # what the tests look at
        self.mic_failures = self.handshakes = self.group_rekeys_done = self.replays = self.decrypt_failures = 0
        self.sae_ok = self.sae_bad_confirm = 0
        self.eth_rx, self.echo_replies, self.arp_replies, self.pm, self.addba_status, self.sa_query_ok = [], 0, 0, 0, None, 0
        self.echo_seqs, self.qos_sn, self.addba_param = [], 0, 0
        self.tcp, self.tcp_ooo, self.tcp_rtx, self.tcp_segments = None, 0, 0, 0
        self.deauths_rx, self.assoc_reqs, self.reassoc_from, self.probes, self.ipv6_frames, self.nulls = [], 0, None, 0, 0, 0
        self.unprotected_after_keys = 0
        self.m2_ie_ok = None
        self.silent_m3 = False       # tests: never send message 3
        air.aps.append(self)

    def reset_sta(self):
        self.sta = None; self.authed = self.assoc = False; self.akm = 0
        self.ptk = None; self.keys_on = False; self.tx_pn = 0; self.rx_pn = -1; self.rx_pn_mgmt = -1
        self.anonce = None; self.replay = 0; self.hs_state = 0; self.hs_timer = 0; self.m1_tries = 0
        self.sae = None; self.pmk = None; self.sta_rsn = b''; self.buffered = []; self.sta_qos = False; self.sta_mfp = False
        self.dhcp_done = False; self.m4_repeats = 0

    # ---- frames ----
    def hdr(self, fc, a1, a3=None):
        self.seq = (self.seq + 1) & 0xfff
        return struct.pack('<HH', fc, 0) + a1 + self.bssid + (a3 or self.bssid) + struct.pack('<H', self.seq << 4)
    def rsn_ie(self):
        if not self.akms: return b''
        group = 2 if self.security == 'wpa2-tkip-group' else 4
        b = struct.pack('<H', 1) + bytes([0, 0x0f, 0xac, group]) + struct.pack('<H', 1) + bytes([0, 0x0f, 0xac, 4])
        b += struct.pack('<H', len(self.akms)) + b''.join(bytes([0, 0x0f, 0xac, a]) for a in self.akms)
        b += struct.pack('<H', (0x80 if self.mfpc else 0) | (0x40 if self.mfpr else 0))
        if self.mfpc: b += struct.pack('<H', 0) + bytes([0, 0x0f, 0xac, 6])
        return bytes([48, len(b)]) + b
    def ies(self, probe=False):
        ssid = b'' if (self.hidden and not probe) else self.ssid
        e = bytes([0, len(ssid)]) + ssid
        if self.channel <= 14: e += bytes([1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24]) + bytes([3, 1, self.channel])
        else: e += bytes([1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c]) + bytes([3, 1, self.channel])
        if not probe:
            pvb = 0x02 if self.buffered else 0                      # AID 1
            e += bytes([5, 4, 0, 1, 0, pvb])
        if self.channel <= 14: e += bytes([50, 4, 0x30, 0x48, 0x60, 0x6c])
        e += self.rsn_ie()
        if self.security == 'wpa1': e += bytes.fromhex('dd160050f20101000050f20201000050f20201000050f202')
        e += bytes([45, 26]) + struct.pack('<H', 0x002c) + bytes([0x17, 0xff, 0xff]) + bytes(21)
        e += bytes([61, 22, self.channel]) + bytes(21)
        if self.h2e: e += bytes([244, 1, 0x20])
        e += bytes.fromhex('dd180050f2020101800003a4000027a4000042435e0062322f00')
        return e
    def cap(self): return 0x0401 | (0x10 if self.security != 'open' else 0)
    def beacon(self, probe_to=None):
        self.beacons += 1
        h = self.hdr(0x50 if probe_to else 0x80, probe_to or BCAST)
        return h + struct.pack('<QHH', self.air.now * 1000, 100, self.cap()) + self.ies(probe_to is not None)
    def send(self, f, delay=1): self.air.deliver(self, f, delay)
    def send_mgmt(self, f):
        """robust management frames are protected once the keys are on (PMF)"""
        kind = f[0] & 0xfc
        if self.mfpc and self.keys_on and self.sta_mfp and kind in (0xc0, 0xa0, 0xd0):
            if f[4] & 1: f = wc.bip_protect(self.igtk, f, self.next_ipn(), self.igtk_idx)
            else: self.tx_pn += 1; f = wc.ccmp_encrypt(self.ptk[2], f, 24, self.tx_pn)
        self.send(f)
    def next_ipn(self): self.ipn += 1; return self.ipn
    def deauth(self, reason=7, to=None, protect=True, kind=0xc0):
        f = self.hdr(kind, to or self.sta or BCAST) + struct.pack('<H', reason)
        if protect: self.send_mgmt(f)
        else: self.send(f)

    # ---- data to the station ----
    def send_eth(self, dst, src, etype, payload, encrypt=None, amsdu=None, pn=None, qos=None, retry=False, sn=None, hold=False):
        """sn: the sequence number (QoS data of TID 0 has its own counter, as in a real AP); hold: build and
        encrypt (the packet number is taken now) but do not send - the caller sends it later, out of order"""
        group = dst[0] & 1
        qos = (self.sta_qos and not group) if qos is None else qos
        fc = (0x0288 if qos else 0x0208) | (0x0800 if retry else 0)
        h = self.hdr(fc, dst, src)
        if qos and not group:
            if sn is None: self.qos_sn = sn = (self.qos_sn + 1) & 0xfff
            else: self.qos_sn = sn
            h = h[:22] + struct.pack('<H', sn << 4)
        if qos: h += bytes([0x80 if amsdu else 0, 0])
        body = amsdu if amsdu else RFC1042 + struct.pack('>H', etype) + payload
        enc = self.keys_on if encrypt is None else encrypt
        if enc:
            if group:
                if pn is None: self.gtk_pn += 1; pn = self.gtk_pn
                f = wc.ccmp_encrypt(self.gtk, h + body, len(h), pn, self.gtk_idx)
            else:
                if pn is None: self.tx_pn += 1; pn = self.tx_pn
                f = wc.ccmp_encrypt(self.ptk[2], h + body, len(h), pn)
        else: f = h + body
        if not hold: self.send(f)
        return f
    def ip_packet(self, proto, src, dst, payload):
        h = struct.pack('>BBHHHBBH', 0x45, 0, 20 + len(payload), 1, 0, 64, proto, 0) + src + dst
        return h[:10] + struct.pack('>H', csum(h)) + h[12:] + payload
    def ping_sta(self, ident=0x1234, seq=1, size=32, **kw):
        icmp = struct.pack('>BBHHH', 8, 0, 0, ident, seq) + bytes(range(size))
        icmp = icmp[:2] + struct.pack('>H', csum(icmp)) + icmp[4:]
        return self.send_eth(self.sta, self.bssid, 0x0800, self.ip_packet(1, self.ip, self.sta_ip, icmp), **kw)
    def arp_request_sta(self, **kw):
        arp = struct.pack('>HHBBH', 1, 0x0800, 6, 4, 1) + self.bssid + self.ip + bytes(6) + self.sta_ip
        return self.send_eth(BCAST, self.bssid, 0x0806, arp, **kw)

    # ---- EAPOL-Key ----
    def key_frame(self, info, nonce=bytes(32), rsc=bytes(8), data=b'', kck=None):
        ver = wc.key_ver(self.akm)
        self.replay += 1
        f = bytearray(struct.pack('>BBH', 2, 3, 95 + len(data)) + bytes([2]) + struct.pack('>HH', info | ver, 16) +
                      struct.pack('>Q', self.replay) + nonce + bytes(16) + rsc + bytes(8) + bytes(16) + struct.pack('>H', len(data)) + data)
        if kck: f[81:97] = wc.eapol_mic(kck, ver, bytes(f))
        return bytes(f)
    def gtk_kde(self):
        kd = bytes([0xdd, 22, 0, 0x0f, 0xac, 1, self.gtk_idx, 0]) + self.gtk
        if self.mfpc and self.sta_mfp:
            kd += bytes([0xdd, 28, 0, 0x0f, 0xac, 9]) + struct.pack('<H', self.igtk_idx) + self.ipn.to_bytes(6, 'little') + self.igtk
        return kd
    def wrap(self, kd):
        if len(kd) % 8: kd += b'\xdd' + bytes((-len(kd) - 1) % 8)
        return wc.aes_key_wrap(self.ptk[1], kd)
    def send_m1(self):
        self.anonce = self.anonce or os.urandom(32)
        self.m1_tries += 1
        self.hs_state, self.hs_timer = 1, self.air.now + 1000
        self.send_eth(self.sta, self.bssid, 0x888e, self.key_frame(KI_PAIRWISE | KI_ACK, self.anonce), encrypt=False)
    def send_m3(self):
        kd = self.rsn_ie() + (bytes([244, 1, 0x20]) if self.h2e else b'') + self.gtk_kde()
        f = self.key_frame(KI_PAIRWISE | KI_INSTALL | KI_ACK | KI_MIC | KI_SECURE | KI_ENC, self.anonce,
                           self.gtk_pn.to_bytes(6, 'little') + bytes(2), self.wrap(kd), self.ptk[0])
        self.hs_state, self.hs_timer = 3, self.air.now + 1000
        self.last_m3 = f
        self.send_eth(self.sta, self.bssid, 0x888e, f, encrypt=False)
    def rekey_group(self):
        self.gtk, self.gtk_idx, self.gtk_pn = os.urandom(16), 3 - self.gtk_idx, 0
        f = self.key_frame(KI_ACK | KI_MIC | KI_SECURE | KI_ENC, rsc=bytes(8), data=self.wrap(self.gtk_kde()), kck=self.ptk[0])
        self.hs_state = 5
        self.send_eth(self.sta, self.bssid, 0x888e, f)
    def rx_eapol(self, e, encrypted):
        if len(e) < 99 or e[1] != 3: return
        info = struct.unpack('>H', e[5:7])[0]
        if struct.unpack('>Q', e[9:17])[0] != self.replay: return
        zeroed = e[:81] + bytes(16) + e[97:]
        ver = wc.key_ver(self.akm)
        if self.hs_state == 1 and (info & KI_PAIRWISE) and (info & KI_MIC) and not (info & KI_SECURE):       # message 2
            ptk = wc.derive_ptk(self.pmk, self.bssid, self.sta, self.anonce, e[17:49], self.akm)
            if wc.eapol_mic(ptk[0], ver, zeroed) != e[81:97]:
                self.mic_failures += 1
                return
            kdl = struct.unpack('>H', e[97:99])[0]
            kd = e[99:99 + kdl]
            self.m2_ie_ok = kd[:len(self.sta_rsn)] == self.sta_rsn
            self.ptk = ptk
            if not self.silent_m3: self.send_m3()
        elif self.hs_state == 3 and (info & KI_PAIRWISE) and (info & KI_SECURE):                               # message 4
            if wc.eapol_mic(self.ptk[0], ver, zeroed) != e[81:97]: self.mic_failures += 1; return
            self.keys_on, self.hs_state = True, 4
            self.handshakes += 1
        elif self.hs_state == 4 and (info & KI_PAIRWISE) and (info & KI_SECURE):                               # message 4 again (after a repeated message 3)
            if wc.eapol_mic(self.ptk[0], ver, zeroed) == e[81:97]: self.m4_repeats += 1
        elif self.hs_state == 5 and not (info & KI_PAIRWISE):                                                  # group message 2
            if wc.eapol_mic(self.ptk[0], ver, zeroed) != e[81:97] or not encrypted: self.mic_failures += 1; return
            self.hs_state = 4
            self.group_rekeys_done += 1

    # ---- the LAN behind the AP ----
    def rx_eth(self, dst, src, etype, p):
        self.eth_rx.append((dst, src, etype, p))
        if etype == 0x86dd: self.ipv6_frames += 1
        if etype == 0x0806 and len(p) >= 28:
            op = struct.unpack('>H', p[6:8])[0]
            if op == 1 and p[24:28] == self.ip:
                self.send_eth(src, self.bssid, 0x0806, struct.pack('>HHBBH', 1, 0x0800, 6, 4, 2) + self.bssid + self.ip + p[8:14] + p[14:18])
            elif op == 2: self.arp_replies += 1
        if etype != 0x0800 or len(p) < 20: return
        ihl = (p[0] & 15) * 4
        proto, sip, dip, pl = p[9], p[12:16], p[16:20], p[ihl:struct.unpack('>H', p[2:4])[0]]   # (Ethernet padding is not payload)
        if proto == 1 and len(pl) >= 8:
            if pl[0] == 8 and dip == self.ip:
                r = bytes([0, 0, 0, 0]) + pl[4:]
                self.send_eth(src, self.bssid, 0x0800, self.ip_packet(1, self.ip, sip, r[:2] + struct.pack('>H', csum(r)) + r[4:]))
            elif pl[0] == 0: self.echo_replies += 1; self.echo_seqs.append(struct.unpack('>H', pl[6:8])[0])
        if proto == 6 and len(pl) >= 20 and dip == self.ip: self.tcp_rx(src, sip, pl)
        if proto == 17 and len(pl) >= 8 and struct.unpack('>H', pl[2:4])[0] == 67: self.dhcp(src, pl[8:])
    # ---- a small TCP echo server (port 7) behind the access point ----
    def tcp_send(self, c, flags, data=b'', seq=None):
        seq = c['nxt'] if seq is None else seq
        h = struct.pack('>HHIIBBHHH', 7, c['port'], seq & 0xffffffff, c['rcv'] & 0xffffffff, 0x50, flags, 16000, 0, 0)
        ph = self.ip + c['ip'] + struct.pack('>BBH', 0, 6, len(h) + len(data))
        h = h[:16] + struct.pack('>H', csum(ph + h + data)) + h[18:]
        self.send_eth(c['mac'], self.bssid, 0x0800, self.ip_packet(6, self.ip, c['ip'], h + data))
    def tcp_pump(self, c):
        """send what the window allows (8 segments of 1000 bytes); go-back-N on a timeout"""
        while c['nxt'] - c['una'] < 8000 and c['nxt'] - c['una'] < len(c['out']):
            o = c['nxt'] - c['una']
            d = c['out'][o:o + 1000]
            self.tcp_send(c, 0x18, d); c['nxt'] += len(d); self.tcp_segments += 1; c['max'] = max(c['max'], c['nxt'])
    def tcp_rx(self, mac, sip, seg):
        sport, dport, seq, ack, off, flags = struct.unpack('>HHIIBB', seg[:14])
        data = seg[(off >> 4) * 4:]
        c = self.tcp
        if dport != 7: return
        if flags & 2:
            c = self.tcp = dict(mac=mac, ip=sip, port=sport, rcv=seq + 1, una=5001, nxt=5000, max=5001, out=b'', got=0, bad=0, fin=False, t=self.air.now)
            self.tcp_send(c, 0x12); c['nxt'] = 5001; c['max'] = 5001
            return
        if not c or sport != c['port'] or flags & 4: return
        if flags & 0x10 and c['una'] < ack <= c['max']:              # (max: after a go-back-N, bytes sent before may be acknowledged)
            c['out'] = c['out'][ack - c['una']:]; c['una'] = ack; c['t'] = self.air.now
            if c['nxt'] < ack: c['nxt'] = ack
        if data and seq == c['rcv']:
            for i, b in enumerate(data):
                n = c['got'] + i
                if b != (n * 7 + (n >> 8) + 3) & 0xff: c['bad'] += 1
            c['got'] += len(data); c['rcv'] += len(data); c['out'] += data
        elif data: self.tcp_ooo += 1                                # lost / reordered / repeated on the way: the ACK below says what we have
        if flags & 1 and seq + len(data) == c['rcv'] and not c['fin']:
            c['rcv'] += 1; c['fin'] = True
            self.tcp_send(c, 0x11); c['nxt'] += 1
            return
        before = c['nxt']
        self.tcp_pump(c)
        if (data or flags & 1) and c['nxt'] == before: self.tcp_send(c, 0x10)
    def tcp_tick(self, now):
        c = self.tcp
        if c and not c['fin'] and c['una'] < c['nxt'] and now - c['t'] > 250:
            c['t'] = now; c['nxt'] = c['una']; self.tcp_rtx += 1
            self.tcp_pump(c)
    def dhcp(self, src, m):
        if len(m) < 240 or m[0] != 1: return
        mtype, i = 0, 240
        while i + 1 < len(m) and m[i] != 255:
            if m[i] == 53: mtype = m[i + 2]
            i += 2 + m[i + 1]
        rtype = {1: 2, 3: 5}.get(mtype)
        if not rtype: return
        r = struct.pack('>BBBBIHH', 2, 1, 6, 0, struct.unpack('>I', m[4:8])[0], 0, 0x8000) + bytes(4) + self.sta_ip + self.ip + bytes(4) + m[28:44] + bytes(192)
        r += bytes([99, 130, 83, 99, 53, 1, rtype, 54, 4]) + self.ip + bytes([51, 4, 0, 0, 14, 16, 1, 4, 255, 255, 255, 0, 3, 4]) + self.ip + bytes([6, 4]) + self.ip + b'\xff'
        udp = struct.pack('>HHHH', 67, 68, 8 + len(r), 0) + r
        self.send_eth(BCAST, self.bssid, 0x0800, self.ip_packet(17, self.ip, b'\xff' * 4, udp))
        self.dhcp_done = rtype == 5

    # ---- receive ----
    def rx(self, f):
        fc = struct.unpack('<H', f[:2])[0]
        kind, a1, a2, a3 = fc & 0xfc, f[4:10], f[10:16], f[16:22]
        if kind == 0x40:                                               # probe request
            ies = f[24:]
            ssid = ies[2:2 + ies[1]] if len(ies) >= 2 and ies[0] == 0 else b''
            self.probes += 1
            if ssid == self.ssid or (not ssid and not self.hidden): self.send(self.beacon(a2), 3)
            return
        if a1 != self.bssid: return
        if (fc & 0x0c) == 0: return self.rx_mgmt(fc, kind, a2, f)
        if (fc & 0x0c) != 8 or not (fc & 0x100) or a2 != self.sta: return
        self.pm = 1 if fc & 0x1000 else 0
        if fc & 0x40:                                                  # null frame
            self.nulls += 1
            if not self.pm: self.flush_buffered()
            return
        hl = 26 if fc & 0x80 else 24
        encrypted = bool(fc & 0x4000)
        if encrypted:
            if not self.ptk: return
            try: pn, f = wc.ccmp_decrypt(self.ptk[2], f, hl)
            except Exception: self.decrypt_failures += 1; return
            if pn <= self.rx_pn: self.replays += 1; return
            self.rx_pn = pn
        elif self.keys_on: self.unprotected_after_keys += 1; return
        body = f[hl:]
        if body[:6] != RFC1042: return
        etype = struct.unpack('>H', body[6:8])[0]
        if etype == 0x888e: return self.rx_eapol(body[8:], encrypted)
        if self.akms and not self.keys_on: return
        self.rx_eth(a3, a2, etype, body[8:])
    def flush_buffered(self):
        for a in self.buffered: self.send_eth(*a)
        self.buffered = []
    def rx_mgmt(self, fc, kind, sa, f):
        if fc & 0x4000:                                                # protected (PMF)
            if not self.ptk or sa != self.sta: return
            try: pn, f = wc.ccmp_decrypt(self.ptk[2], f, 24)
            except Exception: self.decrypt_failures += 1; return
            if pn <= self.rx_pn: self.replays += 1; return
            self.rx_pn = pn
        elif self.keys_on and self.mfpc and self.sta_mfp and kind in (0xc0, 0xa0, 0xd0): self.unprotected_after_keys += 1; return
        b = f[24:]
        if kind == 0xb0:                                               # authentication
            alg, trans, status = struct.unpack('<HHH', b[:6])
            if alg == 0:
                if self.security in ('wpa3', 'wpa3-h2e'): return self.send(self.hdr(0xb0, sa) + struct.pack('<HHH', 0, 2, 13))
                self.reset_sta(); self.sta, self.authed = sa, True
                self.send(self.hdr(0xb0, sa) + struct.pack('<HHH', 0, 2, 0))
            elif alg == 3 and 8 in self.akms:
                if trans == 1:
                    h2e = status == 126
                    self.reset_sta(); self.sta = sa
                    self.sae = wc.Sae(self.bssid, sa, self.passphrase, self.ssid, h2e)
                    if not self.sae.rx_commit(b[6:]): return self.send(self.hdr(0xb0, sa) + struct.pack('<HHH', 3, 1, 1))
                    self.send(self.hdr(0xb0, sa) + struct.pack('<HHH', 3, 1, 126 if h2e else 0) + self.sae.commit())
                elif trans == 2 and self.sae:
                    if not self.sae.rx_confirm(b[6:]): self.sae_bad_confirm += 1; return
                    self.sae_ok += 1
                    self.authed, self.pmk = True, self.sae.pmk
                    self.send(self.hdr(0xb0, sa) + struct.pack('<HHH', 3, 2, 0) + self.sae.confirm())
        elif kind in (0x00, 0x20) and self.authed and sa == self.sta:   # (re)association request
            self.assoc_reqs += 1
            ies = b[4:] if kind == 0 else b[10:]
            if kind == 0x20: self.reassoc_from = b[4:10]
            self.sta_rsn, self.sta_qos, self.sta_mfp, i = b'', False, False, 0
            while i + 2 <= len(ies):
                if ies[i] == 48:
                    self.sta_rsn = ies[i:i + 2 + ies[i + 1]]
                    r = self.sta_rsn[2:]
                    akm = r[17] if len(r) >= 18 else 0
                    caps = struct.unpack('<H', r[18:20])[0] if len(r) >= 20 else 0
                    self.akm, self.sta_mfp = akm, bool(caps & 0x80)
                if ies[i] == 221 and ies[i + 2:i + 6] == b'\x00\x50\xf2\x02': self.sta_qos = True
                i += 2 + ies[i + 1]
            status = 0
            if self.akms and self.akm not in self.akms: status = 43
            if self.mfpr and not self.sta_mfp: status = 31
            self.send(self.hdr(0x10 if kind == 0 else 0x30, sa) + struct.pack('<HHH', self.cap(), status, 0xc001) + self.ies(True))
            if status: return
            self.assoc = True
            if self.akms:
                if self.akm in (2, 6): self.pmk = self.pmk_psk
                self.hs_state, self.hs_timer, self.m1_tries = 0, self.air.now + 5, 0
            else: self.keys_on = False
        elif kind in (0xc0, 0xa0) and sa == self.sta:
            self.deauths_rx.append(struct.unpack('<H', b[:2])[0])
            self.reset_sta()
        elif kind == 0xd0 and sa == self.sta:
            if b[0] == 3 and b[1] == 1: self.addba_status = struct.unpack('<H', b[3:5])[0]; self.addba_param = struct.unpack('<H', b[5:7])[0]
            if b[0] == 8 and b[1] == 1 and b[2:4] == b'\x55\xaa': self.sa_query_ok += 1
    def tick(self, now):
        if self.up and now % 100 == (self.channel * 7) % 100: self.send(self.beacon(), 0)
        if self.assoc and self.akms and self.pmk and self.hs_state in (0, 1, 3) and now >= self.hs_timer:
            if self.hs_state == 0 or (self.hs_state == 1 and self.m1_tries < 2 and not self.mic_failures): self.send_m1()
            elif self.hs_state == 3 and not self.silent_m3: self.send_m3()
            else:                                                      # no (valid) message 2: 4-way handshake timeout
                self.deauth(15, protect=False)
                self.reset_sta()
