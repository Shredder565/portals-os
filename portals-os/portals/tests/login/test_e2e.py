#!/usr/bin/python3
"""End-to-end: the real daemon, workers and greeter (offscreen) over a temp
socket, with the fake PAM (fakepam.py) and a fake session (fake_session.py).
No root needed; nothing outside a temp folder is touched.

    python3 portals/tests/login/test_e2e.py
    PYTHONPATH=/tmp/ps68t python3 portals/tests/login/test_e2e.py

  * greeter: wrong password shows the error, right password starts the
    session (clean environment, PAM session opened/closed), greeter comes
    back after sign-out; the password never appears in the daemon's output
  * automatic sign-in: once per boot, then the greeter
  * protocol client in place of the greeter: expired password -> new
    password prompts, locked account, power button, cancel
  * greeter that cannot start -> text login fallback
"""
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))
LIB = os.path.join(TOP, "lib")
SCREENS = os.path.join(HERE, "screens")
PY = sys.executable


def wait_for(cond, timeout=30.0, step=0.1, what="condition"):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        v = cond()
        if v:
            return v
        time.sleep(step)
    raise AssertionError(f"timed out waiting for {what}")


def read_jsonl(path):
    try:
        with open(path, encoding="utf-8") as f:
            return [json.loads(x) for x in f if x.strip()]
    except FileNotFoundError:
        return []


class Rig:
    """A temp 'system': config, passwd, PAM accounts, sessions dir."""

    def __init__(self, conf_extra="", greeter=None):
        self.dir = tempfile.mkdtemp(prefix="login-e2e-")
        j = lambda *p: os.path.join(self.dir, *p)  # noqa: E731
        self.j = j
        os.makedirs(j("home", "alice"))
        os.makedirs(j("home", "bob"))
        os.makedirs(j("sessions"))
        with open(j("passwd"), "w") as f:
            f.write(f"alice:x:1000:1000:Alice Example:{j('home', 'alice')}:/bin/sh\n"
                    f"bob:x:1001:1001:Bob:{j('home', 'bob')}:/bin/sh\n"
                    f"carol:x:1002:1002:Carol:{j('home', 'bob')}:/bin/sh\n"
                    f"svc:x:999:999:svc:/:/usr/sbin/nologin\n")
        with open(j("pam-users.json"), "w") as f:
            json.dump({"alice": {"password": "secret"}, "bob": {"password": "old", "expired": True},
                       "carol": {"password": "pw", "locked": True}}, f)
        with open(j("sessions", "fake.desktop"), "w") as f:
            f.write(f"[Desktop Entry]\nName=Fake Desktop\nExec={PY} {os.path.join(HERE, 'fake_session.py')} "
                    f"{j('session-record.jsonl')}\nDesktopNames=KDE\n")
        greeter = greeter or f"{PY} -m portals.login.greeter"
        with open(j("login.conf"), "w") as f:
            f.write(f"""[login]
socket = {j('run', 'greeter.sock')}
run_dir = {j('run')}
state_dir = {j('state')}
compositor =
greeter = {greeter}
sessions_dirs = {j('sessions')}
session = fake
use_login_shell = no
session_log = none
fail_delay = 0.2
handover_timeout = 2
import_sddm_autologin = no
live_autologin = no
poweroff_command = {PY} {os.path.join(HERE, 'record.py')} {j('power.txt')} poweroff
reboot_command = {PY} {os.path.join(HERE, 'record.py')} {j('power.txt')} reboot
suspend_command = {PY} {os.path.join(HERE, 'record.py')} {j('power.txt')} suspend
text_login = {PY} {os.path.join(HERE, 'record.py')} {j('text-login.txt')} {{tty}} --stay
{conf_extra}
""")
        env = {k: v for k, v in os.environ.items() if not k.startswith(("PORTALS_", "INVOCATION_ID"))}
        env.update({
            "PORTALS_LOGIN_TEST": "1", "PORTALS_LOGIN_CONFIG": j("login.conf"),
            "PORTALS_LOGIN_TEST_PAM": os.path.join(HERE, "fakepam.py"),
            "PORTALS_LOGIN_TEST_PAM_USERS": j("pam-users.json"),
            "PORTALS_LOGIN_TEST_PAM_LOG": j("pam-log.jsonl"),
            "PORTALS_LOGIN_TEST_PASSWD": j("passwd"),
            "PORTALS_LOGIN_TEST_DRIVER": os.path.join(HERE, "greeter_driver.py"),
            "GREETER_DRIVER_LOG": j("driver.jsonl"), "GREETER_DRIVER_SHOTS": SCREENS,
            "QT_QPA_PLATFORM": "offscreen", "QT_QUICK_CONTROLS_STYLE": "Basic",
            "PYTHONPATH": os.pathsep.join([LIB] + [p for p in os.environ.get("PYTHONPATH", "").split(os.pathsep) if p]),
            "PYTHONDONTWRITEBYTECODE": "1", "FAKE_SESSION_SECONDS": "0.8",
        })
        self.env = env
        self.proc = None

    def start(self):
        self.out = open(self.j("daemon.log"), "wb")
        self.proc = subprocess.Popen([PY, "-m", "portals.login.daemon"], env=self.env,
                                     stdout=self.out, stderr=subprocess.STDOUT, cwd=self.dir)
        return self

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(15)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        if self.proc:
            self.out.close()

    def log(self):
        with open(self.j("daemon.log"), "rb") as f:
            return f.read().decode("utf-8", "replace")

    def cleanup(self):
        self.stop()
        shutil.rmtree(self.dir, True)


