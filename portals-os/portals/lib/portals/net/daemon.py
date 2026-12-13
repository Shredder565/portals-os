"""portals-netd: the Portals network service (root).

    links      rtnetlink: list, watch carrier, bring up, addresses, routes
    Ethernet   on carrier -> our DHCPv4 client -> address, routes, MTU, DNS
    Wi-Fi      wpa_supplicant (child process) associates; then the same DHCP
    IPv6       kernel SLAAC (accept_ra=2, stable-privacy + temporary
               addresses) and RDNSS servers from router advertisements
    DNS        systemd-resolved over D-Bus when it runs, else /etc/resolv.conf
    radios     rfkill: Wi-Fi on/off, Airplane mode
    API        /run/portals/netd.sock (api.py), used by `portals net`,
               Settings and Quick Settings

While NetworkManager runs, nothing is changed: the daemon only reports.
"""
import hashlib
import ipaddress
import json
import os
import secrets
import signal
import socket
import sys
import threading
import time

from . import api, dhcp, netlink, resolv, rfkill, store
from .config import CONFIG, Config
from .loop import Loop
from .wifi import WifiDevice

LIMITED_AFTER = 30.0   # seconds of carrier without an address -> "limited"


def log(*a):
    print("portals-netd:", *a, file=sys.stderr, flush=True)


def networkmanager_running(proc="/proc"):
    """Is a NetworkManager process running? (no systemd needed)"""
    try:
        pids = [p for p in os.listdir(proc) if p.isdigit()]
    except OSError:
        return False
    for p in pids:
        try:
            with open(os.path.join(proc, p, "comm")) as f:
                if f.read().strip() == "NetworkManager":
                    return True
        except OSError:
            continue
    return False


def sd_notify(text):
    path = os.environ.get("NOTIFY_SOCKET")
    if not path:
        return
    if path.startswith("@"):
        path = "\0" + path[1:]
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM | socket.SOCK_CLOEXEC)
    try:
        s.sendto(text.encode(), path)
    except OSError:
        pass
    finally:
        s.close()


class Link:
    def __init__(self, info):
        self.index = info["index"]
        self.name = info["name"]
        self.mac = info["mac"]
        self.arptype = info["type"]
        self.kind = info.get("kind")
        self.up = info["up"]
        self.carrier = info["carrier"]
        self.mtu = info["mtu"]
        self.type = "other"
        self.managed = False
        self.addrs = {}          # (address, prefixlen) -> parsed address
        self.dhcp = None
        self.transport = None
        self.timer = None
        self.lease = None
        self.lease_key = None
        self.applied_routes = []
        self.rdnss = {}          # address -> expiry (clock)
        self.wifi = None
        self.carrier_since = None


