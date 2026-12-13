"""`portals net`: the network from the command line (talks to portals-netd).

  portals net status [--json]              connection state, addresses, DNS
        [--wait-change SECONDS --known DIGEST]   (wait for a change; for Quick Settings)
  portals net wifi list [--rescan] [--json]
  portals net wifi connect SSID [--password-stdin | --ask-password] [--hidden] [--iface IF]
                                           (--ask-password: a password window when needed)
  portals net wifi disconnect | forget SSID | on | off | saved
  portals net airplane on|off
  portals net ip                           addresses and routes (from the kernel)
  portals net use portals|networkmanager [--dry-run]
                                           which service manages the network
  portals net daemon [--config FILE]       the service itself (root)
"""
import getpass
import hashlib
import json
import os
import socket
import subprocess
import sys

from . import api

EXIT_NO_DAEMON = 3


def _socket():
    return os.environ.get("PORTALS_NETD_SOCKET") or None


def request(req, timeout=60.0):
    return api.call(req, path=_socket(), timeout=timeout)


def digest(status):
    """Stable hash of a status, without the parts that tick by themselves."""
    def clean(o):
        if isinstance(o, dict):
            return {k: clean(v) for k, v in o.items()
                    if k not in ("expires_in", "digest", "event", "id", "ok")}
        if isinstance(o, list):
            return [clean(v) for v in o]
        return o
    return hashlib.sha1(json.dumps(clean(status), sort_keys=True).encode()).hexdigest()[:16]


def bars(signal):
    n = 4 if signal >= 75 else 3 if signal >= 50 else 2 if signal >= 25 else 1
    return ("▂▄▆█"[:n]).ljust(4)


# ------------------------------------------------------------------ status ---

def format_status(st):
    who = "portals-netd" if st.get("managing") else f"status only: {st.get('reason')}"
    lines = [f"State: {st['state']} ({who})",
             f"Wi-Fi: {'on' if st['wifi_on'] else 'off'}    "
             f"Airplane mode: {'on' if st['airplane'] else 'off'}"]
    if st.get("connectivity", "unknown") != "unknown":
        lines.append(f"Internet: {st['connectivity']}")
    if st.get("dns"):
        lines.append("DNS: " + ", ".join(st["dns"]))
    for ln in st["links"]:
        extra = ""
        w = ln.get("wifi")
        if w and w.get("ssid"):
            extra = f"  “{w['ssid']}” {w['signal']}%"
        elif w and w.get("connecting"):
            extra = f"  connecting to “{w['connecting']}”"
        managed = "" if ln["managed"] else " (not managed)"
        lines.append("")
        lines.append(f"{ln['name']:<10}{ln['type']:<10}{ln['state']}{managed}{extra}")
        if ln["ipv4"]:
            gw = f"  gateway {ln['gateway']}" if ln.get("gateway") else ""
            lines.append(f"{'':<10}IPv4 {', '.join(ln['ipv4'])}{gw}")
        if ln["ipv6"]:
            lines.append(f"{'':<10}IPv6 {', '.join(ln['ipv6'])}")
        d = ln.get("dhcp")
        if d and d.get("expires_in") is not None:
            lines.append(f"{'':<10}DHCP from {d['server']}, {d['state']}, lease "
                         f"{d['expires_in']}s left")
    return "\n".join(lines) + "\n"


def cmd_status(args, out):
    as_json = "--json" in args
    wait = _opt(args, "--wait-change")
    known = _opt(args, "--known") or ""
    try:
        if wait is not None:
            st = None
            for msg in api.watch(_socket(), timeout=float(wait)):
                st = msg
                if digest(st) != known:
                    break
            if st is None:
                raise api.DaemonUnavailable(0, "no answer")
        else:
            st = request({"cmd": "status"}, timeout=10)
    except (api.DaemonUnavailable, OSError, ValueError) as e:
        if as_json:
            out.write(json.dumps({"running": False, "error": str(e)}) + "\n")
        else:
            print("portals-netd is not running.", file=sys.stderr)
        return EXIT_NO_DAEMON
    for k in ("ok", "event", "id"):
        st.pop(k, None)
    st["running"] = True
    st["digest"] = digest(st)
    out.write(json.dumps(st) + "\n" if as_json else format_status(st))
    return 0


def _opt(args, name):
    if name in args:
        i = args.index(name)
        if i + 1 < len(args):
            return args[i + 1]
    return None