class Client:
    """Plays the greeter over the socket (protocol level)."""

    def __init__(self, path):
        wait_for(lambda: os.path.exists(path), what="socket")
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.settimeout(15)
        self.s.connect(path)
        self.buf = b""

    def send(self, **msg):
        self.s.sendall((json.dumps(msg) + "\n").encode())

    def recv(self):
        while b"\n" not in self.buf:
            data = self.s.recv(65536)
            if not data:
                raise EOFError
            self.buf += data
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def until(self, *types):
        seen = []
        while True:
            m = self.recv()
            seen.append(m)
            if m["type"] in types:
                return m, seen


class GreeterEndToEnd(unittest.TestCase):
    def test_wrong_then_right_password_then_greeter_returns(self):
        os.makedirs(SCREENS, exist_ok=True)
        rig = Rig()
        self.addCleanup(rig.cleanup)
        rig.start()
        driver = rig.j("driver.jsonl")
        wait_for(lambda: any(e.get("event") == "success" for e in read_jsonl(driver)), 60,
                 what="greeter run 1 to sign in:\n" + rig.log())
        events = read_jsonl(driver)
        ready1 = [e for e in events if e["run"] == 1 and e["event"] == "ready"][0]
        self.assertEqual(ready1["users"], 3)             # alice, bob, carol (svc hidden)
        err = [e for e in events if e["event"] == "error-shown"][0]
        self.assertEqual(err["text"], "That password is incorrect. Try again.")
        self.assertEqual(err["field"], "")
        # the session ran, then the greeter came back (run 2)
        wait_for(lambda: any(e.get("run") == 2 and e.get("event") == "ready" for e in read_jsonl(driver)), 60,
                 what="greeter after sign-out:\n" + rig.log())
        sess = read_jsonl(rig.j("session-record.jsonl"))
        self.assertEqual(len(sess), 1)
        env = sess[0]["env"]
        self.assertEqual(env["USER"], "alice")
        self.assertEqual(env["LOGNAME"], "alice")
        self.assertEqual(env["HOME"], rig.j("home", "alice"))
        self.assertEqual(env["XDG_SESSION_TYPE"], "wayland")
        self.assertEqual(env["XDG_SESSION_CLASS"], "user")
        self.assertEqual(env["XDG_SEAT"], "seat0")
        self.assertEqual(env["XDG_VTNR"], "1")
        self.assertEqual(env["DESKTOP_SESSION"], "fake")
        self.assertEqual(env["XDG_CURRENT_DESKTOP"], "KDE")
        self.assertTrue(env["XDG_SESSION_ID"].startswith("fake"))
        self.assertTrue(sess[0]["sid"], "session runs in its own session/process group")
        self.assertEqual(sess[0]["cwd"], rig.j("home", "alice"))
        leaked = [k for k in env if k.startswith(("PORTALS_", "QT_", "GREETER_", "PYTHON"))]
        self.assertEqual(leaked, [], "the session environment is clean")
        # PAM: greeter session (class greeter), user session opened and closed
        pl = read_jsonl(rig.j("pam-log.jsonl"))
        opens = [e for e in pl if e["call"] == "open_session"]
        self.assertEqual(opens[0]["service"], "portals-login-greeter")
        self.assertEqual(opens[0]["env"]["XDG_SESSION_CLASS"], "greeter")
        user_open = [e for e in opens if e["service"] == "portals-login"][0]
        self.assertEqual(user_open["user"], "alice")
        self.assertEqual(user_open["tty"], "/dev/tty1")
        self.assertEqual(user_open["env"]["XDG_SESSION_TYPE"], "wayland")
        self.assertIn({"call": "close_session", "user": "alice"}, pl)
        auths = [e["result"] for e in pl if e["call"] == "authenticate" and e["user"] == "alice"]
        self.assertEqual(auths, ["fail", "ok"])
        with open(rig.j("state", "state.json")) as f:
            self.assertEqual(json.load(f)["last_user"], "alice")
        rig.stop()
        log = rig.log()
        self.assertNotIn("wrong-pw", log)
        self.assertNotIn("secret", log)
        self.assertIn("alice signed in", log)

    def test_autologin_once_then_greeter(self):
        rig = Rig("autologin_user = alice\n")
        self.addCleanup(rig.cleanup)
        rig.start()
        wait_for(lambda: read_jsonl(rig.j("session-record.jsonl")), 30, what="autologin session:\n" + rig.log())
        # after sign-out the greeter is shown (run 1 of the driver signs in again)
        wait_for(lambda: any(e.get("event") == "ready" for e in read_jsonl(rig.j("driver.jsonl"))), 60,
                 what="greeter after autologin session")
        pl = read_jsonl(rig.j("pam-log.jsonl"))
        self.assertEqual([e["service"] for e in pl if e["call"] == "start"][0], "portals-login-autologin")
        rig.stop()
        self.assertTrue(os.path.exists(rig.j("run", "autologin-done")))
        # a restarted daemon (same boot) does not sign in automatically again
        n = len(read_jsonl(rig.j("session-record.jsonl")))
        open(rig.j("driver.jsonl"), "w").close()
        with open(rig.j("driver.jsonl") + ".runs", "w") as f:
            f.write("5")  # driver: only report ready
        rig.start()
        wait_for(lambda: any(e.get("event") == "ready" for e in read_jsonl(rig.j("driver.jsonl"))), 60,
                 what="greeter after daemon restart")
        self.assertEqual(len(read_jsonl(rig.j("session-record.jsonl"))), n)


