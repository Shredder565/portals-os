"""One-click install inside VirtualBox: `portals os-install --auto-vbox`.

The Windows setup script ("Portals VM.bat") creates the VM and leaves the
answers in VirtualBox guest properties before starting it:

    /Portals/AutoInstall   "1" to install automatically
    /Portals/FullName      e.g. "Neil Smith"
    /Portals/Username      optional; derived from the name when empty
    /Portals/Password      optional; empty = no password (test machines only)
    /Portals/Timezone      IANA name, e.g. America/Chicago
    /Portals/Keyboard      XKB layout, default us

This runs from the live session's autostart. Outside a live session, outside
VirtualBox, or without /Portals/AutoInstall=1 it does nothing. While it works
it reports progress in /Portals/Status ("installing: <step> <percent>",
"done", "failed: <step>: <reason>") so the setup script can show it, then
powers the VM off so the script can start it again from its disk.
"""
import os
import shutil
import subprocess
import time

from . import plan as P

PREFIX = "/Portals/"
VBOXCONTROL = "VBoxControl"


def is_live(cmdline="/proc/cmdline"):
    try:
        with open(cmdline) as f:
            return "boot=live" in f.read().split()
    except OSError:
        return False


def get_prop(name, run=subprocess.run):
    """Value of a guest property, or None when it is not set / not available."""
    try:
        r = run([VBOXCONTROL, "--nologo", "guestproperty", "get", PREFIX + name],
                capture_output=True, text=True, timeout=20)
    except (OSError, subprocess.TimeoutExpired):
        return None
    for line in r.stdout.splitlines():
        if line.startswith("Value:"):
            return line.split(":", 1)[1].strip()
    return None


def set_prop(name, value, run=subprocess.run):
    try:
        run([VBOXCONTROL, "--nologo", "guestproperty", "set", PREFIX + name, value],
            capture_output=True, text=True, timeout=20)
    except (OSError, subprocess.TimeoutExpired):
        pass


def wait_for_request(get=get_prop, tries=18, delay=5.0, sleep=time.sleep):
    """The guest tools service may start after the desktop; wait up to ~90 s."""
    for _ in range(tries):
        v = get("AutoInstall")
        if v is not None:
            return v == "1"
        sleep(delay)
    return False


def build_plan(get=get_prop, disks=None):
    """Plan from the guest properties. The only usable disk is the target."""
    if disks is None:
        from .disks import list_disks
        disks = list_disks()
    usable = [d for d in disks if d.usable]
    if not usable:
        raise P.PlanError("No disk to install on was found.")
    full_name = (get("FullName") or "Portals User").strip()
    user = (get("Username") or "").strip() or P.derive_username(full_name) or "user"
    password = get("Password") or ""
    return P.Plan(
        disk=usable[0].path,
        firmware=P.detect_firmware(),
        timezone=(get("Timezone") or "Etc/UTC").strip(),
        locale="en_US.UTF-8",
        keyboard=(get("Keyboard") or "us").strip(),
        hostname=P.derive_hostname(user),
        full_name=full_name,
        username=user,
        password=password,
        no_password=not password,
        autologin=True,
        source=P.detect_source(),
    )


def run(argv=None, get=get_prop, put=set_prop, installer=None, poweroff=None, disks=None):
    if not is_live() and "--force" not in (argv or []):
        return 0
    if not shutil.which(VBOXCONTROL) and get is get_prop:
        return 0
    if not wait_for_request(get):
        return 0
    # The live user may not be root: ask sudo (passwordless for the live user).
    if os.geteuid() != 0:
        os.execvp("sudo", ["sudo", "-n", shutil.which("portals") or "/usr/bin/portals",
                           "os-install", "--auto-vbox", *(argv or [])])

    put("AutoInstall", "running")
    put("Status", "installing: preparing 0%")
    try:
        plan = build_plan(get, disks)
        plan.check()
    except Exception as e:  # noqa: BLE001 - shown on the host
        put("Status", f"failed: preparing: {e}")
        return 1

    if installer is None:
        from .runner import run_install as installer

    last = {"t": 0.0, "pct": -1}

    def progress(frac, title):
        pct = int(frac * 100)
        now = time.monotonic()
        if pct != last["pct"] and (now - last["t"] > 2 or pct in (0, 100)):
            last.update(t=now, pct=pct)
            put("Status", f"installing: {title} {pct}%")

    try:
        installer(plan, on_progress=progress)
    except Exception as e:  # noqa: BLE001
        step = getattr(e, "step_title", None) or "install"
        reason = getattr(e, "message", None) or str(e)
        put("Status", f"failed: {step}: {reason} (log: {plan.log_path})")
        return 1

    for name in ("Password", "AutoInstall"):
        put(name, "")
    put("Status", "done")
    (poweroff or (lambda: subprocess.run(["systemctl", "poweroff"])))()
    return 0
