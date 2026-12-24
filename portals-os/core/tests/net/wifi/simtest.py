#!/usr/bin/env python3
"""simtest.py - the station (802.11 stack + TCP/IP stack + a driver) against
simulated access points: scan, open / WPA2 / WPA2+PMF / WPA3 networks, DHCP and
ping through CCMP, wrong passphrase, group rekey, deauth and reconnect, replay
and key-reinstallation attacks, A-MSDU, roaming, beacon loss, power save.
usage: simtest.py <sta_host binary> [--driver fake|8265|9260|ax200|ax210] [--soft-scan] [-v] [-k name]"""
import struct, sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from simap import Station, Air, AP, BCAST, RFC1042
import wificrypto as wc

exe = sys.argv[1]
driver = sys.argv[sys.argv.index('--driver') + 1] if '--driver' in sys.argv else 'fake'
only = sys.argv[sys.argv.index('-k') + 1] if '-k' in sys.argv else None
verbose = '-v' in sys.argv
extra = (['--soft-scan'] if '--soft-scan' in sys.argv else [])
fails, passed = 0, 0
CONNECTED = 6
# the Intel driver's bring-up (firmware load, calibration) takes simulated time before the first command
BOOT_MS = 50 if driver == 'fake' else 3000
AMPDU = driver == 'fake'      # drivers with wifi_ops.ampdu_rx

def ok(cond, what):
    global fails, passed
    if cond: passed += 1; print(f"  PASS {what}")
    else: fails += 1; print(f"  FAIL {what}")
    return cond

all_stations = []
def setup(*aps):
    sta = Station(exe, ['--driver', driver] + extra + (['--verbose'] if verbose else []), echo=verbose)
    air = Air(sta)
    out = [AP(air, **a) for a in aps]
    all_stations.append(sta)
    sta.until(lambda: sta.mac is not None, 20000)
    sta.run(BOOT_MS)
    return (sta, air, *out)

def connect_ok(sta, ap, ssid, pw, what, ms=8000):
    sta.connect(ssid, pw)
    r = sta.wait_state(CONNECTED, ms)
    ok(r, what)
    if r:
        got = sta.until(lambda: sta.status()['ip'] != '0.0.0.0', 6000)
        ok(got and sta.status()['ip'] == '10.0.0.50', "DHCP: address 10.0.0.50 leased through the access point")
    return r

def ping_both(sta, ap, what=''):
    r = sta.cmd('ping 10.0.0.1')
    ok(r.startswith('ping') and int(r.split()[1]) >= 0, f"ping the gateway from the station{what} ({r})")
    n = ap.echo_replies
    ap.ping_sta()
    ok(sta.until(lambda: ap.echo_replies > n, 500), f"ping the station from the LAN{what}")

def t_scan():
    sta, air, a, b, c, d, e, f = setup(
        dict(ssid='OpenNet', bssid='02:aa:00:00:00:01', channel=1, rssi=-40),
        dict(ssid='HomeWPA2', bssid='02:aa:00:00:00:02', channel=6, rssi=-55, security='wpa2', passphrase='correct horse'),
        dict(ssid='Modern', bssid='02:aa:00:00:00:03', channel=36, rssi=-60, security='wpa3-h2e', passphrase='sae password'),
        dict(ssid='Legacy', bssid='02:aa:00:00:00:04', channel=11, rssi=-80, security='wpa1'),
        dict(ssid='Office', bssid='02:aa:00:00:00:05', channel=149, rssi=-70, security='enterprise'),
        dict(ssid='Mixed', bssid='02:aa:00:00:00:06', channel=6, rssi=-65, security='wpa2wpa3', passphrase='transition'))
    sta.cmd('scan')
    sta.until(lambda: int(sta.status()['scanseq']) >= 1, 5000)
    l = sta.cmd('list').split()
    nets = {bytes.fromhex(x.split(',')[0]).decode(): x.split(',')[1:] for x in l[1:]}
    ok(len(nets) == 6, f"scan finds the six networks ({', '.join(nets)})")
    sec = {k: int(v[2]) for k, v in nets.items()}
    ok(sec == {'OpenNet': 0, 'HomeWPA2': 3, 'Modern': 4, 'Legacy': 2, 'Office': 5, 'Mixed': 3}, f"security types parsed from the RSN / WPA elements ({sec})")
    ok(nets['OpenNet'][0] == '1' and nets['Modern'][0] == '36' and int(nets['OpenNet'][1]) == -40, "channels and signal strength")
    ok(int(nets['Mixed'][4], 16) == (1 << 2 | 1 << 8) and nets['Modern'][3] == '2', "AKM suites and management frame protection flags")
    ok(l[1].startswith('OpenNet'.encode().hex()), "strongest network first")
    sta.close()

