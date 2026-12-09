"""systemd services for the Services page (no Qt here)."""
import json
import subprocess

STATUS = {"active": "Running", "inactive": "Stopped", "failed": "Failed",
          "activating": "Starting", "deactivating": "Stopping", "reloading": "Running"}


def _run(args):
    r = subprocess.run(args, capture_output=True, text=True, timeout=15)
    return r.stdout


def parse_units_json(text):
    out = []
    for u in json.loads(text or "[]"):
        out.append({"unit": u.get("unit", ""), "load": u.get("load", ""),
                    "active": u.get("active", ""), "sub": u.get("sub", ""),
                    "description": u.get("description", "")})
    return out


def parse_units_plain(text):
    """`systemctl list-units --type=service --all --plain --no-legend` output."""
    out = []
    for line in (text or "").splitlines():
        line = line.strip().lstrip("●*").strip()
        if not line:
            continue
        f = line.split(None, 4)
        if len(f) < 4 or not f[0].endswith(".service"):
            continue
        out.append({"unit": f[0], "load": f[1], "active": f[2], "sub": f[3],
                    "description": f[4] if len(f) > 4 else ""})
    return out


def parse_unit_files(text):
    """{unit: state} from `list-unit-files --type=service` (json or plain)."""
    text = text or ""
    try:
        data = json.loads(text)
        return {d.get("unit_file", ""): d.get("state", "") for d in data}
    except ValueError:
        pass
    out = {}
    for line in text.splitlines():
        f = line.split()
        if len(f) >= 2 and f[0].endswith(".service"):
            out[f[0]] = f[1]
    return out


def merge(units, files):
    """One row per service: loaded units plus installed-but-never-loaded unit files.
    Template units (foo@.service) are left out."""
    rows = {}
    for u in units:
        if u["load"] == "not-found":
            continue
        rows[u["unit"]] = dict(u, startup=files.get(u["unit"], ""))
    for name, state in files.items():
        if name not in rows and not name.endswith("@.service"):
            rows[name] = {"unit": name, "load": "loaded", "active": "inactive", "sub": "dead",
                          "description": "", "startup": state}
    out = []
    for r in rows.values():
        r["name"] = r["unit"][:-len(".service")] if r["unit"].endswith(".service") else r["unit"]
        r["status"] = STATUS.get(r["active"], r["active"].capitalize())
        r["startup"] = (r.get("startup") or "").capitalize()
        out.append(r)
    out.sort(key=lambda r: r["name"].lower())
    return out


def list_services(run=_run):
    try:
        units = parse_units_json(run(["systemctl", "list-units", "--type=service", "--all",
                                      "--output=json", "--no-pager"]))
    except (ValueError, OSError, subprocess.SubprocessError):
        units = []
    if not units:
        units = parse_units_plain(run(["systemctl", "list-units", "--type=service", "--all",
                                       "--plain", "--no-legend", "--no-pager"]))
    try:
        files = parse_unit_files(run(["systemctl", "list-unit-files", "--type=service",
                                      "--output=json", "--no-pager"]))
    except (OSError, subprocess.SubprocessError):
        files = {}
    return merge(units, files)


def control(action, unit, run=subprocess.run):
    """start/stop/restart a system service through pkexec. Returns (ok, message)."""
    assert action in ("start", "stop", "restart")
    r = run(["pkexec", "systemctl", action, unit], capture_output=True, text=True)
    msg = (r.stderr or r.stdout or "").strip()
    return r.returncode == 0, msg
