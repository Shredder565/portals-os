"""Helpers for Portals Settings (Updates page) and the Start menu power menu.

Reading needs no rights: /var/lib/portals/update-state.json is world-readable.
Changing anything goes through `pkexec portals update ...`.

Start menu contract: show "Update and restart" / "Update and shut down" when
updates_pending(read_state()) is true; they run
    pkexec portals update --restart-install            (restart)
    pkexec portals update --restart-install --poweroff (shut down)
"""
import datetime
import json
import subprocess

STATE = "/var/lib/portals/update-state.json"


def read_state(path=STATE):
    try:
        with open(path) as f:
            d = json.load(f)
        return d if isinstance(d, dict) else {}
    except (OSError, ValueError):
        return {}


def settings_of(state):
    s = {"use_base": False, "paused_until": ""}
    s.update((state or {}).get("settings") or {})
    return s


def updates_pending(state):
    return (state or {}).get("phase") in ("ready", "scheduled") and bool(state.get("pending"))


def paused_until(state, now=None):
    """The pause end as datetime when updates are paused now, else None."""
    text = settings_of(state).get("paused_until") or ""
    try:
        dt = datetime.datetime.fromisoformat(text.replace("Z", "+00:00"))
    except ValueError:
        return None
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=datetime.timezone.utc)
    now = now or datetime.datetime.now(datetime.timezone.utc)
    return dt if dt > now else None


def privileged(*args):
    """Start `pkexec portals update ARGS` (asks for the password). Returns Popen."""
    return subprocess.Popen(["pkexec", "portals", "update", *args])


def restart_install(poweroff=False):
    return privileged("--restart-install", *(["--poweroff"] if poweroff else []))


def download():
    return privileged("--download")


def pause(days=7):
    return privileged("--pause", str(days))


def resume():
    return privileged("--resume")


def set_base(on):
    return privileged("--base", "on" if on else "off")