def t_open():
    sta, air, ap = setup(dict(ssid='OpenNet', bssid='02:aa:00:00:00:01', channel=1))
    if connect_ok(sta, ap, 'OpenNet', None, "open network: scan, authenticate, associate"):
        ping_both(sta, ap)
        ok(ap.ipv6_frames > 0, "IPv6 frames (router solicitation / MLD) leave through wlan0")
        sta.cmd('disconnect'); sta.run(50)
        ok(ap.deauths_rx == [3] and sta.state() == 0, "disconnect sends a deauthentication (reason 3)")
    sta.close()

def t_wpa2():
    sta, air, ap = setup(dict(ssid='HomeWPA2', bssid='02:aa:00:00:00:02', channel=6, security='wpa2', passphrase='correct horse battery'))
    if not connect_ok(sta, ap, 'HomeWPA2', 'correct horse battery', "WPA2-PSK: 4-way handshake completes"): return sta.close()
    ok(ap.handshakes == 1 and ap.mic_failures == 0 and ap.m2_ie_ok, "the AP (Python crypto) accepted our message 2 and 4 MICs; RSN element echoed")
    ok(ap.unprotected_after_keys == 0 and ap.rx_pn >= 1, "everything after the handshake is CCMP-encrypted")
    ping_both(sta, ap, " (CCMP both ways)")
    n = ap.arp_replies
    ap.arp_request_sta()
    ok(sta.until(lambda: ap.arp_replies > n, 500), "broadcast frame under the group key (GTK) is received")
    # replay: the same encrypted frame again
    s0 = sta.stats(); n = ap.echo_replies
    f = ap.ping_sta(seq=7); sta.run(20)
    ap.send(f); sta.run(30)
    s1 = sta.stats()
    ok(ap.echo_replies == n + 1 and s1['replay'] == s0['replay'] + 1, "a replayed CCMP frame is dropped (packet number check)")
    # damaged ciphertext
    bad = bytearray(ap.ping_sta(seq=8)); sta.run(20)
    ap.tx_pn += 1; bad2 = bytearray(ap.ping_sta(seq=9)); 
    s0 = sta.stats(); n = ap.echo_replies
    bad[-3] ^= 0x10; bad[30] ^= 1
    ap.send(bytes(bad)); sta.run(30)
    ok(sta.stats()['decrypt_fail'] >= s0['decrypt_fail'] + 1, "a frame with a damaged MIC is dropped")
    # plaintext data once keys are installed
    n = ap.echo_replies; s0 = sta.stats()
    ap.ping_sta(seq=10, encrypt=False); sta.run(30)
    ok(ap.echo_replies == n and sta.stats()['dropped'] > s0['dropped'], "an unencrypted data frame is dropped once keys are installed")
    # A-MSDU with two pings
    def sub(seq):
        icmp = struct.pack('>BBHHH', 8, 0, 0, 0x77, seq) + bytes(24)
        icmp = icmp[:2] + struct.pack('>H', __import__('simap').csum(icmp)) + icmp[4:]
        m = RFC1042 + b'\x08\x00' + ap.ip_packet(1, ap.ip, ap.sta_ip, icmp)
        s = sta.mac + ap.bssid + struct.pack('>H', len(m)) + m
        return s + bytes(-len(s) % 4)
    n = ap.echo_replies
    ap.send_eth(sta.mac, ap.bssid, 0, b'', amsdu=sub(1) + sub(2), qos=True)
    ok(sta.until(lambda: ap.echo_replies >= n + 2, 500) and sta.stats()['amsdu'] == 1, "A-MSDU: both subframes reach the IP stack")
    # a block ack request for a TID we do not have (8..15 are not used by us) is declined
    ap.send(ap.hdr(0xd0, sta.mac) + bytes([3, 0, 9]) + struct.pack('<HHH', 0x1002 | 9 << 2, 0, 0))
    ok(sta.until(lambda: ap.addba_status is not None, 300) and ap.addba_status == 37, "ADDBA request for TID 9 declined")
    # key reinstallation attack: message 3 again
    pn0 = sta.stats()['tx_pn']
    ap.hs_state = 3; ap.replay += 1
    m3 = bytearray(ap.last_m3); m3[9:17] = struct.pack('>Q', ap.replay); m3[81:97] = bytes(16)
    m3[81:97] = wc.eapol_mic(ap.ptk[0], 2, bytes(m3)); ap.hs_state = 4
    ap.send_eth(sta.mac, ap.bssid, 0x888e, bytes(m3))
    sta.run(50)
    r = sta.cmd('ping 10.0.0.1')
    ok(ap.m4_repeats == 1 and sta.stats()['tx_pn'] > pn0 and int(r.split()[1]) >= 0, "replayed message 3 (KRACK): answered, key NOT reinstalled, packet numbers keep counting")
    # group rekey
    ap.rekey_group()
    ok(sta.until(lambda: ap.group_rekeys_done == 1, 500), "group key handshake: new GTK accepted")
    n = ap.arp_replies
    ap.arp_request_sta()
    ok(sta.until(lambda: ap.arp_replies > n, 500), "broadcast under the new GTK is received")
    # deauth -> reconnect by itself
    ap.deauth(7)
    sta.run(30)
    ok(sta.state() != CONNECTED and sta.status()['ip'] == '0.0.0.0', "deauthentication: link and address dropped")
    ok(sta.wait_state(CONNECTED, 8000) and ap.handshakes == 2, "reconnects by itself (new 4-way handshake)")
    ok(sta.until(lambda: sta.status()['ip'] == '10.0.0.50', 6000), "DHCP again after the reconnect")
    ping_both(sta, ap, " after the reconnect")
    sta.close()

