"""`portals audio`: sound from the command line (no pactl or wpctl needed).

  portals audio status [--json]         the sound service, default output and input
  portals audio devices [--json]        outputs and inputs (* = default)
  portals audio volume [N|+N|-N] [--input]
                                        show or set the volume in percent
  portals audio get-volume [--input]    "Volume: 0.60 [MUTED]" (wpctl's format)
  portals audio mute [on|off|toggle] [--input]
  portals audio default DEVICE          make an output (or input) the default:
                                        its name, number or part of its description
  portals audio use portals|pipewire [--dry-run]
                                        which sound service runs (sudo; for everyone)

Works with the Portals sound service and with PipeWire (pipewire-pulse).
"""
import json
import os
import subprocess
import sys

from . import portals_sound
from .pulse import Connection, PulseError

EXIT_NO_SERVICE = 3
SINK, SOURCE = "@DEFAULT_SINK@", "@DEFAULT_SOURCE@"


def _connect():
    return Connection(name="portals audio")


def which_service(info):
    name = info.get("server_name") or ""
    if "Portals" in name:
        return "portals"
    if "PipeWire" in name:
        return "pipewire"
    return "pulseaudio"


def _real_sources(sources):
    return [s for s in sources if s.get("monitor_of_sink", 0xFFFFFFFF) == 0xFFFFFFFF]


def _pct(d):
    return int(round(d["percent"] * 100))


def _port(d):
    for p in d.get("ports") or []:
        if p["name"] == d.get("active_port"):
            return p["description"]
    return None


def state():
    with _connect() as c:
        info = c.server_info()
        sinks, sources = c.sinks(), _real_sources(c.sources())
    return {"running": True, "service": which_service(info), "server": info["server_name"],
            "version": info["server_version"],
            "default_sink": info["default_sink_name"], "default_source": info["default_source_name"],
            "sinks": [_brief(s, info["default_sink_name"]) for s in sinks],
            "sources": [_brief(s, info["default_source_name"]) for s in sources]}


def _brief(d, default):
    return {"index": d["index"], "name": d["name"], "description": d["description"],
            "default": d["name"] == default, "volume": _pct(d), "muted": d["mute"],
            "state": d.get("state"), "port": _port(d),
            "rate": d["sample_spec"]["rate"], "latency_us": d.get("latency", 0)}


def cmd_status(args, out):
    st = state()
    if "--json" in args:
        out.write(json.dumps(st) + "\n")
        return 0
    out.write(f"Sound service: {st['server']} ({st['service']})\n")
    if portals_sound() != (st["service"] == "portals"):
        out.write("Switched on for new sessions: "
                  f"{'portals' if portals_sound() else 'pipewire'} (sign out and in to switch)\n")
    for title, key in (("Output", "sinks"), ("Input", "sources")):
        d = next((x for x in st[key] if x["default"]), None)
        if not d:
            out.write(f"{title}: none\n")
            continue
        port = f", {d['port']}" if d["port"] else ""
        out.write(f"{title}: {d['description']}{port} - {d['volume']}%"
                  f"{' (muted)' if d['muted'] else ''}, {d['state']}\n")
    return 0


def cmd_devices(args, out):
    st = state()
    if "--json" in args:
        out.write(json.dumps({"sinks": st["sinks"], "sources": st["sources"]}) + "\n")
        return 0
    for title, key in (("Outputs", "sinks"), ("Inputs", "sources")):
        out.write(f"{title}:\n")
        for d in st[key]:
            port = f" [{d['port']}]" if d["port"] else ""
            out.write(f" {'*' if d['default'] else ' '} {d['index']:>3}  {d['description']}{port}"
                      f"  {d['volume']}%{' muted' if d['muted'] else ''}\n")
            out.write(f"        {d['name']}\n")
    return 0


def _volume_arg(text, current):
    t = text.strip().rstrip("%")
    rel = t[:1] in "+-"
    value = float(t)
    target = current + value if rel else value
    return max(0.0, min(target, 150.0))


def cmd_volume(args, out):
    inp = "--input" in args
    rest = [a for a in args if a != "--input"]
    with _connect() as c:
        d = c.source(SOURCE) if inp else c.sink(SINK)
        if not rest:
            out.write(f"{_pct(d)}%{' (muted)' if d['mute'] else ''}\n")
            return 0
        try:
            target = _volume_arg(rest[0], d["percent"] * 100)
        except ValueError:
            print("portals audio volume: give a percentage, like 40, +5 or -5", file=sys.stderr)
            return 2
        if inp:
            c.set_source_volume(SOURCE, target / 100, len(d["volume"]))
        else:
            c.set_sink_volume(SINK, target / 100, len(d["volume"]))
    out.write(f"{int(round(target))}%\n")
    return 0


def cmd_get_volume(args, out):
    with _connect() as c:
        d = c.source(SOURCE) if "--input" in args else c.sink(SINK)
    out.write(f"Volume: {d['percent']:.2f}{' [MUTED]' if d['mute'] else ''}\n")
    return 0


def cmd_mute(args, out):
    inp = "--input" in args
    rest = [a for a in args if a != "--input"]
    how = rest[0] if rest else "toggle"
    if how not in ("on", "off", "toggle", "1", "0"):
        print("usage: portals audio mute [on|off|toggle] [--input]", file=sys.stderr)
        return 2
    with _connect() as c:
        d = c.source(SOURCE) if inp else c.sink(SINK)
        mute = (not d["mute"]) if how == "toggle" else how in ("on", "1")
        (c.set_source_mute if inp else c.set_sink_mute)(SOURCE if inp else SINK, mute)
    out.write("muted\n" if mute else "unmuted\n")
    return 0


