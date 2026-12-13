"""Command line of /usr/sbin/portals-login (also reachable as `portals login`).

  daemon | greeter | worker      the programs themselves
  status                         which sign-in program is active
  use portals|sddm [--dry-run]   switch the sign-in program (takes effect at
                                 the next start, or: systemctl restart display-manager)
  preview                        show the sign-in screen in a window with
                                 made-up people (password: portals), nothing is signed in
"""
import os
import subprocess
import sys

DM_FILE = "/etc/X11/default-display-manager"
DM_LINK = "/etc/systemd/system/display-manager.service"
PROGRAMS = {"portals": ("portals-login.service", "/usr/sbin/portals-login"),
            "sddm": ("sddm.service", "/usr/bin/sddm")}


def switch_plan(target):
    """Steps to make ``target`` the display manager: [("run", argv) | ("write", path, text)]."""
    if target not in PROGRAMS:
        raise ValueError(f"unknown sign-in program {target!r} (portals or sddm)")
    unit, binary = PROGRAMS[target]
    other = PROGRAMS["sddm" if target == "portals" else "portals"][0]
    return [("run", ["systemctl", "disable", other]),
            ("write", DM_FILE, binary + "\n"),
            ("run", ["systemctl", "enable", "--force", unit])]


def run_plan(plan, dry_run=False, out=sys.stdout):
    rc = 0
    for step in plan:
        if step[0] == "run":
            print("$ " + " ".join(step[1]), file=out)
            if not dry_run:
                r = subprocess.run(step[1], check=False)
                if r.returncode and "disable" not in step[1]:
                    rc = r.returncode
        else:
            print(f"write {step[1]}: {step[2].strip()}", file=out)
            if not dry_run:
                os.makedirs(os.path.dirname(step[1]), exist_ok=True)
                with open(step[1], "w") as f:
                    f.write(step[2])
    return rc


def status(out=sys.stdout):
    try:
        link = os.path.basename(os.readlink(DM_LINK))
    except OSError:
        link = "(none)"
    try:
        with open(DM_FILE) as f:
            default = f.read().strip()
    except OSError:
        default = "(none)"
    print(f"display-manager.service -> {link}", file=out)
    print(f"{DM_FILE}: {default}", file=out)
    for unit in ("portals-login.service", "sddm.service"):
        r = subprocess.run(["systemctl", "is-active", unit], capture_output=True, text=True, check=False)
        print(f"{unit}: {(r.stdout or r.stderr).strip() or 'unknown'}", file=out)
    return 0


def preview(argv):
    """The real greeter UI with a pretend daemon (for looking at it)."""
    os.environ.setdefault("QT_QUICK_CONTROLS_STYLE", "Basic")
    from PySide6.QtCore import QTimer
    from PySide6.QtWidgets import QApplication
    from . import greeter

    class Demo:
        def __init__(self):
            self.on_message = lambda m: None
            self.on_connected = lambda ok: None

        def start(self):
            self.on_connected(True)

        def send(self, msg):
            reply = None
            t = msg["type"]
            if t == "hello":
                import getpass
                me = getpass.getuser()
                reply = {"type": "hello", "users": [{"name": me, "real_name": me.title(), "icon": ""},
                                                    {"name": "guest", "real_name": "Guest", "icon": ""}],
                         "last_user": me, "sessions": [{"id": "plasma", "name": "Plasma (Wayland)"}],
                         "session": "plasma", "hostname": "preview",
                         "can": {"poweroff": True, "reboot": True, "suspend": True}}
            elif t == "login":
                ok = msg["password"] == "portals"
                reply = {"type": "success"} if ok else {"type": "failed",
                                                         "text": "That password is incorrect. Try again."}
            elif t == "power":
                reply = {"type": "message", "kind": "info", "text": f"(preview) {msg['action']}"}
            if reply:
                QTimer.singleShot(400 if t == "login" else 0, lambda: self.on_message(reply))
            return True

    app = QApplication([sys.argv[0], *argv])
    demo = Demo()
    g = greeter.build(app, demo, size=(1280, 720))
    g.show(full=False)
    demo.start()
    return app.exec()


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    cmd, rest = (argv[0], argv[1:]) if argv else ("", [])
    if cmd == "daemon":
        from . import daemon
        return daemon.main()
    if cmd == "greeter":
        from . import greeter
        return greeter.main([sys.argv[0], *rest])
    if cmd == "worker":
        from . import worker
        return worker.main(rest)
    if cmd == "status":
        return status()
    if cmd == "use" and rest and rest[0] in PROGRAMS:
        dry = "--dry-run" in rest
        if os.geteuid() != 0 and not dry:
            print("portals-login use: run with sudo", file=sys.stderr)
            return 1
        rc = run_plan(switch_plan(rest[0]), dry_run=dry)
        if not dry and rc == 0:
            print(f"{rest[0]} is now the sign-in program; it starts with the next boot "
                  "(or now: sudo systemctl restart display-manager - this ends open sessions).")
        return rc
    if cmd == "preview":
        return preview(rest)
    print(__doc__.strip(), file=sys.stderr if cmd not in ("-h", "--help", "help") else sys.stdout)
    return 0 if cmd in ("-h", "--help", "help") else 2