def t_wrongpass():
    sta, air, ap = setup(dict(ssid='HomeWPA2', bssid='02:aa:00:00:00:02', channel=6, security='wpa2', passphrase='correct horse battery'))
    sta.connect('HomeWPA2', 'wrong password!')
    sta.until(lambda: ap.mic_failures >= 1, 6000)
    ok(ap.mic_failures >= 1 and ap.handshakes == 0, "wrong passphrase: the AP rejects the MIC of message 2")
    sta.until(lambda: (lambda s: int(s['err']) == 12 and s['retry'] == '0' and s['state'] == '0')(sta.status()), 12000)
    st = sta.status()
    ok(int(st['err']) == 12 and int(st['state']) == 0, f"the station reports \"wrong passphrase\" and stops trying (error {st['err']}, {ap.assoc_reqs} attempts)")
    ok(ap.assoc_reqs == 2, "exactly two attempts, then it leaves the AP alone")
    sta.run(3000)
    ok(ap.assoc_reqs == 2 and st['ip'] == '0.0.0.0', "no further attempts, no address")
    # and the right one still works afterwards
    connect_ok(sta, ap, 'HomeWPA2', 'correct horse battery', "the right passphrase then connects")
    sta.close()

def t_m3_tamper():
    sta, air, ap = setup(dict(ssid='HomeWPA2', bssid='02:aa:00:00:00:02', channel=6, security='wpa2', passphrase='correct horse battery'))
    ap.silent_m3 = True
    sta.connect('HomeWPA2', 'correct horse battery')
    sta.until(lambda: ap.ptk is not None, 6000)
    sta.run(20)
    # message 3 with a wrong MIC, then one whose RSN element differs from the beacon's (downgrade)
    kd = ap.rsn_ie() + ap.gtk_kde()
    f = bytearray(ap.key_frame(0x08 | 0x40 | 0x80 | 0x100 | 0x200 | 0x1000, ap.anonce, bytes(8), ap.wrap(kd), ap.ptk[0])); f[85] ^= 1
    ap.send_eth(sta.mac, ap.bssid, 0x888e, bytes(f), encrypt=False); sta.run(30)
    ok(sta.state() == 5 and sta.stats()['m3'] == 0, "message 3 with a bad MIC is ignored")
    rsn = bytearray(ap.rsn_ie()); rsn[13] = 2          # pairwise cipher TKIP instead of CCMP
    f = ap.key_frame(0x08 | 0x40 | 0x80 | 0x100 | 0x200 | 0x1000, ap.anonce, bytes(8), ap.wrap(bytes(rsn) + ap.gtk_kde()), ap.ptk[0])
    ap.send_eth(sta.mac, ap.bssid, 0x888e, f, encrypt=False); sta.run(50)
    ok(sta.state() != CONNECTED and 17 in ap.deauths_rx, "message 3 whose RSN element differs from the beacon: handshake aborted (deauth reason 17)")
    sta.close()