def find_device(devices, what):
    """By name, index or a (case-insensitive) part of the description."""
    for d in devices:
        if d["name"] == what or str(d["index"]) == what:
            return d
    hits = [d for d in devices if what.lower() in d["description"].lower()]
    return hits[0] if len(hits) == 1 else None


def cmd_default(args, out):
    if not args:
        print("usage: portals audio default DEVICE", file=sys.stderr)
        return 2
    what = " ".join(a for a in args if a != "--input")
    with _connect() as c:
        sinks, sources = c.sinks(), _real_sources(c.sources())
        d = None if "--input" in args else find_device(sinks, what)
        if d:
            c.set_default_sink(d["name"])
            out.write(f"Output: {d['description']}\n")
            return 0
        d = find_device(sources, what)
        if d:
            c.set_default_source(d["name"])
            out.write(f"Input: {d['description']}\n")
            return 0
    print(f"portals audio: no device matches {what!r} (see portals audio devices)", file=sys.stderr)
    return 1


# ---------------------------------------------------------------- use ... ---

PIPEWIRE_UNITS = ["pipewire.socket", "pipewire.service", "pipewire-pulse.socket",
                  "pipewire-pulse.service", "wireplumber.service"]
PIPEWIRE_MASK = ["pipewire-pulse.socket", "pipewire-pulse.service", "wireplumber.service"]
PIPEWIRE_ENABLE = ["pipewire.socket", "pipewire-pulse.socket", "wireplumber.service"]
OURS = ["portals-audio.socket", "portals-audio.service"]
ALSA_CONF = "/usr/share/portals/audio/99-portals-audio.conf"
ALSA_LINK = "/etc/alsa/conf.d/99-portals-audio.conf"
SERVICES = ("portals", "pipewire")


def session_user():
    """The user whose running session should switch now (sudo / pkexec)."""
    user = os.environ.get("SUDO_USER")
    if not user and os.environ.get("PKEXEC_UID"):
        try:
            import pwd
            user = pwd.getpwuid(int(os.environ["PKEXEC_UID"])).pw_name
        except (KeyError, ValueError):
            user = None
    return user if user and user != "root" else None


def switch_plan(target, user=None):
    """Steps to make target the sound service: (argv, must_succeed)."""
    if target not in SERVICES:
        raise ValueError(f"unknown sound service {target!r} (portals or pipewire)")
    g = ["systemctl", "--global"]
    live = ["systemctl", "--user", "-M", f"{user}@"] if user else None
    if target == "portals":
        plan = [(g + ["disable"] + PIPEWIRE_UNITS, False),
                (g + ["mask"] + PIPEWIRE_MASK, True),
                (g + ["unmask"] + OURS, False),
                (g + ["enable", "portals-audio.socket"], True),
                (["ln", "-sf", ALSA_CONF, ALSA_LINK], True)]
        if live:
            plan += [(live + ["stop"] + PIPEWIRE_UNITS, False),
                     (live + ["start", "portals-audio.socket"], False)]
    else:
        plan = [(g + ["disable"] + OURS, False),
                (g + ["unmask"] + PIPEWIRE_MASK, True),
                (g + ["enable"] + PIPEWIRE_ENABLE, True),
                (["rm", "-f", ALSA_LINK], True)]
        if live:
            plan += [(live + ["stop", "portals-audio.service", "portals-audio.socket"], False),
                     (live + ["start", "pipewire.socket", "pipewire-pulse.socket",
                              "wireplumber.service"], False)]
    return plan


def run_plan(plan, dry_run=False, out=sys.stdout):
    rc = 0
    for argv, must in plan:
        print("$ " + " ".join(argv), file=out)
        if not dry_run:
            r = subprocess.run(argv, check=False)
            if r.returncode and must:
                rc = r.returncode
    return rc


def cmd_use(args, out):
    if not args or args[0] not in SERVICES:
        print("usage: portals audio use portals|pipewire [--dry-run]", file=sys.stderr)
        return 2
    dry = "--dry-run" in args
    if os.geteuid() != 0 and not dry:
        print("portals audio use: run with sudo", file=sys.stderr)
        return 1
    rc = run_plan(switch_plan(args[0], session_user()), dry_run=dry, out=out)
    if rc == 0 and not dry:
        who = "The Portals sound service" if args[0] == "portals" else "PipeWire"
        print(f"{who} now plays sound. Programs that are already open may need a restart; "
              "other signed-in users switch when they sign in again.", file=out)
    return rc


# -------------------------------------------------------------------- main ---

def main(argv=None, out=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    out = out or sys.stdout
    cmd, rest = (argv[0], argv[1:]) if argv else ("status", [])
    commands = {"status": cmd_status, "devices": cmd_devices, "volume": cmd_volume,
                "get-volume": cmd_get_volume, "mute": cmd_mute, "default": cmd_default}
    try:
        if cmd == "use":
            return cmd_use(rest, out)
        if cmd in commands:
            return commands[cmd](rest, out)
    except PulseError as e:
        if cmd == "status" and "--json" in rest:
            out.write(json.dumps({"running": False, "error": str(e)}) + "\n")
        else:
            print(f"portals audio: {e}", file=sys.stderr)
        return EXIT_NO_SERVICE if e.code is None else 1
    helpful = cmd in ("-h", "--help", "help")
    print(__doc__.strip(), file=out if helpful else sys.stderr)
    return 0 if helpful else 2