class Daemon:
    def __init__(self, cfg, loop=None):
        self.cfg = cfg
        self.loop = loop or Loop()
        self.store = store.Store(cfg.connections_dir)
        self.links = {}
        self.managing = False
        self.reason = ""
        self.nl = self.events = None
        self.server = None
        self.rf = None
        self.radios = {"wifi_on": False, "wifi_hw": True, "airplane": False}
        self.connectivity = "unknown"
        self._change_timer = None
        self._conn_timer = None
        self._dns_timer = None
        self.hostname = socket.gethostname() if cfg.flag("send_hostname") else None
        self.policy = api.Policy(cfg.list("allow_groups"))
        self._udev_tries = {}

    # ------------------------------------------------------------ start/stop ---
    def start(self):
        cfg = self.cfg
        for d in (cfg.run_dir, cfg.state_dir):
            os.makedirs(d, mode=0o755, exist_ok=True)
        added = store.import_networkmanager(self.store, cfg.nm_connections_dir,
                                            cfg.path("state_dir", "nm-imported"))
        if added:
            log(f"imported {len(added)} Wi-Fi network(s) from NetworkManager")
        self.managing, self.reason = True, ""
        if cfg.flag("networkmanager_check") and networkmanager_running():
            self.managing = False
            self.reason = "NetworkManager is running"
            log("NetworkManager is running: status only (portals net use portals)")
            self.loop.call_later(30, self._recheck_nm)
        self.nl = netlink.Netlink()
        groups = netlink.RTMGRP_LINK | netlink.RTMGRP_IPV4_IFADDR | netlink.RTMGRP_IPV6_IFADDR
        groups |= netlink.RTMGRP_ND_USEROPT
        self.events = netlink.Netlink(groups)
        self.loop.add_reader(self.events, self._on_netlink)
        self._start_rfkill()
        for info in self.nl.links():
            self._link_changed(info)
        for a in self.nl.addresses():
            self._addr_changed(netlink.RTM_NEWADDR, a)
        self.server = api.Server(self.loop, cfg.socket, self._handle, self.policy)
        self._schedule_connectivity(5)
        sd_notify("READY=1\nSTATUS=" + ("managing" if self.managing else self.reason))

    def stop(self):
        for link in list(self.links.values()):
            self._stop_link(link, final=True)
        if self.server:
            self.server.close()
        if self.rf:
            self.loop.remove_reader(self.rf)
            self.rf.close()
        for s in (self.nl, self.events):
            if s:
                s.close()

    def _recheck_nm(self):
        if not self.managing and not networkmanager_running():
            log("NetworkManager stopped: taking over")
            self.managing, self.reason = True, ""
            for info in self.nl.links():
                self.links.pop(info["index"], None)
                self._link_changed(info)
            self.changed()
        elif not self.managing:
            self.loop.call_later(30, self._recheck_nm)

    # ---------------------------------------------------------------- rfkill ---
    def _start_rfkill(self):
        try:
            self.rf = rfkill.Watch(self.cfg.rfkill_dev)
            self.loop.add_reader(self.rf, self._on_rfkill)
        except OSError:
            self.rf = None
        self._read_radios()

    def _on_rfkill(self):
        self.rf.drain()
        self._read_radios()
        self.changed()

    def _read_radios(self):
        self.radios = rfkill.summary(rfkill.read_switches(self.cfg.rfkill_sys))

    # ----------------------------------------------------------------- links ---
    def _classify(self, link):
        sysdir = os.path.join(self.cfg.sys_net, link.name)
        if os.path.isdir(os.path.join(sysdir, "wireless")) or \
                os.path.exists(os.path.join(sysdir, "phy80211")):
            link.type = "wifi"
        elif link.arptype == netlink.ARPHRD_ETHER and not link.kind:
            link.type = "ethernet"
        elif link.arptype == netlink.ARPHRD_ETHER and link.name in self.cfg.list("interfaces"):
            link.type = "ethernet"   # named in the config (e.g. a veth in tests)
        explicit = link.name in self.cfg.list("interfaces")
        physical = os.path.exists(os.path.join(sysdir, "device"))
        ifupdown = os.path.exists(f"/run/network/ifstate.{link.name}")
        link.managed = (self.managing and self.cfg.wants(link.name) and not ifupdown
                        and link.type in ("ethernet", "wifi") and (explicit or physical))

    def _on_netlink(self):
        for kind, payload in self.events.read_events():
            try:
                if kind in (netlink.RTM_NEWLINK, netlink.RTM_DELLINK):
                    info = netlink.parse_link(payload)
                    if kind == netlink.RTM_DELLINK:
                        self._link_gone(info["index"])
                    else:
                        self._link_changed(info)
                elif kind in (netlink.RTM_NEWADDR, netlink.RTM_DELADDR):
                    self._addr_changed(kind, netlink.parse_addr(payload))
                elif kind == netlink.RTM_NEWNDUSEROPT:
                    self._rdnss(*netlink.parse_rdnss(payload))
            except Exception as e:   # noqa: BLE001 - never die on one odd message
                log("netlink message:", e)
        self.changed()

    def _link_changed(self, info):
        link = self.links.get(info["index"])
        if link is not None and link.name != info["name"]:   # renamed (udev)
            self._stop_link(link)
            del self.links[link.index]
            link = None
        if link is None:
            link = Link(info)
            self.links[link.index] = link
            self._classify(link)
            if link.managed:
                if not self._udev_ready(link):
                    link.managed = False   # not yet: udev may still rename it
                    self._retry_later(link.index)
                    return
                self._setup_link(link)
        old_carrier = link.carrier
        link.name, link.mac, link.mtu = info["name"], info["mac"], info["mtu"]
        link.up, link.carrier = info["up"], info["carrier"]
        if not link.managed:
            return
        if link.carrier and not old_carrier or (link.carrier and link.carrier_since is None):
            link.carrier_since = self.loop.clock()
            if link.type == "ethernet":
                self._start_dhcp(link, "wired")
        elif not link.carrier and (old_carrier or link.dhcp):
            link.carrier_since = None
            link.rdnss.clear()   # router-advertised DNS goes with the cable
            self._stop_dhcp(link)

    def _udev_ready(self, link):
        """udev has seen the device (and renamed it) - as NetworkManager and
        networkd wait for. Without udev (containers) there is nothing to wait for."""
        if not os.path.exists(self.cfg.udev_control):
            return True
        if os.path.exists(os.path.join(self.cfg.udev_data, f"n{link.index}")):
            return True
        tries = self._udev_tries.get(link.index, 0)
        return tries >= 20   # 10 s: go ahead anyway

    def _retry_later(self, index):
        self._udev_tries[index] = self._udev_tries.get(index, 0) + 1

        def again():
            link = self.links.pop(index, None)
            if link is None:
                return
            try:
                info = next(i for i in self.nl.links() if i["index"] == index)
            except StopIteration:
                return
            self._link_changed(info)
            self.changed()
        self.loop.call_later(0.5, again)

    def _setup_link(self, link):
        log(f"managing {link.name} ({link.type})")
        if self.cfg.flag("ipv6"):
            self._ipv6_sysctls(link.name)
        if not link.up:
            try:
                self.nl.set_link(link.index, up=True)
            except OSError as e:   # e.g. ERFKILL while the radio is off
                log(f"{link.name}: could not bring up: {e.strerror}")
        if link.type == "wifi":
            link.wifi = WifiDevice(self, link.name)
            link.wifi.link = link
            link.wifi.start()

    def _ipv6_sysctls(self, name):
        base = os.path.join(self.cfg.proc_sys_net, "ipv6", "conf", name)
        values = [("disable_ipv6", "0"), ("accept_ra", "2"), ("use_tempaddr", "2"),
                  ("stable_secret", self._ipv6_secret()), ("addr_gen_mode", "2")]
        for key, val in values:
            try:
                with open(os.path.join(base, key), "w") as f:
                    f.write(val)
            except OSError:
                pass

    def _ipv6_secret(self):
        path = self.cfg.path("state_dir", "ipv6-secret")
        try:
            with open(path) as f:
                return str(ipaddress.IPv6Address(f.read().strip()))
        except (OSError, ValueError):
            pass
        value = str(ipaddress.IPv6Address(secrets.token_bytes(16)))
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write(value + "\n")
        return value

    def _link_gone(self, index):
        link = self.links.pop(index, None)
        if link:
            self._stop_link(link, final=True, gone=True)
            self._update_dns()

    def _stop_link(self, link, final=False, gone=False):
        if link.wifi:
            link.wifi.stop()
            link.wifi = None
        # Wired addresses stay on a daemon restart (the lease is asked for again);
        # Wi-Fi ones go: the association ends with wpa_supplicant.
        self._stop_dhcp(link, keep_address=(final and link.type == "ethernet") or gone,
                        dns=not final)

    def _addr_changed(self, kind, a):
        link = self.links.get(a["index"])
        if not link:
            return
        key = (a["address"], a["prefixlen"])
        if kind == netlink.RTM_NEWADDR:
            link.addrs[key] = a
        else:
            link.addrs.pop(key, None)

    def _rdnss(self, index, servers):
        link = self.links.get(index)
        if not link or not link.managed:
            return
        now = self.loop.clock()
        for addr, lifetime in servers:
            if lifetime == 0:
                link.rdnss.pop(addr, None)
            else:
                link.rdnss[addr] = now + lifetime
        self._update_dns()

    # ------------------------------------------------------------------ dhcp ---
    def _lease_path(self, link):
        return self.cfg.path("state_dir", f"dhcp4-{link.mac.replace(':', '')}-"
                                          f"{link.lease_key}.json")

    def _load_lease(self, link):
        try:
            with open(self._lease_path(link)) as f:
                data = json.load(f)
        except (OSError, ValueError):
            return None
        wall = data.pop("expires_wall", None)
        now = self.loop.clock()
        data["expiry"] = None if wall is None else now + (wall - time.time())
        data["routes"] = [tuple(r) for r in data.get("routes", [])]
        return data

    def _save_lease(self, link, lease):
        data = {k: v for k, v in lease.items() if k not in ("expiry", "t1_at", "t2_at")}
        data["expires_wall"] = (None if lease["expiry"] is None else
                                time.time() + lease["expiry"] - self.loop.clock())
        path = self._lease_path(link)
        tmp = path + ".tmp"
        with open(tmp, "w") as f:
            json.dump(data, f)
        os.replace(tmp, path)

    def _start_dhcp(self, link, key):
        if link.dhcp and link.lease_key == key:
            link.dhcp.renew_now()
            self._dhcp_timer(link)
            return
        self._stop_dhcp(link)
        link.lease_key = key
        try:
            link.transport = dhcp.Transport(link.name)
        except OSError as e:
            log(f"{link.name}: DHCP socket: {e}")
            return
        self.loop.add_reader(link.transport, lambda: self._dhcp_readable(link))
        link.dhcp = dhcp.Client(link.mac, self.loop.clock, link.transport.send,
                                lambda lease, renewed: self._bound(link, lease, renewed),
                                lambda lease: self._lost(link, lease), self.hostname)
        log(f"{link.name}: DHCP started")
        link.dhcp.start(self._load_lease(link))
        self._dhcp_timer(link)

    def _stop_dhcp(self, link, release=False, keep_address=False, dns=True):
        if link.dhcp:
            if release:
                try:
                    link.dhcp.release()
                except OSError:
                    pass
            link.dhcp.stop()
            link.dhcp = None
        if link.timer:
            link.timer.cancel()
            link.timer = None
        if link.transport:
            self.loop.remove_reader(link.transport)
            link.transport.close()
            link.transport = None
        if link.lease and not keep_address:
            self._deconfigure(link, link.lease)
        link.lease = None
        if dns:
            self._update_dns()

    def _dhcp_readable(self, link):
        if not link.transport:
            return
        for msg in link.transport.receive():
            if link.dhcp:
                link.dhcp.on_packet(msg)
        self._dhcp_timer(link)

    def _dhcp_timer(self, link):
        if link.timer:
            link.timer.cancel()
            link.timer = None
        if link.dhcp and link.dhcp.deadline is not None:
            link.timer = self.loop.call_at(link.dhcp.deadline, lambda: self._dhcp_tick(link))

    def _dhcp_tick(self, link):
        link.timer = None
        if link.dhcp:
            try:
                link.dhcp.tick()
            except OSError as e:   # e.g. ENETDOWN while the link flaps
                log(f"{link.name}: DHCP send: {e.strerror}")
                link.dhcp.deadline = self.loop.clock() + 2
        self._dhcp_timer(link)
        self.changed()

    def _bound(self, link, lease, renewed):
        log(f"{link.name}: {'renewed' if renewed else 'got'} {lease['address']}/"
            f"{lease['prefixlen']} from {lease['server']} for {lease['lease_time']}s")
        link.lease = lease
        nl = self.nl
        if lease["expiry"] is None:
            valid = netlink.INFINITY
        else:
            valid = max(int(lease["expiry"] - self.loop.clock()), 1)
        try:
            net = ipaddress.IPv4Network(f"{lease['address']}/{lease['prefixlen']}", strict=False)
            bcast = lease["broadcast"] or str(net.broadcast_address)
            nl.add_address(link.index, lease["address"], lease["prefixlen"], bcast, valid, valid)
            if lease["mtu"] and lease["mtu"] != link.mtu:
                nl.set_link(link.index, mtu=lease["mtu"])
            if not renewed:
                self._apply_routes(link, lease, net)
        except OSError as e:
            log(f"{link.name}: applying the lease failed: {e}")
        self._save_lease(link, lease)
        if not renewed:
            self._update_dns()
            self._schedule_connectivity(1)
        self.changed()

    def _apply_routes(self, link, lease, net):
        metric = self.cfg.int("route_metric_wifi" if link.type == "wifi"
                              else "route_metric_ethernet")
        routes = list(lease["routes"])
        if not routes and lease["routers"]:
            routes = [("0.0.0.0", 0, lease["routers"][0])]
        link.applied_routes = []
        for dst, plen, gw in routes:
            gw = None if gw == "0.0.0.0" else gw
            try:
                if gw and ipaddress.IPv4Address(gw) not in net:
                    self.nl.add_route(link.index, gw, 32, None, metric)  # gateway on-link
                    link.applied_routes.append((gw, 32, None, metric))
                self.nl.add_route(link.index, dst, plen, gw, metric, lease["address"])
                link.applied_routes.append((dst, plen, gw, metric))
            except OSError as e:
                log(f"{link.name}: route {dst}/{plen} via {gw}: {e.strerror}")

    def _lost(self, link, lease):
        log(f"{link.name}: lease {lease['address']} lost")
        self._deconfigure(link, lease)
        link.lease = None
        try:
            os.unlink(self._lease_path(link))
        except OSError:
            pass
        self._update_dns()
        self.changed()

    def _deconfigure(self, link, lease):
        for dst, plen, gw, metric in reversed(link.applied_routes):
            try:
                self.nl.del_route(link.index, dst, plen, gw, metric)
            except OSError:
                pass
        link.applied_routes = []
        try:
            self.nl.del_address(link.index, lease["address"], lease["prefixlen"])
        except OSError:
            pass

    # ------------------------------------------------------------ wifi hooks ---
    def wifi_connected(self, dev):
        link = getattr(dev, "link", None)
        if link and link.managed and dev.ssid:
            key = hashlib.sha1(dev.ssid.encode()).hexdigest()[:10]
            link.carrier_since = link.carrier_since or self.loop.clock()
            self._start_dhcp(link, key)

    def wifi_disconnected(self, dev, user=False):
        link = getattr(dev, "link", None)
        if link:
            self._stop_dhcp(link, release=user)
        self.changed()

    # ------------------------------------------------------------------- dns ---
    def _link_dns(self, link):
        if not link.carrier:
            return [], []        # no cable / no Wi-Fi: no DNS from this link
        now = self.loop.clock()
        for a in [a for a, exp in link.rdnss.items() if exp <= now]:
            del link.rdnss[a]
        servers = list(link.lease["dns"]) if link.lease else []
        servers += sorted(link.rdnss)
        domains = [link.lease["domain"]] if link.lease and link.lease["domain"] else []
        return servers, domains

    def _update_dns(self):
        if not self.managing:
            return
        managed = sorted((ln for ln in self.links.values() if ln.managed),
                         key=lambda ln: (ln.type != "ethernet", ln.index))
        if resolv.resolved_running(self.cfg.resolved_socket):
            for ln in managed:
                resolv.resolved_set(ln.index, *self._link_dns(ln))
        else:
            servers, domains = [], []
            for ln in managed:
                s, d = self._link_dns(ln)
                servers += s
                domains += d
            try:
                resolv.write(self.cfg.resolv_conf, servers, domains)
            except OSError as e:
                log("resolv.conf:", e)
        exps = [e for ln in managed for e in ln.rdnss.values()]
        if self._dns_timer:
            self._dns_timer.cancel()
            self._dns_timer = None
        if exps:
            self._dns_timer = self.loop.call_at(min(exps) + 0.5, self._update_dns)

    # ---------------------------------------------------------- connectivity ---
    def _schedule_connectivity(self, delay):
        if not self.cfg.connectivity_url:
            return
        if self._conn_timer:
            self._conn_timer.cancel()
        self._conn_timer = self.loop.call_later(delay, self._check_connectivity)

    def _check_connectivity(self):
        url, expect = self.cfg.connectivity_url, self.cfg.connectivity_expect

        def work():
            result = check_connectivity(url, expect)

            def done():
                if result != self.connectivity:
                    self.connectivity = result
                    self.changed()
            self.loop.call_soon_threadsafe(done)
        threading.Thread(target=work, daemon=True).start()
        self._schedule_connectivity(max(self.cfg.int("connectivity_interval"), 30))

    # ---------------------------------------------------------------- status ---
    def link_state(self, link):
        if not link.managed:
            return "unmanaged"
        has_v6 = any(a["family"] == socket.AF_INET6 and a["scope"] == 0
                     for a in link.addrs.values())
        online = bool(link.lease) or has_v6
        if link.type == "wifi":
            w = link.wifi
            if not self.radios["wifi_on"] or not w or w.wpa_state in ("UNAVAILABLE",
                                                                       "INTERFACE_DISABLED"):
                return "unavailable"
            if w.wpa_state == "COMPLETED":
                return "connected" if online else self._getting_address(link)
            if w.pending or w.wpa_state in ("AUTHENTICATING", "ASSOCIATING", "ASSOCIATED",
                                            "4WAY_HANDSHAKE", "GROUP_HANDSHAKE"):
                return "connecting"
            return "disconnected"
        if not link.carrier:
            return "unavailable"
        return "connected" if online else self._getting_address(link)

    def _getting_address(self, link):
        since = link.carrier_since
        if since is not None and self.loop.clock() - since > LIMITED_AFTER:
            return "limited"
        return "connecting"

    def link_status(self, link):
        v4 = [f"{a['address']}/{a['prefixlen']}" for a in link.addrs.values()
              if a["family"] == socket.AF_INET]
        v6 = [f"{a['address']}/{a['prefixlen']}" for a in link.addrs.values()
              if a["family"] == socket.AF_INET6]
        st = {"name": link.name, "index": link.index, "type": link.type, "mac": link.mac,
              "managed": link.managed, "up": link.up, "carrier": link.carrier,
              "mtu": link.mtu, "state": self.link_state(link), "ipv4": sorted(v4),
              "ipv6": sorted(v6, key=lambda a: a.startswith("fe80")),
              "gateway": "", "dns": [], "domain": ""}
        if link.lease:
            ls = link.lease
            st["gateway"] = ls["routers"][0] if ls["routers"] else ""
            st["dhcp"] = {"state": link.dhcp.state if link.dhcp else "", "server": ls["server"],
                          "expires_in": None if ls["expiry"] is None else
                          max(0, int(ls["expiry"] - self.loop.clock()))}
        elif link.dhcp:
            st["dhcp"] = {"state": link.dhcp.state}
        if link.managed:
            st["dns"], doms = self._link_dns(link)
            st["domain"] = doms[0] if doms else ""
        if link.wifi:
            st["wifi"] = link.wifi.status()
        return st

    def status(self):
        links = [self.link_status(ln) for ln in sorted(self.links.values(),
                                                         key=lambda ln: ln.index)
                 if ln.type in ("ethernet", "wifi") or ln.managed]
        states = [ln["state"] for ln in links if ln["managed"]]
        overall = ("connected" if "connected" in states else "limited" if "limited" in states
                   else "connecting" if "connecting" in states else "disconnected")
        dns = []
        for ln in links:
            dns += [d for d in ln["dns"] if d not in dns]
        return {"version": 1, "managing": self.managing, "reason": self.reason,
                "state": overall, "connectivity": self.connectivity,
                "wifi_on": self.radios["wifi_on"], "wifi_hw": self.radios["wifi_hw"],
                "airplane": self.radios["airplane"], "links": links, "dns": dns}

    def changed(self):
        """Tell watchers (debounced)."""
        if self._change_timer is None and self.server:
            self._change_timer = self.loop.call_later(0.2, self._send_changes)

    def _send_changes(self):
        self._change_timer = None
        if any(c.watching for c in self.server.clients.values()):
            self.server.broadcast(dict(self.status(), event="status"))

    # ------------------------------------------------------------------- api ---
    def _wifi_dev(self, iface=None):
        for ln in sorted(self.links.values(), key=lambda ln: ln.index):
            if ln.wifi and (iface in (None, "", ln.name)):
                return ln.wifi
        return None

    def _handle(self, client, req, reply):
        cmd = req["cmd"]
        if cmd in ("status", "watch"):
            reply(dict(self.status(), ok=True))
            return
        if cmd == "ping":
            reply({"ok": True})
            return
        if cmd == "saved":
            reply({"ok": True, "saved": [{k: c[k] for k in ("ssid", "security", "priority",
                                                          "autoconnect", "hidden")}
                                         for c in self.store.all()]})
            return
        if cmd == "wifi.list":
            dev = self._wifi_dev(req.get("iface"))
            if not dev:
                reply({"ok": True, "networks": []})
                return
            dev.scan(lambda nets: reply({"ok": True, "networks": nets}),
                     force=bool(req.get("rescan")))
            return
        if cmd == "wifi.radio":
            return self._rfkill(reply, rfkill.set_block, rfkill.TYPE_WLAN, not req.get("on"))
        if cmd == "airplane":
            return self._rfkill(reply, rfkill.set_airplane, bool(req.get("on")))
        if cmd == "wifi.forget":
            ssid = req.get("ssid")
            if not isinstance(ssid, str) or not ssid:
                reply({"ok": False, "error": "no network name", "code": "bad_request"})
                return
            dev = self._wifi_dev()
            found = dev.forget(ssid) if dev else self.store.forget(ssid)
            reply({"ok": bool(found), **({} if found else {"error": f"“{ssid}” isn't saved.",
                                                           "code": "not_found"})})
            self.changed()
            return
        if not self.managing:
            reply({"ok": False, "code": "not_managing",
                   "error": "NetworkManager manages the network on this computer "
                            "(switch with: sudo portals net use portals)."})
            return
        if cmd == "wifi.connect":
            ssid, pw = req.get("ssid"), req.get("password")
            if not isinstance(ssid, str) or not ssid or len(ssid.encode()) > 32 or \
                    (pw is not None and not isinstance(pw, str)):
                reply({"ok": False, "error": "bad network name or password",
                       "code": "bad_request"})
                return
            dev = self._wifi_dev(req.get("iface"))
            if not dev:
                reply({"ok": False, "error": "There is no Wi-Fi adapter.", "code": "no_wifi"})
                return
            if not self.radios["wifi_on"]:
                reply({"ok": False, "error": "Wi-Fi is turned off.", "code": "radio_off"})
                return
            dev.connect(ssid, pw, bool(req.get("hidden")), reply)
            return
        if cmd == "wifi.disconnect":
            dev = self._wifi_dev(req.get("iface"))
            if dev:
                dev.disconnect()
            reply({"ok": True})
            self.changed()
            return
        if cmd == "link.dhcp-renew":
            for ln in self.links.values():
                if ln.dhcp and req.get("iface") in (None, ln.name):
                    ln.dhcp.renew_now()
                    self._dhcp_timer(ln)
            reply({"ok": True})

    def _rfkill(self, reply, fn, *args):
        try:
            fn(self.cfg.rfkill_dev, *args)
        except OSError as e:
            reply({"ok": False, "error": f"Couldn't change the radio: {e.strerror}",
                   "code": "rfkill"})
            return
        self._read_radios()
        reply({"ok": True})
        self.changed()


