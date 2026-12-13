#!/usr/bin/python3
"""Integration test body: runs INSIDE a fresh network namespace (started by
test_integration.py as `unshare -n` or `unshare -rn`; in CI with sudo).

  this netns ("client"):  cl0 <- portals-netd (the real daemon, as a process)
  child netns ("server"): sv0  10.77.0.1/24, the test DHCP server

Steps: address + route + DNS applied, renewal at T1 (unicast REQUEST with
ciaddr), cable pulled (address removed), cable back (INIT-REBOOT asks for
the same address), daemon RSS while idle, clean stop.
Prints one JSON object with the findings; exit status 0 when all passed.
"""
import json
import os
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(TOP, "lib"))
sys.path.insert(0, HERE)

from portals.net import api, netlink  # noqa: E402

LEASE = 8   # seconds: T1 = 4, T2 = 7
results = {"checks": {}}


def check(name, ok, detail=""):
    results["checks"][name] = {"ok": bool(ok), "detail": detail}
    print(("PASS " if ok else "FAIL ") + name + (f": {detail}" if detail else ""),
          file=sys.stderr, flush=True)
    return ok


def wait_for(fn, timeout, step=0.1):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return fn()


def server_child(rd, wr, logpath):
    """Runs in the forked child: own netns, DHCP server on sv0."""
    os.unshare(os.CLONE_NEWNET)
    os.write(wr, b"r")
    os.read(rd, 1)   # parent moved sv0 here
    nl = netlink.Netlink()
    nl.set_link(socket.if_nametoindex("lo"), up=True)
    idx = socket.if_nametoindex("sv0")
    nl.set_link(idx, up=True)
    nl.add_address(idx, "10.77.0.1", 24, "10.77.0.255")
    state = {"stop": False}
    signal.signal(signal.SIGTERM, lambda *_: state.update(stop=True))
    signal.signal(signal.SIGUSR1, lambda *_: nl.set_link(idx, up=False))   # cable out
    signal.signal(signal.SIGUSR2, lambda *_: nl.set_link(idx, up=True))    # cable in
    threading.Thread(target=send_ras, args=(idx, state), daemon=True).start()
    from dhcp_server import DhcpServer
    srv = DhcpServer("sv0", "10.77.0.1", "10.77.0.50", LEASE, mtu=1400)
    with open(logpath, "a") as log:
        srv.serve(log, stop=lambda: state["stop"])
    os._exit(0)


def router_advertisement():
    """RA: prefix 2001:db8:77::/64 (autonomous) and RDNSS 2001:db8:77::53."""
    ra = struct.pack("!BBHBBHII", 134, 0, 0, 64, 0, 1800, 0, 0)
    ra += struct.pack("!BBBBIII", 3, 4, 64, 0xC0, 86400, 14400, 0)
    ra += socket.inet_pton(socket.AF_INET6, "2001:db8:77::")
    ra += struct.pack("!BBHI", 25, 3, 0, 600) + socket.inet_pton(socket.AF_INET6,
                                                                   "2001:db8:77::53")
    return ra


def send_ras(idx, state):
    """Every second (from the server's link-local address, once it exists)."""
    try:
        s = socket.socket(socket.AF_INET6, socket.SOCK_RAW, socket.IPPROTO_ICMPV6)
        s.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_MULTICAST_HOPS, 255)
        s.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_MULTICAST_IF, idx)
    except OSError:
        return
    while not state["stop"]:
        try:
            s.sendto(router_advertisement(), ("ff02::1", 0, 0, idx))
        except OSError:
            pass
        time.sleep(1)


def server_log(path):
    try:
        with open(path) as f:
            return [json.loads(x) for x in f if x.strip()]
    except OSError:
        return []