def t_pmf():
    sta, air, ap = setup(dict(ssid='Protected', bssid='02:aa:00:00:00:07', channel=11, security='wpa2-pmf', passphrase='management frames'))
    if not connect_ok(sta, ap, 'Protected', 'management frames', "WPA2-PSK-SHA256 with management frame protection required"): return sta.close()
    st = sta.status()
    ok(st['akm'] == '6' and st['mfp'] == '1' and ap.mic_failures == 0, "AKM 6: KDF-SHA256 PTK and AES-CMAC MICs accepted by the AP")
    ping_both(sta, ap)
    ap.deauth(7, protect=False); sta.run(50)
    ok(sta.state() == CONNECTED, "a forged (unprotected) deauthentication is ignored")
    ap.deauth(7, to=BCAST, protect=False); sta.run(50)
    ok(sta.state() == CONNECTED, "a forged broadcast deauthentication (no MMIE) is ignored")
    f = ap.hdr(0xd0, sta.mac) + bytes([8, 0, 0x55, 0xaa])
    ap.send_mgmt(f)
    ok(sta.until(lambda: ap.sa_query_ok == 1, 300), "SA Query request (CCMP-protected action frame) answered, protected")
    ap.send(ap.hdr(0xd0, sta.mac) + bytes([8, 0, 0x55, 0xaa])); sta.run(50)
    ok(ap.sa_query_ok == 1, "an unprotected SA Query is ignored")
    ap.deauth(7, to=BCAST); sta.run(50)
    ok(sta.state() != CONNECTED, "a broadcast deauthentication with a valid BIP MMIE is honoured")
    ok(sta.wait_state(CONNECTED, 8000), "and the station reconnects")
    ap.deauth(7); sta.run(50)
    ok(sta.state() != CONNECTED, "a CCMP-protected unicast deauthentication is honoured")
    sta.wait_state(CONNECTED, 8000)
    sta.cmd('disconnect'); sta.run(50)
    ok(ap.deauths_rx[-1:] == [3] and ap.unprotected_after_keys == 0, "our own deauthentication goes out protected")
    sta.close()

def t_sae(h2e):
    sec = 'wpa3-h2e' if h2e else 'wpa3'
    name = 'WPA3-SAE (hash-to-element)' if h2e else 'WPA3-SAE (hunting-and-pecking)'
    sta, air, ap = setup(dict(ssid='Modern', bssid='02:aa:00:00:00:03', channel=36, security=sec, passphrase='sae password 1'))
    if connect_ok(sta, ap, 'Modern', 'sae password 1', f"{name}: commit/confirm with the Python AP, then the 4-way handshake"):
        st = sta.status()
        ok(ap.sae_ok == 1 and st['akm'] == '8' and st['mfp'] == '1' and ap.mic_failures == 0, "same PMK on both sides (the AP accepted the MICs keyed from it)")
        ping_both(sta, ap)
    sta.cmd('disconnect'); sta.run(100)
    sta.connect('Modern', 'not the password')
    sta.until(lambda: int(sta.status()['err']) == 12, 15000)
    ok(ap.sae_bad_confirm >= 1 and int(sta.status()['err']) == 12, "wrong SAE password: confirm rejected, reported as wrong passphrase")
    sta.close()

def t_transition():
    sta, air, ap = setup(dict(ssid='Mixed', bssid='02:aa:00:00:00:06', channel=6, security='wpa2wpa3', passphrase='transition mode'))
    if connect_ok(sta, ap, 'Mixed', 'transition mode', "WPA2/WPA3 transition network"):
        ok(sta.status()['akm'] == '8' and ap.sae_ok == 1, "SAE is preferred over PSK when the AP offers both")
    sta.close()

def t_unsupported():
    sta, air, a, b = setup(dict(ssid='Legacy', bssid='02:aa:00:00:00:04', channel=11, security='wpa1', passphrase='x'),
                           dict(ssid='Office', bssid='02:aa:00:00:00:05', channel=1, security='enterprise'))
    sta.connect('Legacy', 'some password')
    sta.until(lambda: int(sta.status()['err']) == 9, 6000)
    ok(int(sta.status()['err']) == 9 and a.assoc_reqs == 0, "WPA1/TKIP network: refused as unsupported, nothing sent")
    sta.connect('Office', 'some password')
    sta.until(lambda: int(sta.status()['err']) == 9, 6000)
    ok(int(sta.status()['err']) == 9 and b.assoc_reqs == 0, "WPA2-Enterprise network: refused as unsupported")
    sta.connect('Nowhere', 'some password')
    sta.until(lambda: int(sta.status()['err']) == 1, 12000)
    ok(int(sta.status()['err']) == 1, "a network that is not there: \"network not found\"")
    sta.close()