def check_connectivity(url, expect="", timeout=10):
    """'full' | 'portal' (something answered in the way) | 'none'."""
    import http.client
    import urllib.parse
    u = urllib.parse.urlsplit(url)
    cls = http.client.HTTPSConnection if u.scheme == "https" else http.client.HTTPConnection
    try:
        c = cls(u.hostname, u.port, timeout=timeout)
        c.request("GET", (u.path or "/") + (f"?{u.query}" if u.query else ""),
                  headers={"User-Agent": "portals-netd", "Cache-Control": "no-cache"})
        r = c.getresponse()
        body = r.read(4096).decode("utf-8", "replace")
        c.close()
    except (OSError, http.client.HTTPException):
        return "none"
    if expect:
        return "full" if r.status == 200 and expect in body else "portal"
    return "full" if r.status == 204 else "portal"


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    path = CONFIG
    if argv[:1] == ["--config"] and len(argv) == 2:
        path = argv[1]
    elif argv:
        print("usage: portals-netd [--config FILE]", file=sys.stderr)
        return 2
    if os.geteuid() != 0:
        print("portals-netd: must run as root", file=sys.stderr)
        return 1
    d = Daemon(Config.load(path))
    signal.signal(signal.SIGTERM, lambda *_: d.loop.stop())
    signal.signal(signal.SIGINT, lambda *_: d.loop.stop())
    signal.signal(signal.SIGPIPE, signal.SIG_IGN)
    try:
        d.start()
    except OSError as e:
        log("could not start:", e)
        return 1
    try:
        d.loop.run()
    finally:
        sd_notify("STOPPING=1")
        d.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
