"""Test seams. Active only when PORTALS_LOGIN_TEST=1 *and* the process was
not started by systemd (INVOCATION_ID unset; systemd sets it for every
service), so a stray variable can never weaken a real installation.

In test mode: PAM is a Python fake (PORTALS_LOGIN_TEST_PAM = path of a
module with make_lib()), users come from PORTALS_LOGIN_TEST_PASSWD, nothing
changes uid, and the daemon passes its own environment on to its children.
"""
import importlib.util
import os
import pwd


def active():
    return os.environ.get("PORTALS_LOGIN_TEST") == "1" and not os.environ.get("INVOCATION_ID")


def passwd_path():
    if active() and os.environ.get("PORTALS_LOGIN_TEST_PASSWD"):
        return os.environ["PORTALS_LOGIN_TEST_PASSWD"]
    return "/etc/passwd"


def load_fake_pam():
    path = os.environ.get("PORTALS_LOGIN_TEST_PAM", "")
    if not active() or not path:
        return None
    spec = importlib.util.spec_from_file_location("portals_login_fakepam", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.make_lib()


def getpwnam(name):
    """pwd.getpwnam, or the test passwd file in test mode."""
    if not active() or not os.environ.get("PORTALS_LOGIN_TEST_PASSWD"):
        return pwd.getpwnam(name)
    with open(os.environ["PORTALS_LOGIN_TEST_PASSWD"], encoding="utf-8") as f:
        for line in f:
            p = line.rstrip("\n").split(":")
            if len(p) >= 7 and p[0] == name:
                return pwd.struct_passwd((p[0], p[1], int(p[2]), int(p[3]), p[4], p[5], p[6]))
    raise KeyError(name)
