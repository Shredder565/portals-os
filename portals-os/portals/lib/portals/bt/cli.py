"""`portals bt`: Bluetooth from the command line (talks to portals-bluetooth).

  portals bt status [--json]            adapter, radio, paired devices
  portals bt list [--json]              paired and nearby devices
  portals bt scan [SECONDS] [--json]    look for devices (default 10 seconds)
  portals bt pair ADDR [--yes] [--ask]  pair (asks to confirm codes; --yes accepts
                                        code comparisons, --ask shows windows)
  portals bt unpair ADDR                remove a paired device
  portals bt connect ADDR | disconnect ADDR
  portals bt on | off
  portals bt discoverable on|off
  portals bt use portals|bluez [--dry-run]
                                        which service runs Bluetooth
  portals bt daemon [--config FILE]     the service itself (root)
"""
import glob
import json
import os
import subprocess
import sys

from . import api

EXIT_NO_DAEMON = 3


def request(req, timeout=60.0):
    return api.call(req, timeout=timeout)


def _fail(r):
    print(r.get("error") or "failed", file=sys.stderr)
    return 1


def _addr(args):
    from .mgmt import valid_addr
    if not args or not valid_addr(args[0]):
        return None
    return args[0].upper()


# ------------------------------------------------------------------ status ---

def device_line(d):
    state = "connected" if d["connected"] else "paired" if d["paired"] else (
        f"{d['rssi']} dBm" if d.get("rssi") is not None else "")
    return f"  {d['address']}  {d.get('kind') or '':<16}{d['name'] or '(no name)':<28}{state}"


def format_status(st):
    a = st.get("adapter")
    if not st.get("managing"):
        head = f"Bluetooth: status only ({st.get('reason') or 'not managing'})"
    elif not a:
        head = "Bluetooth: no adapter"
    else:
        head = f"Bluetooth: {'on' if st['powered'] else 'off'}"
        if st["rfkill"]["hard"]:
            head += " (radio switch is off)"
    lines = [head, f"Airplane mode: {'on' if st.get('airplane') else 'off'}"]
    if a:
        extra = "  discoverable" if a.get("discoverable") else ""
        lines.append(f"Adapter: hci{a['index']} {a['address']} “{a['name']}”{extra}")
    paired = [d for d in st["devices"] if d["paired"]]
    if paired:
        lines += ["", "Paired devices:"] + [device_line(d) for d in paired]
    return "\n".join(lines) + "\n"


def cmd_status(args, out):
    as_json = "--json" in args
    try:
        st = request({"cmd": "status"}, timeout=10)
    except (api.DaemonUnavailable, OSError, ValueError) as e:
        if as_json:
            out.write(json.dumps({"running": False, "error": str(e)}) + "\n")
        else:
            print("portals-bluetooth is not running.", file=sys.stderr)
        return EXIT_NO_DAEMON
    for k in ("ok", "id", "event"):
        st.pop(k, None)
    st["running"] = True
    out.write(json.dumps(st) + "\n" if as_json else format_status(st))
    return 0


def cmd_list(args, out):
    r = request({"cmd": "devices"}, timeout=10)
    if not r.get("ok"):
        return _fail(r)
    if "--json" in args:
        out.write(json.dumps(r["devices"]) + "\n")
    else:
        for d in r["devices"]:
            out.write(device_line(d).strip() + "\n")
    return 0


def cmd_scan(args, out):
    secs = next((int(a) for a in args if a.isdigit()), 10)
    if "--json" not in args:
        out.write(f"Looking for devices for {secs} seconds…\n")
        out.flush()
    r = request({"cmd": "scan", "seconds": secs}, timeout=secs + 30)
    if not r.get("ok"):
        return _fail(r)
    if "--json" in args:
        out.write(json.dumps(r["devices"]) + "\n")
    elif not r["devices"]:
        out.write("No devices found. Make sure the device is on and ready to pair.\n")
    else:
        for d in r["devices"]:
            out.write(device_line(d).strip() + "\n")
    return 0


# -------------------------------------------------------------------- pair ---

def terminal_asker(stdin, out, yes=False):
    def ask(msg):
        name, kind = msg.get("name") or msg["address"], msg["kind"]
        pk = f"{msg.get('passkey', 0):06d}"
        if kind == "display":
            out.write(f"Type {pk} on {name}, then press Enter on it.\n")
            out.flush()
            return None
        if kind == "confirm":
            q = (f"Pair with {name}?" if msg.get("just_works")
                 else f"Does {name} show {pk}?")
            if yes:
                out.write(f"{q} yes\n")
                return True
            if not stdin.isatty():
                return None
            return input(f"{q} [y/N] ").strip().lower() in ("y", "yes")
        if not stdin.isatty():
            return None
        if kind == "passkey":
            v = input(f"Type the code shown on {name}: ").strip()
            return {"passkey": int(v)} if v.isdigit() and len(v) <= 6 else None
        if kind == "pin":
            v = input(f"PIN for {name} (often 0000): ").strip()
            return {"pin": v} if v else None
        return None
    return ask