# -------------------------------------------------------------------- wifi ---

def format_networks(nets):
    lines = [f"{'IN-USE':<7}{'SIGNAL':<10}{'SECURITY':<13}SSID"]
    for n in nets:
        sec = n["security"] or "open"
        lines.append(f"{'*' if n.get('in_use') else '':<7}{bars(n['signal'])} "
                     f"{n['signal']:>3}% {sec:<13}{n['ssid']}"
                     + ("  (saved)" if n.get("saved") and not n.get("in_use") else ""))
    return "\n".join(lines) + "\n"


def _fail(r):
    print(r.get("error") or "failed", file=sys.stderr)
    return 1


def ask_password_gui(ssid, again=False):
    """A small password window (for Quick Settings, which can't pass secrets
    safely on a command line). None when cancelled or without a display."""
    try:
        from PySide6.QtWidgets import QApplication, QInputDialog, QLineEdit
    except ImportError:
        return None
    app = QApplication.instance() or QApplication(["portals-net"])
    app.setApplicationDisplayName("Wi-Fi")
    text = ("That password didn't work. Try again.\n\n" if again else "") + \
        f"Enter the network security key for “{ssid}”."
    pw, ok = QInputDialog.getText(None, "Connect to Wi-Fi", text, QLineEdit.EchoMode.Password)
    return pw if ok and pw else None


def cmd_wifi(args, out, stdin):
    sub, rest = (args[0], args[1:]) if args else ("list", [])
    if sub == "list":
        r = request({"cmd": "wifi.list", "rescan": "--rescan" in rest})
        if not r.get("ok"):
            return _fail(r)
        out.write(json.dumps(r["networks"]) + "\n" if "--json" in rest
                  else format_networks(r["networks"]))
        return 0
    if sub == "saved":
        r = request({"cmd": "saved"})
        if not r.get("ok"):
            return _fail(r)
        for c in r["saved"]:
            out.write(f"{c['ssid']}\t{c['security']}\tpriority {c['priority']}"
                      f"{'' if c['autoconnect'] else ' (manual)'}\n")
        return 0
    if sub == "connect" and rest and not rest[0].startswith("--"):
        ssid = rest[0]
        req = {"cmd": "wifi.connect", "ssid": ssid, "hidden": "--hidden" in rest}
        if _opt(rest, "--iface"):
            req["iface"] = _opt(rest, "--iface")
        if "--password-stdin" in rest:
            req["password"] = stdin.readline().rstrip("\r\n")
        r = request(req, timeout=60)
        tries = 0
        while (not r.get("ok") and r.get("code") in ("need_password", "wrong_password")
               and "--password-stdin" not in rest and tries < 3):
            again = "password" in req
            if stdin.isatty():
                pw = getpass.getpass(f"Password for “{ssid}”: ")
            elif "--ask-password" in rest:
                pw = ask_password_gui(ssid, again)
            else:
                break
            if not pw:
                return 1
            req["password"] = pw
            tries += 1
            r = request(req, timeout=60)
        if not r.get("ok"):
            return _fail(r)
        out.write(f"Connected to {ssid}.\n")
        return 0
    if sub == "disconnect":
        r = request({"cmd": "wifi.disconnect"})
        return 0 if r.get("ok") else _fail(r)
    if sub == "forget" and rest:
        r = request({"cmd": "wifi.forget", "ssid": rest[0]})
        if r.get("ok"):
            out.write(f"Forgot {rest[0]}.\n")
            return 0
        return _fail(r)
    if sub in ("on", "off"):
        r = request({"cmd": "wifi.radio", "on": sub == "on"})
        return 0 if r.get("ok") else _fail(r)
    print(__doc__.strip(), file=sys.stderr)
    return 2


# -------------------------------------------------------------------- ip -----