def t_hidden():
    sta, air, ap = setup(dict(ssid='Hidden', bssid='02:aa:00:00:00:08', channel=1, security='wpa2', passphrase='hidden network', hidden=True))
    connect_ok(sta, ap, 'Hidden', 'hidden network', "hidden SSID: found with a directed probe request")
    sta.close()

def t_roam():
    sta, air, a, b = setup(dict(ssid='Campus', bssid='02:aa:00:00:01:01', channel=1, rssi=-50, security='wpa2', passphrase='roaming test'),
                           dict(ssid='Campus', bssid='02:aa:00:00:01:02', channel=11, rssi=-85, security='wpa2', passphrase='roaming test'))
    if not connect_ok(sta, a, 'Campus', 'roaming test', "two access points, one network: joins the stronger one"): return sta.close()
    ok(sta.status()['bssid'] == '02:aa:00:00:01:01' and a.handshakes == 1 and b.handshakes == 0, "associated with the nearer AP")
    a.rssi, b.rssi = -86, -52                       # walk over to the other one
    ok(sta.until(lambda: b.handshakes == 1, 30000), "weak signal: background scan, then reassociation with the better AP")
    sta.wait_state(CONNECTED, 3000)
    st = sta.status()
    ok(st['bssid'] == '02:aa:00:00:01:02' and b.reassoc_from == a.bssid and st['ip'] == '10.0.0.50', "reassociation request names the old AP; IP address kept")
    n = b.echo_replies; b.ping_sta()
    ok(sta.until(lambda: b.echo_replies > n, 500) and sta.stats()['roams'] == 1, "traffic flows through the new AP")
    sta.close()

def t_beacon_loss():
    sta, air, ap = setup(dict(ssid='HomeWPA2', bssid='02:aa:00:00:00:02', channel=6, security='wpa2', passphrase='correct horse battery'))
    if not connect_ok(sta, ap, 'HomeWPA2', 'correct horse battery', "connected"): return sta.close()
    ap.up = False
    ok(sta.until(lambda: sta.state() != CONNECTED, 15000) , "the AP disappears: detected (no beacons)")
    sta.run(4000)
    ap.reset_sta(); ap.up = True
    ok(sta.wait_state(CONNECTED, 40000), "the AP comes back: reconnects by itself")
    sta.close()

def t_powersave():
    sta, air, ap = setup(dict(ssid='HomeWPA2', bssid='02:aa:00:00:00:02', channel=6, security='wpa2', passphrase='correct horse battery'))
    if not connect_ok(sta, ap, 'HomeWPA2', 'correct horse battery', "connected"): return sta.close()
    sta.cmd('ps 1')
    if driver != 'fake':
        sta.run(300)
        ok(sta.state() == CONNECTED, "power save handed to the firmware (MAC power command)")
        ping_both(sta, ap, " with power save on")
        return sta.close()
    ok(sta.until(lambda: ap.pm == 1, 1500), "idle: a null frame with the power-management bit announces sleep")
    ap.buffered.append((sta.mac, ap.bssid, 0x0800, ap.ip_packet(1, ap.ip, ap.sta_ip, b'\x08\x00\xf7\xff\x00\x00\x00\x00')))
    n = ap.echo_replies
    ok(sta.until(lambda: ap.echo_replies > n, 600), "the beacon's TIM shows buffered data: the station wakes and gets it")
    sta.run(600)
    r = sta.cmd('ping 10.0.0.1')
    ok(int(r.split()[1]) >= 0, "sending wakes the station first (ping works while dozing)")
    sta.close()

def t_fwcrash():
    sta, air, ap = setup(dict(ssid='HomeWPA2', bssid='02:aa:00:00:00:02', channel=6, security='wpa2', passphrase='correct horse battery'))
    if not connect_ok(sta, ap, 'HomeWPA2', 'correct horse battery', "connected"): return sta.close()
    sta.cmd('sim assert')                           # the firmware stops by itself (SW_ERR interrupt)
    ok(sta.until(lambda: any('firmware error report' in l for l in sta.log), 3000), "firmware assert: error interrupt handled, error tables dumped")
    ok(any('error id 00005678' in l for l in sta.log), "the dump shows the firmware's error id")
    ok(sta.until(lambda: any('the firmware runs again' in l for l in sta.log), 8000), "the driver restarts the firmware")
    ok(sta.wait_state(CONNECTED, 15000) and ap.handshakes == 2, "and the station reconnects")
    sta.until(lambda: sta.status()['ip'] == '10.0.0.50', 6000)
    ping_both(sta, ap, " after the firmware restart")
    sta.cmd('scan'); sta.run(200)
    sta.cmd('sim crash')                            # the next host command is answered with an assert
    sta.cmd('disconnect'); sta.run(300)
    ok(sta.until(lambda: sum('the firmware runs again' in l for l in sta.log) >= 2, 8000), "a command answered by an assert: reported, firmware restarted")
    connect_ok(sta, ap, 'HomeWPA2', 'correct horse battery', "connects again afterwards")
    sta.expected_sim_errors = 0
    sta.close()