class ProtocolEndToEnd(unittest.TestCase):
    def rig(self, extra=""):
        # a greeter that just stays (the test talks to the socket itself)
        rig = Rig(extra, greeter=f"{PY} -c \"import time; time.sleep(120)\"")
        self.addCleanup(rig.cleanup)
        return rig.start()

    def test_expired_password_change_locked_power_cancel(self):
        rig = self.rig()
        c = Client(rig.j("run", "greeter.sock"))
        self.addCleanup(c.s.close)
        c.send(type="hello")
        hello, _ = c.until("hello")
        self.assertEqual([u["name"] for u in hello["users"]], ["alice", "bob", "carol"])
        self.assertEqual(hello["sessions"], [{"id": "fake", "name": "Fake Desktop"}])
        self.assertTrue(hello["can"]["suspend"])

        # locked account
        c.send(type="login", user="carol", password="pw", session="fake")
        m, _ = c.until("failed")
        self.assertIn("locked", m["text"])

        # power
        c.send(type="power", action="reboot")
        m, _ = c.until("power")
        self.assertTrue(m["ok"])
        wait_for(lambda: os.path.exists(rig.j("power.txt")), 10, what="power command")
        with open(rig.j("power.txt")) as f:
            self.assertEqual(f.read().strip(), "reboot")

        # bad messages are refused, the connection stays usable
        c.send(type="exec", cmd="rm -rf /")
        m, _ = c.until("error")

        # expired password, then cancel half-way
        c.send(type="login", user="bob", password="old", session="fake")
        m, seen = c.until("prompt")
        self.assertEqual(m["text"], "New password: ")
        self.assertIn("Your password has expired. Choose a new one.", [x.get("text") for x in seen])
        c.send(type="cancel")
        m, _ = c.until("failed")
        self.assertEqual(m["text"], "Signing in was cancelled.")

        # expired password, changed this time -> success -> session
        c.send(type="login", user="bob", password="old", session="fake")
        c.until("prompt")
        c.send(type="response", text="n3w-pass")
        m, _ = c.until("prompt")
        self.assertEqual(m["text"], "Retype new password: ")
        c.send(type="response", text="n3w-pass")
        c.until("success")
        # our "greeter" does not exit by itself: the daemon stops it after
        # handover_timeout and starts the session anyway
        wait_for(lambda: read_jsonl(rig.j("session-record.jsonl")), 30, what="session after hand-over:\n" + rig.log())
        self.assertEqual(read_jsonl(rig.j("session-record.jsonl"))[0]["env"]["USER"], "bob")
        pl = read_jsonl(rig.j("pam-log.jsonl"))
        self.assertIn({"call": "chauthtok", "user": "bob", "result": "changed"}, pl)
        rig.stop()
        self.assertNotIn("n3w-pass", rig.log())


