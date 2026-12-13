"""Lock, sign out, sleep, restart and shut down for the Start menu.

systemd-logind does the work (polkit decides what is allowed): its D-Bus
API through `busctl` for the "can I?" questions, and `systemctl` /
`loginctl` (which talk to logind the same way) for the actions. Plain
commands keep this independent of the Qt D-Bus bindings and testable.
"""
import os
import shutil
import subprocess
import threading

LOGIND = ["org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager"]

ACTIONS = {
    # action: (logind "Can" method, command)
    "suspend": ("CanSuspend", ["systemctl", "suspend"]),
    "hibernate": ("CanHibernate", ["systemctl", "hibernate"]),
    "reboot": ("CanReboot", ["systemctl", "reboot"]),
    "shutdown": ("CanPowerOff", ["systemctl", "poweroff"]),
}


def session_id(env=None):
    env = os.environ if env is None else env
    return env.get("XDG_SESSION_ID", "")


def command(action, env=None):
    """argv for a power/session action."""
    env = os.environ if env is None else env
    if action in ACTIONS:
        return list(ACTIONS[action][1])
    sid = session_id(env)
    if action == "lock":
        return ["loginctl", "lock-session"] + ([sid] if sid else [])
    if action == "logout":
        # Ends the whole session (compositor, shell, apps), like Plasma's
        # "Log out" without the confirmation screen.
        return ["loginctl", "terminate-session", sid] if sid else \
            ["loginctl", "terminate-user", env.get("USER", "")]
    raise ValueError(f"unknown power action {action!r}")


def can_command(action):
    """argv asking logind whether `action` is allowed (answer: s "yes"|"challenge"|...)."""
    method = ACTIONS[action][0]
    return ["busctl", "call", "--system", *LOGIND, method]


def parse_can(output):
    """busctl's 's "yes"' -> True for yes/challenge (polkit will ask)."""
    out = output.strip()
    if out.startswith("s "):
        out = out[2:].strip().strip('"')
    return out in ("yes", "challenge")


def can(action, run=subprocess.run):
    if action in ("lock", "logout"):
        return shutil.which("loginctl") is not None
    if shutil.which("busctl") is None:
        return True
    try:
        r = run(can_command(action), capture_output=True, text=True, timeout=3)
    except (OSError, subprocess.SubprocessError):
        return True
    if r.returncode != 0:
        return True          # no logind answer: let systemctl say no
    return parse_can(r.stdout)


def run(action, popen=subprocess.Popen):
    argv = command(action)
    p = popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
              stderr=subprocess.DEVNULL, start_new_session=True)
    if hasattr(p, "wait"):
        threading.Thread(target=p.wait, daemon=True).start()
    return p