def t_regulatory():
    """the stack's own scanning: where it sends probe requests and where it only listens (world-safe rules)"""
    sta, air, a, b, c = setup(dict(ssid='Two', bssid='02:aa:00:00:00:01', channel=1), dict(ssid='Five', bssid='02:aa:00:00:00:05', channel=36),
                              dict(ssid='Radar', bssid='02:aa:00:00:00:52', channel=52))
    def scan():
        n = len(sta.events); seq = int(sta.status()['scanseq'])
        sta.cmd('scan')
        sta.until(lambda: int(sta.status()['scanseq']) > seq, 5000)
        chan, visited, probed = 0, [], set()
        for e in sta.events[n:]:
            if e.startswith('chan '): chan = int(e.split()[1]); visited.append(chan)
            elif e == 'probe': probed.add(chan)
        return visited, probed
    # the fake radio hears every channel until it is tuned for the first time: tune it (a scan), then let what it
    # heard get old (a hint lasts a minute)
    scan()
    b.up = c.up = False
    sta.run(61000)
    b.up = c.up = True
    v1, p1 = scan()
    ok(v1 == [1, 6, 11, 13, 36, 52, 100, 149], f"the device's channel 14 is never used; the others are visited ({v1})")
    ok(p1 == {1, 6, 11}, f"first scan: probe requests only on 2.4 GHz channels 1-11; 13 and all of 5 GHz are listened on ({sorted(p1)})")
    names = {bytes.fromhex(x.split(',')[0]).decode() for x in sta.cmd('list').split()[1:]}
    ok(names == {'Two', 'Five', 'Radar'}, f"the networks on listen-only channels are found by their beacons ({sorted(names)})")
    v2, p2 = scan()
    ok(p2 == {1, 6, 11, 36}, f"second scan: channel 36 is probed now that an access point was heard there; the radar channel 52 and the silent ones never ({sorted(p2)})")
    sta.close()

def addba(sta, ap, ssn, size=64, tid=0):
    ap.addba_status = None
    ap.send_mgmt(ap.hdr(0xd0, sta.mac) + bytes([3, 0, 5]) + struct.pack('<HHH', 0x0002 | tid << 2 | size << 6, 0, ssn << 4))
    sta.until(lambda: ap.addba_status is not None, 300)
    return ap.addba_status