class FallbackEndToEnd(unittest.TestCase):
    def test_greeter_that_cannot_start_gives_text_login(self):
        rig = Rig("greeter_failures = 2\n", greeter=f"{PY} -c \"raise SystemExit(1)\"")
        self.addCleanup(rig.cleanup)
        rig.start()
        wait_for(lambda: os.path.exists(rig.j("text-login.txt")), 30, what="text login:\n" + rig.log())
        with open(rig.j("text-login.txt")) as f:
            self.assertEqual(f.read().split()[0], "tty1")
        self.assertIn("using the text login", rig.log())
        rig.stop()
        self.assertEqual(rig.proc.returncode, 0)

    def test_hanging_greeter_is_restarted_then_text_login(self):
        rig = Rig("greeter_failures = 2\ngreeter_connect_timeout = 1\n",
                  greeter=f"{PY} -c \"import time; time.sleep(60)\"")
        self.addCleanup(rig.cleanup)
        rig.start()
        wait_for(lambda: os.path.exists(rig.j("text-login.txt")), 30, what="text login:\n" + rig.log())
        self.assertIn("did not connect in time", rig.log())

    def test_missing_compositor_also_falls_back(self):
        rig = Rig("greeter_failures = 2\ncompositor = /nonexistent/kwin_wayland --exit-with-session={greeter}\n")
        self.addCleanup(rig.cleanup)
        rig.start()
        wait_for(lambda: os.path.exists(rig.j("text-login.txt")), 30, what="text login:\n" + rig.log())
        self.assertIn("cannot start /nonexistent/kwin_wayland", rig.log())


if __name__ == "__main__":
    import PySide6
    print("PySide6", PySide6.__version__, file=sys.stderr)
    unittest.main(verbosity=2)