def gui_asker():
    from . import ask
    return ask.dialog_ask


def cmd_pair(args, out, stdin):
    addr = _addr(args)
    if not addr:
        print("usage: portals bt pair ADDR [--yes] [--ask]", file=sys.stderr)
        return 2
    asker = gui_asker() if "--ask" in args else terminal_asker(stdin, out, "--yes" in args)
    out.write(f"Pairing with {addr}… Follow any instructions on the device.\n")
    out.flush()
    r = api.pair(addr, asker)
    if not r.get("ok"):
        return _fail(r)
    out.write(f"Paired {addr}.\n")
    return 0


def simple(cmd, args):
    addr = _addr(args)
    if not addr:
        print(f"usage: portals bt {cmd} ADDR", file=sys.stderr)
        return 2
    r = request({"cmd": cmd, "address": addr}, timeout=60)
    if not r.get("ok"):
        return _fail(r)
    return 0


# ---------------------------------------------------------------- use ... ---

SERVICES = {"portals": "portals-bluetooth.service", "bluez": "bluetooth.service"}


def switch_plan(target, running=None):
    """Steps (argv lists) to make target the Bluetooth service."""
    if target not in SERVICES:
        raise ValueError(f"unknown Bluetooth service {target!r} (portals or bluez)")
    running = os.path.isdir("/run/systemd/system") if running is None else running
    if target == "portals":
        plan = [["systemctl", "disable", "bluetooth.service"],
                ["systemctl", "mask", "bluetooth.service"],
                ["systemctl", "unmask", "portals-bluetooth.service"],
                ["systemctl", "enable", "portals-bluetooth.service"]]
        if running:   # Conflicts= stops bluetoothd
            plan.append(["systemctl", "restart", "portals-bluetooth.service"])
    else:
        plan = [["systemctl", "disable", "portals-bluetooth.service"],
                ["systemctl", "unmask", "bluetooth.service"],
                ["systemctl", "enable", "bluetooth.service"]]
        if running:   # Conflicts= stops portals-bluetooth
            plan.append(["systemctl", "restart", "bluetooth.service"])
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


def hand_over(target, cfg, out):
    """Keep paired devices across the switch: BlueZ's are imported (again)
    by portals-bluetooth at start; ours are written for BlueZ."""
    from . import bluez, store
    if target == "portals":
        for stamp in glob.glob(os.path.join(cfg.state_dir, "*", ".bluez-imported")):
            os.unlink(stamp)
        return
    done = bluez.export_bonds(store.Store(cfg.state_dir), cfg.bluez_dir)
    if done:
        print(f"Kept {len(done)} paired device(s) for BlueZ.", file=out)


def cmd_use(args, out):
    if not args or args[0] not in SERVICES:
        print("usage: portals bt use portals|bluez [--dry-run]", file=sys.stderr)
        return 2
    dry = "--dry-run" in args
    if os.geteuid() != 0 and not dry:
        print("portals bt use: run with sudo", file=sys.stderr)
        return 1
    if not dry:
        from .config import Config
        try:
            hand_over(args[0], Config.load(), out)
        except OSError as e:
            print(f"portals bt use: couldn't copy paired devices: {e}", file=sys.stderr)
    rc = run_plan(switch_plan(args[0]), dry_run=dry, out=out)
    if rc == 0 and not dry:
        print(f"{'portals-bluetooth' if args[0] == 'portals' else 'BlueZ'} now runs "
              "Bluetooth.", file=out)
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
        if cmd == "list":
            return cmd_list(rest, out)
        if cmd == "scan":
            return cmd_scan(rest, out)
        if cmd == "pair":
            return cmd_pair(rest, out, stdin)
        if cmd in ("unpair", "connect", "disconnect"):
            return simple(cmd, rest)
        if cmd in ("on", "off"):
            r = request({"cmd": "power", "on": cmd == "on"})
            return 0 if r.get("ok") else _fail(r)
        if cmd == "discoverable" and rest and rest[0] in ("on", "off"):
            r = request({"cmd": "discoverable", "on": rest[0] == "on"})
            return 0 if r.get("ok") else _fail(r)
        if cmd == "use":
            return cmd_use(rest, out)
        if cmd == "daemon":
            from . import daemon
            return daemon.main(rest)
    except api.DaemonUnavailable:
        print("portals-bluetooth is not running (sudo portals bt use portals).", file=sys.stderr)
        return EXIT_NO_DAEMON
    helpful = cmd in ("-h", "--help", "help")
    print(__doc__.strip(), file=out if helpful else sys.stderr)
    return 0 if helpful else 2