def t_ampdu():
    """block ack session + reordering buffer (the AP's frames are built in order - packet numbers too - and sent out of order)"""
    sta, air, ap = setup(dict(ssid='HomeWPA2', bssid='02:aa:00:00:00:02', channel=6, security='wpa2-pmf', passphrase='correct horse battery'))
    if not connect_ok(sta, ap, 'HomeWPA2', 'correct horse battery', "connected (WPA2 + PMF)"): return sta.close()
    ping_both(sta, ap)                                # (also: the ARP entries exist, no stray frames later)
    S = 100
    # with PMF an unprotected ADDBA request must be ignored
    ap.addba_status = None
    ap.send(ap.hdr(0xd0, sta.mac) + bytes([3, 0, 5]) + struct.pack('<HHH', 0x0002 | 64 << 6, 0, S << 4)); sta.run(100)
    ok(ap.addba_status is None and sta.stats()['ba_sessions'] == 0, "an unprotected ADDBA request is ignored (PMF)")
    st = addba(sta, ap, S, 256)
    ok(st == 0 and ap.addba_param >> 6 == 64 and (ap.addba_param & 0x3f) == 2, f"ADDBA request accepted: immediate block ack, TID 0, our buffer size 64 (status {st})")
    ok(any(e.startswith(f'ba 0 1 {S} 64') for e in sta.events), "the driver is told to acknowledge aggregates on TID 0")
    def mk(sn, icmp_seq): return ap.ping_sta(seq=icmp_seq, qos=True, sn=sn, hold=True)
    ap.echo_seqs = []
    f0, f1, f2 = mk(S, 1), mk(S + 1, 2), mk(S + 2, 3)
    s0 = sta.stats()
    ap.send(f0); ap.send(f2, 3); ap.send(f1, 6)
    sta.run(60)
    s1 = sta.stats()
    ok(ap.echo_seqs == [1, 2, 3] and s1['replay'] == s0['replay'] and s1['reordered'] == 1, f"frames sent 1,3,2 are delivered 1,2,3; none is taken for a replay ({ap.echo_seqs})")
    ap.send(f1); ap.send(f2); sta.run(30)
    s2 = sta.stats()
    ok(ap.echo_seqs == [1, 2, 3] and s2['ba_dup'] == s1['ba_dup'] + 2, "repeated frames (before the window) are dropped")
    # a hole that never fills: given up after 100 ms
    f4 = mk(S + 4, 5); ap.send(f4); sta.run(60)
    held = ap.echo_seqs == [1, 2, 3] and sta.stats()['ba_stored'] == 1
    sta.run(120)
    ok(held and ap.echo_seqs == [1, 2, 3, 5] and sta.stats()['ba_timeout'] == 1, "a frame behind a hole waits, and is released after 100 ms")
    # the late frame that would have filled the hole
    ap.send(mk(S + 3, 4)); sta.run(30)
    ok(ap.echo_seqs == [1, 2, 3, 5], "the missing frame arriving too late is dropped")
    # replay attack inside the session: an old encrypted frame with a fresh sequence number (the number is not covered by the MIC)
    old = bytearray(f4); old[22:24] = struct.pack('<H', (S + 5) << 4)
    s0 = sta.stats()
    ap.send(bytes(old)); sta.run(30)
    ok(ap.echo_seqs == [1, 2, 3, 5] and sta.stats()['replay'] == s0['replay'] + 1, "an old frame replayed under a new sequence number: caught by the packet number check after reordering")
    # BlockAckReq moves the window: no waiting
    f8 = mk(S + 8, 9); ap.send(f8); sta.run(20)
    bar = struct.pack('<HH', 0x0084, 0) + sta.mac + ap.bssid + struct.pack('<HH', 0x0004, (S + 8) << 4)
    ap.send(bar); sta.run(15)
    ok(ap.echo_seqs == [1, 2, 3, 5, 9] and sta.stats()['ba_timeout'] == 1, "BlockAckReq: the window moves and the waiting frame is delivered at once")
    # a jump far ahead (more than the window) flushes and restarts the window
    ap.send(mk(S + 9, 10)); j1, j2 = mk(S + 299, 11), mk(S + 300, 12); ap.send(j2, 2); ap.send(j1, 4); sta.run(40)
    early = ap.echo_seqs[-1] == 10                    # the two wait: frames between could still come
    sta.run(120)
    ok(early and ap.echo_seqs[-3:] == [10, 11, 12], f"the window follows a jump in the sequence numbers ({ap.echo_seqs})")
    # sequence number wrap-around
    addba(sta, ap, 4094)
    ap.echo_seqs = []
    w = [mk(4094, 20), mk(4095, 21), mk(0, 22), mk(1, 23)]
    ap.send(w[0]); ap.send(w[2], 2); ap.send(w[1], 4); ap.send(w[3], 6); sta.run(40)
    ok(ap.echo_seqs == [20, 21, 22, 23], "reordering across the 4095 -> 0 wrap")
    # A-MSDU inside the session, behind a hole
    icmp = lambda q: (lambda b: b[:2] + struct.pack('>H', __import__('simap').csum(b)) + b[4:])(struct.pack('>BBHHH', 8, 0, 0, 0x77, q) + bytes(24))
    def sub(q):
        m = RFC1042 + b'\x08\x00' + ap.ip_packet(1, ap.ip, ap.sta_ip, icmp(q))
        x = sta.mac + ap.bssid + struct.pack('>H', len(m)) + m
        return x + bytes(-len(x) % 4)
    b = mk(2, 30)
    a = ap.send_eth(sta.mac, ap.bssid, 0, b'', amsdu=sub(31) + sub(32), qos=True, sn=3, hold=True)
    ap.send(a); ap.send(b, 3); sta.run(40)
    ok(ap.echo_seqs[-3:] == [30, 31, 32], "an A-MSDU waiting behind a hole is delivered after it, both subframes")
    # DELBA
    ap.send(mk(6, 40)); sta.run(20)
    ap.send_mgmt(ap.hdr(0xd0, sta.mac) + bytes([3, 2]) + struct.pack('<HH', 0x0800, 1)); sta.run(30)
    ok(ap.echo_seqs[-1] == 40 and any(e.startswith('ba 0 0') for e in sta.events), "DELBA: what waited is delivered, the driver is told, the session ends")
    ping_both(sta, ap, " after the session ended")
    # sessions do not survive the connection
    addba(sta, ap, 500); ap.send(mk(505, 50)); sta.run(20)
    ap.deauth(7); sta.run(30)
    ok(sta.stats()['ba_stored'] == 0, "a deauthentication frees the buffer")
    ok(sta.wait_state(CONNECTED, 8000), "reconnected")
    sta.until(lambda: sta.status()['ip'] == '10.0.0.50', 6000)
    ping_both(sta, ap, " after the reconnect (no stale session)")
    sta.close()

