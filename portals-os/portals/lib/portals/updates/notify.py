"""Desktop notifications about updates, shown in the user's own session.

Why a user unit and not notify-send from the root service: the root service
would have to find every logged-in user, guess their session bus address and
switch to them; it would also miss anyone who logs in later. Instead each
desktop session runs portals-update-notify.service (user unit), started

  * by portals-update-notify.path whenever /var/lib/portals/update-state.json
    changes (the root service writes it when a download is ready or after a
    rollback), and
  * by portals-update-notify.timer a minute after login and then every few hours,

and decides from the world-readable state file what to say. What was shown is
remembered per user in ~/.local/state/portals/update-notify.json, so each
message appears once (the "ready" reminder again after a day).
"""
import datetime
import json
import os
import shutil
import subprocess

STATE = "/var/lib/portals/update-state.json"
REMIND_AFTER = datetime.timedelta(hours=24)

MESSAGES = {
    "ready": ("Updates are ready — restart to install",
              "Portals downloaded updates. They are installed the next time you restart."),
    "rolled_back": ("An update failed",
                    "An update failed and Portals went back to how it was."),
    "failed": ("An update could not be installed",
               "Open Settings > Updates for details."),
}


def stamp_path():
    base = os.environ.get("XDG_STATE_HOME") or os.path.expanduser("~/.local/state")
    return os.path.join(base, "portals", "update-notify.json")


def _parse(text):
    try:
        dt = datetime.datetime.fromisoformat((text or "").replace("Z", "+00:00"))
    except ValueError:
        return None
    return dt if dt.tzinfo else dt.replace(tzinfo=datetime.timezone.utc)


def decide(state, stamp, now):
    """(kind, title, body) to show now, or None."""
    n = (state or {}).get("notify")
    if not isinstance(n, dict) or n.get("kind") not in MESSAGES or not n.get("id"):
        return None
    kind = n["kind"]
    if kind == "ready" and (state.get("phase") not in ("ready",) or not state.get("pending")):
        return None
    if (stamp or {}).get("id") == n["id"]:
        if kind != "ready":
            return None
        shown = _parse(stamp.get("at"))
        if shown and now - shown < REMIND_AFTER:
            return None
    return (kind,) + MESSAGES[kind]


def read_json(path):
    try:
        with open(path) as f:
            d = json.load(f)
        return d if isinstance(d, dict) else {}
    except (OSError, ValueError):
        return {}


def send(kind, title, body, run=subprocess.run, popen=subprocess.Popen):
    """notify-send with an "Open Settings" button; returns True if shown."""
    if not shutil.which("notify-send"):
        return False
    argv = ["notify-send", "--app-name=Portals", "--icon=system-software-update",
            "--urgency=" + ("critical" if kind != "ready" else "normal"),
            "--action=open=Open Settings", title, body]
    try:
        r = run(argv, stdout=subprocess.PIPE, text=True, timeout=600)
    except subprocess.TimeoutExpired:
        return True
    except OSError:
        return False
    if (r.stdout or "").strip() == "open":
        # Started outside this unit, so it survives the unit finishing.
        cmd = ["portals", "settings", "updates"]
        if shutil.which("systemd-run"):
            cmd = ["systemd-run", "--user", "--collect", "--quiet"] + cmd
        try:
            popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except OSError:
            pass
    return r.returncode == 0


def main(state_path=STATE, sender=send, now=None):
    now = now or datetime.datetime.now(datetime.timezone.utc)
    state = read_json(state_path)
    stamp = read_json(stamp_path())
    what = decide(state, stamp, now)
    if not what:
        return 0
    # Remember first: never nag twice if the notification server is slow.
    path = stamp_path()
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        json.dump({"id": state["notify"]["id"], "at": now.isoformat()}, f)
    sender(*what)
    return 0