def main():
    tmp = tempfile.mkdtemp(prefix="netd-it-")
    logpath = os.path.join(tmp, "server.log")
    nl = netlink.Netlink()
    nl.set_link(socket.if_nametoindex("lo"), up=True)
    nl.add_veth("cl0", "sv0")
    r1, w1 = os.pipe()
    r2, w2 = os.pipe()
    pid = os.fork()
    if pid == 0:
        try:
            server_child(r2, w1, logpath)
        finally:
            os._exit(1)
    os.read(r1, 1)
    nl.move_to_netns(socket.if_nametoindex("sv0"), pid)
    os.write(w2, b"m")
    cl0 = socket.if_nametoindex("cl0")

    run = {"n": 0, "daemon": None}

    def start_daemon(extra=""):
        run["n"] += 1
        cfg = os.path.join(tmp, f"netd{run['n']}.conf")
        with open(cfg, "w") as f:
            f.write(f"""[netd]
interfaces = cl0
networkmanager_check = no
socket = {tmp}/netd.sock
run_dir = {tmp}/run
state_dir = {tmp}/state
connections_dir = {tmp}/connections
resolv_conf = {tmp}/resolv.conf
nm_connections_dir = {tmp}/nm
rfkill_dev = {tmp}/no-rfkill
rfkill_sys = {tmp}/no-rfkill-sys
resolved_socket = {tmp}/no-resolved
udev_control = {tmp}/no-udev
""" + extra)
        run["daemon"] = subprocess.Popen(
            [sys.executable, os.path.join(TOP, "share", "net", "portals-netd"), "--config", cfg],
            stderr=open(os.path.join(tmp, f"netd{run['n']}.log"), "w"))
        return run["daemon"]

    def stop_daemon(label):
        d, run["daemon"] = run["daemon"], None
        d.send_signal(signal.SIGTERM)
        try:
            rc = d.wait(10)
        except subprocess.TimeoutExpired:
            d.kill()
            rc = d.wait()
        check(f"{label}: daemon stopped cleanly on SIGTERM", rc == 0, rc)
        check(f"{label}: socket removed", not os.path.exists(sock))
        with open(os.path.join(tmp, f"netd{run['n']}.log")) as f:
            results.setdefault("daemon_log", []).extend(f.read().splitlines()[-15:])

    def rss_kb(d):
        with open(f"/proc/{d.pid}/status") as f:
            return next(int(x.split()[1]) for x in f if x.startswith("VmRSS"))

    sock = f"{tmp}/netd.sock"

    def call(req, timeout=40):
        return api.call(req, path=sock, timeout=timeout)

    def status():
        try:
            return call({"cmd": "status"}, 2)
        except OSError:
            return None

    def cl0_status():
        st = status()
        return next((ln for ln in st["links"] if ln["name"] == "cl0"), None) if st else None

    def v4():
        return [a for a in nl.addresses(socket.AF_INET) if a["index"] == cl0]

    def default_route():
        return [r for r in nl.routes() if r["oif"] == cl0 and r["dst"] == "default"]

    def phase_ethernet():
        daemon = start_daemon()
        t0 = time.monotonic()
        ok = wait_for(lambda: (cl0_status() or {}).get("state") == "connected", 30)
        results["bound_after_s"] = round(time.monotonic() - t0, 2)
        check("bound", ok, f"{results['bound_after_s']}s")
        addrs = v4()
        check("address applied", any(a["address"] == "10.77.0.50" and a["prefixlen"] == 24
                                     for a in addrs), addrs)
        check("address lifetime = lease", any(0 < a.get("valid", 0) <= LEASE for a in addrs),
              [a.get("valid") for a in addrs])
        rts = default_route()
        check("default route via server, metric 100, proto dhcp",
              any(r["gateway"] == "10.77.0.1" and r["metric"] == 100 and
                  r["protocol"] == netlink.RTPROT_DHCP for r in rts), rts)
        mtu = next(ln["mtu"] for ln in nl.links() if ln["index"] == cl0)
        check("MTU from option 26", mtu == 1400, mtu)
        with open(f"{tmp}/resolv.conf") as f:
            rc = f.read()
        check("resolv.conf written", "nameserver 10.77.0.53" in rc and "search test.lan" in rc,
              rc)
        leases = os.listdir(f"{tmp}/state")
        check("lease file saved", any(n.startswith("dhcp4-") for n in leases), leases)
        log = server_log(logpath)
        first = [e for e in log if e["type"] == 3]
        check("REQUEST carried client id, hostname and parameter list",
              first and first[0]["client_id"].startswith("01") and
              {1, 3, 6, 15, 51, 54, 58, 59} <= set(first[0]["params"]), first[:1])

        # Renewal at T1: unicast REQUEST, ciaddr set, no server id / requested ip
        def renewed():
            return [e for e in server_log(logpath)
                    if e["type"] == 3 and e["ciaddr"] == "10.77.0.50" and e.get("answer") == 5]
        ok = wait_for(renewed, LEASE + 4)
        ren = renewed()
        check("renewed at T1 (unicast, ciaddr)", ok and ren[0]["src"] == "10.77.0.50" and
              not ren[0]["server_id"] and not ren[0]["requested"], ren[:1])
        time.sleep(0.5)
        st = cl0_status()
        check("still bound after renewal, lease refreshed",
              st["state"] == "connected" and st["dhcp"]["expires_in"] > LEASE / 2, st["dhcp"])
        time.sleep(LEASE + 1)   # beyond the first lease's end: renewals kept it
        check("address kept past the first lease's expiry",
              any(a["address"] == "10.77.0.50" for a in v4()))

        # IPv6: SLAAC address from the RA (kernel, accept_ra=2) and RDNSS (ours)
        if os.path.isdir("/proc/sys/net/ipv6"):
            def v6():
                return [a["address"] for a in nl.addresses(socket.AF_INET6)
                        if a["index"] == cl0 and a["address"].startswith("2001:db8:77:")]
            ok = wait_for(v6, 10)
            check("IPv6 SLAAC address from RA", ok, v6())
            ok = wait_for(lambda: "2001:db8:77::53" in ((cl0_status() or {}).get("dns") or []), 5)
            check("RDNSS server from RA in status", ok, (cl0_status() or {}).get("dns"))
            with open(f"{tmp}/resolv.conf") as f:
                rc = f.read()
            check("resolv.conf has IPv4 and RDNSS servers",
                  "nameserver 10.77.0.53" in rc and "nameserver 2001:db8:77::53" in rc, rc)
            results["ipv6"] = v6()
        else:
            results["ipv6"] = "skipped: this kernel has no IPv6"
            print("SKIP IPv6 checks: this kernel has no IPv6", file=sys.stderr)

        # Cable out
        os.kill(pid, signal.SIGUSR1)
        ok = wait_for(lambda: not v4(), 5)
        check("carrier lost -> address removed", ok, v4())
        check("status says unavailable", (cl0_status() or {}).get("state") == "unavailable",
              (cl0_status() or {}).get("state"))
        with open(f"{tmp}/resolv.conf") as f:
            check("DNS removed", "nameserver" not in f.read())
        n_before = len(server_log(logpath))
        # Cable in: INIT-REBOOT (REQUEST with requested ip, no server id), same address
        os.kill(pid, signal.SIGUSR2)
        ok = wait_for(lambda: (cl0_status() or {}).get("state") == "connected", 20)
        new = server_log(logpath)[n_before:]
        check("carrier back -> same address again (INIT-REBOOT)",
              ok and new and new[0]["type"] == 3 and new[0]["requested"] == "10.77.0.50"
              and not new[0]["server_id"], new[:2])

        # Idle RSS
        time.sleep(1)
        with open(f"/proc/{daemon.pid}/status") as f:
            rss = next(int(x.split()[1]) for x in f if x.startswith("VmRSS"))
        results["daemon_rss_kb"] = rss
        check("idle RSS < 30 MB", rss < 30 * 1024, f"{rss} kB")
        with open(f"/proc/{daemon.pid}/stat") as f:
            fields = f.read().rsplit(")", 1)[1].split()
        ticks = int(fields[11]) + int(fields[12])
        time.sleep(3)
        with open(f"/proc/{daemon.pid}/stat") as f:
            fields = f.read().rsplit(")", 1)[1].split()
        results["idle_cpu_ticks_3s"] = int(fields[11]) + int(fields[12]) - ticks
        stop_daemon("ethernet")

    def saved_files():
        try:
            return os.listdir(f"{tmp}/connections")
        except FileNotFoundError:
            return []

    def phase_wifi():
        """cl0 pretends to be Wi-Fi (fake sysfs + fake wpa_supplicant)."""
        for a in v4():
            nl.del_address(cl0, a["address"], a["prefixlen"])
        os.makedirs(f"{tmp}/sys/cl0/wireless")
        os.makedirs(f"{tmp}/sys/cl0/device")
        os.makedirs(f"{tmp}/rfkill/rfkill0")
        for k, v in (("type", "wlan"), ("soft", "0"), ("hard", "0"), ("name", "phy0")):
            with open(f"{tmp}/rfkill/rfkill0/{k}", "w") as f:
                f.write(v + "\n")
        extra = (f"sys_net = {tmp}/sys\nrfkill_sys = {tmp}/rfkill\n"
                 f"wpa_supplicant = {HERE}/fake_wpa_supplicant\n")
        start_daemon(extra)
        ok = wait_for(lambda: (cl0_status() or {}).get("wifi", {}).get("wpa_state")
                      == "DISCONNECTED", 10)
        st = cl0_status() or {}
        check("wifi: link seen as Wi-Fi, wpa_supplicant attached", ok and st["type"] == "wifi",
              st.get("wifi"))
        nets = call({"cmd": "wifi.list", "rescan": True})
        check("wifi: scan list", nets["ok"] and "Home" in [n["ssid"] for n in nets["networks"]],
              [n["ssid"] for n in nets.get("networks", [])])
        r = call({"cmd": "wifi.connect", "ssid": "Home", "password": "wrongpass"})
        check("wifi: wrong password reported, nothing saved",
              r.get("code") == "wrong_password" and not saved_files(), r)
        n_log = len(server_log(logpath))
        r = call({"cmd": "wifi.connect", "ssid": "Home", "password": "rightpass"})
        check("wifi: connect with the right password", r.get("ok"), r)
        # with IPv6 the link can count as connected (SLAAC) before DHCPv4 is done
        ok = wait_for(lambda: (cl0_status() or {}).get("state") == "connected"
                      and "10.77.0.50/24" in (cl0_status() or {}).get("ipv4", []), 20)
        st = cl0_status() or {}
        check("wifi: connected -> DHCP address", ok and "10.77.0.50/24" in st.get("ipv4", [])
              and st["wifi"]["ssid"] == "Home", st)
        check("wifi: fresh DHCP (DISCOVER) for a new network",
              any(e["type"] == 1 for e in server_log(logpath)[n_log:]))
        files = saved_files()
        mode = stat.S_IMODE(os.stat(f"{tmp}/connections/{files[0]}").st_mode) if files else 0
        check("wifi: network saved root-only (600)", len(files) == 1 and mode == 0o600,
              (files, oct(mode)))
        results["daemon_rss_kb_wifi"] = rss_kb(run["daemon"])
        n_log = len(server_log(logpath))
        call({"cmd": "wifi.disconnect"})
        ok = wait_for(lambda: not v4(), 5)
        rel = [e for e in server_log(logpath)[n_log:] if e["type"] == 7]
        check("wifi: disconnect releases the lease (DHCPRELEASE) and the address",
              ok and rel and rel[0]["ciaddr"] == "10.77.0.50", rel)
        stop_daemon("wifi")
        start_daemon(extra)
        ok = wait_for(lambda: (cl0_status() or {}).get("state") == "connected", 20)
        check("wifi: saved network joined automatically after a restart", ok,
              (cl0_status() or {}).get("wifi"))
        stop_daemon("wifi restart")
        check("wifi: fake wpa_supplicant stopped with the daemon",
              not os.path.exists(f"{tmp}/run/wpa/cl0"))

    try:
        phase_ethernet()
        phase_wifi()
    finally:
        if run["daemon"]:
            stop_daemon("cleanup")
        os.kill(pid, signal.SIGTERM)
        os.waitpid(pid, 0)
    results["ok"] = all(c["ok"] for c in results["checks"].values())
    print(json.dumps(results))
    return 0 if results["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