def t_tcp(security, ba):
    """a TCP connection through the link on a bad radio: frames lost, delayed (reordered) and replayed, both ways"""
    pw = None if security == 'open' else 'correct horse battery'
    sta, air, ap = setup(dict(ssid='Net', bssid='02:aa:00:00:00:02', channel=6, security=security, passphrase=pw))
    if not connect_ok(sta, ap, 'Net', pw, f"connected ({security})"): return sta.close()
    if ba: ok(addba(sta, ap, (ap.qos_sn + 1) & 0xfff) == 0, "block ack session on TID 0")
    air.impair = dict(loss=0.02, reorder=0.03, dup=0.04)
    N = int(os.environ.get("TCPN", 100000))
    r = sta.cmd(f'tcp 10.0.0.1 7 {N}', ms=200000)
    air.impair = None
    c = ap.tcp or {}
    ok(r.startswith('tcp ok') and c.get('got') == N and c.get('bad') == 0, f"{N} bytes sent and echoed back intact through TCP ({r}; {air.lost} frames lost, {air.reordered} delayed, {air.replayed} replayed on the air)")
    st = sta.stats()
    if security != 'open':
        ok(st['replay'] + st['ba_dup'] > 0 and ap.replays > 0, f"replayed and overtaken frames were dropped on both sides (station: {st['replay']} by packet number, {st['ba_dup']} by the reordering buffer; AP: {ap.replays})")
        ok(st['decrypt_fail'] == 0 and ap.decrypt_failures == 0 and ap.unprotected_after_keys == 0, "everything was CCMP-encrypted and verified")
    if ba: ok(st['reordered'] > 0, f"the reordering buffer put {st['reordered']} overtaken frames back in order ({st['ba_timeout']} holes timed out)")
    sta.run(300)
    ping_both(sta, ap, " after the transfer")
    sta.close()

tests = [('scan', t_scan), ('open', t_open), ('wpa2', t_wpa2), ('wrongpass', t_wrongpass), ('m3', t_m3_tamper), ('pmf', t_pmf),
         ('sae', lambda: t_sae(False)), ('sae-h2e', lambda: t_sae(True)), ('transition', t_transition), ('unsupported', t_unsupported),
         ('hidden', t_hidden)] + ([] if extra else [('roam', t_roam)]) + [ ('beaconloss', t_beacon_loss), ('powersave', t_powersave)] + [('tcp-open', lambda: t_tcp('open', False)), ('tcp-wpa2', lambda: t_tcp('wpa2', False)), ('tcp-wpa3', lambda: t_tcp('wpa3-h2e', False))] \
         + ([('regulatory', t_regulatory)] if extra else []) + ([('ampdu', t_ampdu), ('tcp-wpa2-ampdu', lambda: t_tcp('wpa2', True))] if AMPDU else []) + ([('fwcrash', t_fwcrash)] if driver != 'fake' else [])
for name, fn in tests:
    if only and only != name: continue
    print(f"== {name} [{driver}{' soft-scan' if extra else ''}]")
    try:
        fn()
        if driver != 'fake' and all_stations:
            st = all_stations[-1]
            ok(getattr(st, 'sim_errors', None) == 0, f"the simulated card saw no protocol violation from the driver ({getattr(st, 'sim_errors', None)})")
            if getattr(st, 'sim_errors', 0): print('\n'.join('      ' + l for l in st.log if 'SIM-ERROR' in l or '[sim]' in l)[:2000])
    except Exception as e:
        fails += 1; print(f"  FAIL {name}: {type(e).__name__}: {e}")
        if '-vv' in sys.argv: raise
print(f"== simtest [{driver}]: {passed} passed, {fails} failed")
sys.exit(1 if fails else 0)