def cmd_ip(out):
    from . import netlink
    nl = netlink.Netlink()
    try:
        links = nl.links()
        addrs = nl.addresses()
        routes = nl.routes(socket.AF_INET) + nl.routes(socket.AF_INET6)
    finally:
        nl.close()
    names = {ln["index"]: ln["name"] for ln in links}
    for ln in links:
        state = "UP" if ln["up"] else "DOWN"
        if ln["up"] and not ln["carrier"]:
            state += ", no carrier"
        out.write(f"{ln['index']}: {ln['name']}  {state}  mtu {ln['mtu']}  {ln['mac']}\n")
        for a in addrs:
            if a["index"] == ln["index"]:
                fam = "inet " if a["family"] == socket.AF_INET else "inet6"
                life = "" if a.get("valid", 0xFFFFFFFF) == 0xFFFFFFFF else \
                    f"  valid {a['valid']}s"
                out.write(f"    {fam} {a['address']}/{a['prefixlen']}{life}\n")
    out.write("routes:\n")
    for r in routes:
        if r["table"] != netlink.RT_TABLE_MAIN or r["type"] != netlink.RTN_UNICAST:
            continue
        dst = r["dst"] if r["dst"] == "default" else f"{r['dst']}/{r['dst_len']}"
        via = f" via {r['gateway']}" if r["gateway"] else ""
        metric = f" metric {r['metric']}" if r["metric"] else ""
        out.write(f"    {dst}{via} dev {names.get(r['oif'], r['oif'])}{metric}\n")
    try:
        with open("/etc/resolv.conf") as f:
            ns = [ln.split()[1] for ln in f if ln.startswith("nameserver") and len(ln.split()) > 1]
        out.write("dns: " + (", ".join(ns) or "(none)") + "\n")
    except OSError:
        pass
    return 0


# ---------------------------------------------------------------- use ... ---

SERVICES = {"portals": "portals-netd.service", "networkmanager": "NetworkManager.service"}


def switch_plan(target, running=None):
    """Steps (argv lists) to make target the network service."""
    if target not in SERVICES:
        raise ValueError(f"unknown network service {target!r} (portals or networkmanager)")
    running = os.path.isdir("/run/systemd/system") if running is None else running
    if target == "portals":
        plan = [["systemctl", "disable", "NetworkManager.service",
                 "NetworkManager-wait-online.service"],
                ["systemctl", "mask", "NetworkManager.service"],
                ["systemctl", "unmask", "portals-netd.service"],
                ["systemctl", "enable", "portals-netd.service"]]
        if running:   # Conflicts= stops NetworkManager
            plan.append(["systemctl", "restart", "portals-netd.service"])
    else:
        plan = [["systemctl", "disable", "portals-netd.service"],
                ["systemctl", "unmask", "NetworkManager.service"],
                ["systemctl", "enable", "NetworkManager.service",
                 "NetworkManager-wait-online.service"]]
        if running:   # Conflicts= stops portals-netd
            plan.append(["systemctl", "restart", "NetworkManager.service"])
    return plan


def run_plan(plan, dry_run=False, out=sys.stdout):
    rc = 0
    for argv in plan:
        print("$ " + " ".join(argv), file=out)
        if not dry_run:
            r = subprocess.run(argv, check=False)
            if r.returncode and argv[1] not in ("disable", "unmask"):
                rc = r.returncode
    return rc


def cmd_use(args, out):
    if not args or args[0] not in SERVICES:
        print("usage: portals net use portals|networkmanager [--dry-run]", file=sys.stderr)
        return 2
    dry = "--dry-run" in args
    if os.geteuid() != 0 and not dry:
        print("portals net use: run with sudo", file=sys.stderr)
        return 1
    rc = run_plan(switch_plan(args[0]), dry_run=dry, out=out)
    if rc == 0 and not dry:
        print(f"{'portals-netd' if args[0] == 'portals' else 'NetworkManager'} now manages "
              "the network.", file=out)
    return rc


# -------------------------------------------------------------------- main ---

def main(argv=None, out=None, stdin=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    out = out or sys.stdout
    stdin = stdin or sys.stdin
    cmd, rest = (argv[0], argv[1:]) if argv else ("status", [])
    try:
        if cmd == "status":
            return cmd_status(rest, out)
        if cmd == "wifi":
            return cmd_wifi(rest, out, stdin)
        if cmd == "airplane" and rest and rest[0] in ("on", "off"):
            r = request({"cmd": "airplane", "on": rest[0] == "on"})
            return 0 if r.get("ok") else _fail(r)
        if cmd == "ip":
            return cmd_ip(out)
        if cmd == "use":
            return cmd_use(rest, out)
        if cmd == "daemon":
            from . import daemon
            return daemon.main(rest)
    except api.DaemonUnavailable:
        print("portals-netd is not running (sudo portals net use portals).", file=sys.stderr)
        return EXIT_NO_DAEMON
    helpful = cmd in ("-h", "--help", "help")
    print(__doc__.strip(), file=out if helpful else sys.stderr)
    return 0 if helpful else 2
