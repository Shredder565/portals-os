"""portals prewarm: get the Windows apps you use most ready before you open them.

Like Windows' SysMain (Superfetch). Shortly after you sign in, Portals starts
Wine in the background, at the lowest priority, for the apps you used most
recently. Wine's own start-up (its server, its system services, reading its
libraries from disk) is most of the wait when an app opens; done ahead of
time, the app itself opens much sooner.

  portals prewarm                 warm the most recently used apps
  portals prewarm --dry-run       only show what would be warmed
  portals prewarm --off | --on    turn it off or back on (for this user)

It is skipped on battery power, and it never runs an app's own program:
only Wine's server and an empty command (`cmd /c exit`) in the app's capsule.
"""
import glob
import json
import os
import subprocess
import sys
import time

LIMIT = 2                 # capsules warmed per sign-in
MAX_AGE_DAYS = 14         # only apps used in the last two weeks
PERSIST_SECONDS = 900     # Wine's server stays up this long after the last app closes
TIMEOUT = 120


def config_path():
    base = os.environ.get("XDG_CONFIG_HOME") or os.path.join(os.path.expanduser("~"), ".config")
    return os.path.join(base, "portals", "prewarm.json")


def enabled():
    try:
        with open(config_path()) as f:
            return bool(json.load(f).get("enabled", True))
    except (OSError, ValueError, AttributeError):
        return True


def set_enabled(on):
    path = config_path()
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        json.dump({"enabled": bool(on)}, f)


def on_battery(power_dir="/sys/class/power_supply"):
    """True when the PC runs on battery: it has a mains adapter and it is unplugged."""
    mains = []
    for supply in glob.glob(os.path.join(power_dir, "*")):
        try:
            with open(os.path.join(supply, "type")) as f:
                kind = f.read().strip()
            if kind == "Mains":
                with open(os.path.join(supply, "online")) as f:
                    mains.append(f.read().strip() == "1")
        except OSError:
            continue
    return bool(mains) and not any(mains)


def last_used(capsule_dir):
    """When the capsule's apps last ran: Wine rewrites its registry files then."""
    times = []
    for name in ("user.reg", "system.reg", "capsule.json"):
        try:
            times.append(os.stat(os.path.join(capsule_dir, name)).st_mtime)
        except OSError:
            pass
    return max(times, default=0)


def recent_capsules(root, limit=LIMIT, max_age_days=MAX_AGE_DAYS, now=None):
    now = time.time() if now is None else now
    found = []
    try:
        names = os.listdir(root)
    except OSError:
        return []
    for name in names:
        d = os.path.join(root, name)
        if name.startswith(".") or not os.path.isfile(os.path.join(d, "capsule.json")):
            continue
        t = last_used(d)
        if now - t <= max_age_days * 86400:
            found.append((t, name))
    found.sort(reverse=True)
    return [name for _t, name in found[:limit]]


def low_priority():
    """Lowest CPU and disk priority for this process and what it starts."""
    try:
        os.nice(19)
    except OSError:
        pass
    try:   # ioprio_set(IOPRIO_WHO_PROCESS, self, IOPRIO_CLASS_IDLE)
        import ctypes
        libc = ctypes.CDLL(None, use_errno=True)
        libc.syscall(251, 1, 0, 3 << 13)
    except (OSError, AttributeError):
        pass


def warm(name, run=subprocess.run):
    """Start the capsule's Wine server (kept running for a while) and Wine's
    system services, by running an empty command. Returns True on success."""
    from . import run as portals_run
    cap = portals_run.Capsule(name)
    if not cap.exists:
        return False
    bundle = cap.meta()["bundle"]
    bindir = os.path.join(portals_run.RUNTIMES, bundle, "bin")
    if not os.path.exists(os.path.join(bindir, "wine")):
        return False
    env = cap.env(bundle)
    try:
        run([os.path.join(bindir, "wineserver"), f"-p{PERSIST_SECONDS}"], env=env,
            timeout=30, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        r = run([os.path.join(bindir, "wine"), "cmd", "/c", "exit"], env=env,
                timeout=TIMEOUT, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except (OSError, subprocess.SubprocessError):
        return False
    return r.returncode == 0


def main(argv=None):
    argv = sys.argv[1:] if argv is None else list(argv)
    if argv[:1] in (["-h"], ["--help"]):
        print(__doc__.strip())
        return 0
    if argv[:1] == ["--off"]:
        set_enabled(False)
        print("Portals prewarm is off.")
        return 0
    if argv[:1] == ["--on"]:
        set_enabled(True)
        print("Portals prewarm is on.")
        return 0
    dry = argv[:1] == ["--dry-run"]
    if argv and not dry:
        print("usage: portals prewarm [--dry-run | --off | --on]", file=sys.stderr)
        return 2
    if not enabled():
        print("prewarm is off (portals prewarm --on turns it back on)")
        return 0
    if on_battery():
        print("on battery: not prewarming")
        return 0
    from . import run as portals_run
    names = recent_capsules(portals_run.capsules_root())
    if not names:
        print("no recently used apps to prewarm")
        return 0
    if dry:
        print("would prewarm: " + ", ".join(names))
        return 0
    low_priority()
    for name in names:
        start = time.monotonic()
        ok = warm(name)
        print(f"{name}: {'ready' if ok else 'skipped'} ({time.monotonic() - start:.1f} s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
