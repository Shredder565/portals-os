#!/usr/bin/python3
"""Unit tests for portals-login (no root, no real PAM, nothing outside temp dirs).

    python3 portals/tests/login/test_login.py
"""
import base64
import ctypes
import json
import os
import time
import pwd
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))
SHARE = os.path.join(TOP, "share", "login")
sys.path.insert(0, os.path.join(TOP, "lib"))
sys.path.insert(0, HERE)

import fakepam  # noqa: E402
from portals.login import cli, config, pam, protocol, session, users  # noqa: E402
from portals.login import daemon as daemon_mod  # noqa: E402

PNG = base64.b64decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==")


class Tmp(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="login-test-")
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def write(self, rel, text, mode="w"):
        p = os.path.join(self.tmp, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, mode) as f:
            f.write(text)
        return p


# ------------------------------------------------------------------ config
class ConfigTests(Tmp):
    def test_defaults_when_missing(self):
        cfg = config.load_config(os.path.join(self.tmp, "nope.conf"))
        self.assertEqual(cfg.vt, 1)
        self.assertEqual(cfg.session, "plasma")
        self.assertIn("kwin_wayland", cfg.compositor)
        self.assertEqual(cfg.warnings, [])

    def test_parse_types_quotes_and_bad_lines(self):
        cfg = config.parse_config(
            "# comment\n[login]\nautologin_user = portals\nvt = 2\nfail_delay = 0.5\n"
            "show_user_list = no\nsession = \"plasma-wayland\"\nbogus = 1\nvt2\nallow_root = maybe\n"
            "greeter_failures = x\n")
        self.assertEqual(cfg.autologin_user, "portals")
        self.assertEqual(cfg.vt, 2)
        self.assertEqual(cfg.tty, "tty2")
        self.assertEqual(cfg.fail_delay, 0.5)
        self.assertFalse(cfg.show_user_list)
        self.assertEqual(config.normalize_session(cfg.session), "plasma")
        self.assertFalse(cfg.allow_root)              # bad value -> default kept
        self.assertEqual(cfg.greeter_failures, 3)
        self.assertEqual(len(cfg.warnings), 4)        # bogus, vt2, maybe, x

    def test_out_of_range_values_are_clamped(self):
        cfg = config.parse_config("vt = 99\nfail_delay = 500\n")
        self.assertEqual(cfg.vt, 1)
        self.assertEqual(cfg.fail_delay, 30.0)

    def test_compositor_command_has_greeter_filled_in(self):
        cfg = config.parse_config("greeter = /usr/libexec/portals-login-greeter\n")
        argv = cfg.command("compositor", greeter=cfg.greeter)
        self.assertEqual(argv[:3], ["dbus-run-session", "--", "kwin_wayland"])
        self.assertIn("--exit-with-session=/usr/libexec/portals-login-greeter", argv)
        self.assertIn("--no-lockscreen", argv)
        self.assertEqual(config.parse_config("compositor =\n").command("compositor", greeter="x"), [])
        self.assertEqual(cfg.command("text_login", tty=cfg.tty), ["/sbin/agetty", "--noclear", "tty1", "linux"])

    def test_shipped_login_conf_parses_cleanly(self):
        with open(os.path.join(SHARE, "login.conf")) as f:
            cfg = config.parse_config(f.read())
        self.assertEqual(cfg.warnings, [])
        self.assertEqual(dict(cfg), dict(config.DEFAULTS))  # everything commented = defaults


class AutologinTests(Tmp):
    def ok(self, name):
        return name in ("portals", "maria", "user")

    def test_login_conf_first(self):
        cfg = config.parse_config("autologin_user = maria\n")
        self.assertEqual(config.decide_autologin(cfg, "boot=live username=portals", ("portals", ""), self.ok),
                         ("maria", "plasma", "login.conf"))

    def test_sddm_then_live(self):
        cfg = config.parse_config("")
        self.assertEqual(config.decide_autologin(cfg, "", ("portals", "plasma"), self.ok),
                         ("portals", "plasma", "sddm"))
        self.assertEqual(config.decide_autologin(cfg, "boot=live components username=portals quiet", ("", ""), self.ok),
                         ("portals", "plasma", "live"))
        self.assertIsNone(config.decide_autologin(cfg, "quiet splash", ("", ""), self.ok))

    def test_off_switches(self):
        self.assertIsNone(config.decide_autologin(config.parse_config("autologin_user = -\n"),
                                                  "boot=live username=portals", ("portals", ""), self.ok))
        self.assertIsNone(config.decide_autologin(config.parse_config("live_autologin = no\nimport_sddm_autologin = no\n"),
                                                  "boot=live username=portals", ("portals", ""), self.ok))
        self.assertIsNone(config.decide_autologin(config.parse_config(""), "boot=live username=portals noautologin",
                                                  ("", ""), self.ok))
        # once per boot only
        self.assertIsNone(config.decide_autologin(config.parse_config("autologin_user = maria\n"), "", ("", ""),
                                                  self.ok, done=True))

    def test_unknown_user_falls_through(self):
        cfg = config.parse_config("autologin_user = ghost\nautologin_session = plasma-wayland\n")
        self.assertEqual(config.decide_autologin(cfg, "boot=live username=portals", ("", ""), self.ok),
                         ("portals", "plasma", "live"))

    def test_live_default_user_and_prefixed_param(self):
        self.assertEqual(config.live_autologin("boot=live components"), "user")
        self.assertEqual(config.live_autologin("boot=live live-config.username=anna"), "anna")
        self.assertEqual(config.live_autologin("root=/dev/sda1 username=anna"), "")

    def test_sddm_files_later_wins(self):
        a = self.write("sddm.conf", "[Autologin]\nUser=first\nSession=plasmax11.desktop\n")
        b = self.write("sddm.conf.d/50.conf", "[Autologin]\nUser=portals\nSession=plasma.desktop\nRelogin=false\n")
        c = self.write("sddm.conf.d/60.conf", "[Theme]\nCurrent=portals\n")
        d = self.write("sddm.conf.d/70.conf", "this is not ini [[[")
        self.assertEqual(config.sddm_autologin([a, b, c, d]), ("portals", "plasma"))
        self.assertEqual(config.sddm_autologin([c]), ("", ""))

    def test_repo_sddm_conf_has_no_autologin(self):
        p = os.path.join(TOP, "..", "config", "includes.chroot", "etc", "sddm.conf.d", "10-portals.conf")
        if os.path.exists(p):
            self.assertEqual(config.sddm_autologin([p])[0], "")


# ------------------------------------------------------------------- users
PASSWD = """root:x:0:0:root:/root:/bin/bash
daemon:x:1:1:daemon:/usr/sbin:/usr/sbin/nologin
portals-login:x:120:130:Portals sign-in screen:/var/lib/portals-login:/usr/sbin/nologin
maria:x:1000:1000:Maria Lindqvist,,,:/home/maria:/bin/bash
alex:x:1001:1001::/home/alex:/usr/bin/zsh
svc:x:1002:1002:Service:/srv:/usr/sbin/nologin
nobody:x:65534:65534:nobody:/nonexistent:/usr/sbin/nologin
broken line
maria:x:1003:1003:dup:/home/x:/bin/bash
big:x:70000:70000::/home/big:/bin/bash
"""


class UserTests(Tmp):
    def test_parse_passwd(self):
        us = users.parse_passwd(PASSWD)
        self.assertEqual([u.name for u in us], ["maria", "alex"])
        self.assertEqual(us[0].real_name, "Maria Lindqvist")
        self.assertEqual(us[1].shell, "/usr/bin/zsh")
        self.assertEqual([u.name for u in users.parse_passwd(PASSWD, hidden={"alex"})], ["maria"])
        self.assertEqual([u.name for u in users.parse_passwd(PASSWD, allow_root=True)], ["root", "maria", "alex"])
        self.assertEqual([u.name for u in users.parse_passwd(PASSWD, uid_max=80000)], ["maria", "alex", "big"])

    def test_login_defs(self):
        self.assertEqual(users.read_login_defs("UID_MIN 500\n#UID_MAX 1\nUID_MAX\t 2000\n"), (500, 2000))
        self.assertEqual(users.read_login_defs("garbage"), (1000, 60000))

    def test_icon_lookup_order_and_safety(self):
        home = os.path.join(self.tmp, "home", "maria")
        acc = os.path.join(self.tmp, "accounts")
        os.makedirs(os.path.join(acc, "icons"))
        os.makedirs(os.path.join(acc, "users"))
        u = users.User("maria", os.getuid(), os.getgid(), "Maria", home, "/bin/bash")
        self.assertEqual(users.find_icon(u, acc), "")
        face = self.write("home/maria/.face", PNG, "wb")
        self.assertEqual(users.find_icon(u, acc), face)
        face_icon = self.write("home/maria/.face.icon", PNG, "wb")
        self.assertEqual(users.find_icon(u, acc), face_icon)
        acc_icon = self.write("accounts/icons/maria", PNG, "wb")
        self.assertEqual(users.find_icon(u, acc), acc_icon)
        custom = self.write("pics/me.png", PNG, "wb")
        self.write("accounts/users/maria", f"[User]\nIcon={custom}\n")
        self.assertEqual(users.find_icon(u, acc), custom)
        self.assertEqual(users.read_icon(u, custom), PNG)
        # not an image (e.g. ~/.face pointed at a secret file) -> nothing
        secret = self.write("secret.txt", "root:$6$hash:...")
        self.assertEqual(users.read_icon(u, secret), b"")
        # symlinks are not followed
        link = os.path.join(self.tmp, "link.png")
        os.symlink(custom, link)
        self.assertEqual(users.read_icon(u, link), b"")
        # owned by someone else -> nothing
        other = users.User("maria", os.getuid() + 12345, 0, "", home, "/bin/sh")
        if os.getuid() != 0:
            self.assertEqual(users.read_icon(other, custom), b"")
        big = self.write("big.png", PNG + b"\0" * (users.MAX_ICON_BYTES + 1), "wb")
        self.assertEqual(users.read_icon(u, big), b"")

    def test_sessions(self):
        d = os.path.join(self.tmp, "ws")
        self.write("ws/plasma.desktop", "[Desktop Entry]\nName=Plasma (Wayland)\n"
                   "Exec=/usr/lib/x86_64-linux-gnu/libexec/plasma-dbus-run-session-if-needed /usr/bin/startplasma-wayland\n"
                   "DesktopNames=KDE\n")
        self.write("ws/hidden.desktop", "[Desktop Entry]\nName=H\nExec=/bin/h\nHidden=true\n")
        self.write("ws/fields.desktop", "[Desktop Entry]\nName=F\nExec=/usr/bin/f --x %U\n")
        self.write("ws/broken.desktop", "no section")
        self.write("ws/noexec.desktop", "[Desktop Entry]\nName=N\n")
        ss = users.list_sessions([d, os.path.join(self.tmp, "missing")])
        self.assertEqual([s.id for s in ss], ["fields", "plasma"])
        self.assertEqual(ss[0].exec, ["/usr/bin/f", "--x"])
        self.assertEqual(users.pick_session(ss, "plasma").desktop_names, "KDE")
        self.assertEqual(users.pick_session(ss, "nope").id, "plasma")       # fallback
        self.assertEqual(users.pick_session(ss[:1], "nope", "nope").id, "fields")
        self.assertIsNone(users.pick_session([], "plasma"))


# ---------------------------------------------------------------- protocol
class ProtocolTests(unittest.TestCase):
    def test_roundtrip_and_errors(self):
        m = {"type": "login", "user": "maria", "password": "pässwörd", "session": "plasma"}
        self.assertEqual(protocol.decode(protocol.encode(m)), m)
        for bad in (b"not json", b"[1,2]", b'{"no":"type"}', b"\xff\xfe"):
            with self.assertRaises(protocol.ProtocolError):
                protocol.decode(bad)
        with self.assertRaises(protocol.ProtocolError):
            protocol.encode({"x": 1})

    def test_line_buffer(self):
        b = protocol.LineBuffer(limit=32)
        self.assertEqual(b.feed(b'{"type":"a"}\n{"ty'), [b'{"type":"a"}'])
        self.assertEqual(b.feed(b'pe":"b"}\n\n'), [b'{"type":"b"}'])
        with self.assertRaises(protocol.ProtocolError):
            b.feed(b"x" * 40)
        self.assertEqual(len(b.buf), 0)

    def test_validate_greeter_messages(self):
        v = protocol.validate_greeter_message
        self.assertEqual(v({"type": "login", "user": "maria", "password": "p", "extra": 1}),
                         {"type": "login", "user": "maria", "password": "p", "session": ""})
        for bad in ({"type": "login", "user": ""}, {"type": "login", "user": "-oops"},
                    {"type": "login", "user": "a/b"}, {"type": "login", "user": "a b"},
                    {"type": "login", "user": "x", "password": 5},
                    {"type": "login", "user": "x", "password": "a\0b"},
                    {"type": "power", "action": "rm -rf"}, {"type": "exec"}):
            with self.assertRaises(protocol.ProtocolError, msg=bad):
                v(bad)
        self.assertEqual(v({"type": "power", "action": "suspend"}), {"type": "power", "action": "suspend"})

    def test_describe_hides_secrets(self):
        d = protocol.describe({"type": "login", "user": "maria", "password": "hunter2"})
        self.assertNotIn("hunter2", json.dumps(d))
        self.assertEqual(d["password"], "<7 chars>")


# --------------------------------------------------------------------- PAM
class PamTests(unittest.TestCase):
    def setUp(self):
        self.lib = fakepam.FakeLibPam({"alice": {"password": "secret"},
                                       "bob": {"password": "old", "expired": True},
                                       "carol": {"password": "pw", "locked": True}})

    def answers(self, *replies):
        seen, queue = [], list(replies)

        def conv(style, text):
            seen.append((style, text))
            if style in (pam.PAM_PROMPT_ECHO_OFF, pam.PAM_PROMPT_ECHO_ON):
                return queue.pop(0) if queue else None
            return None
        return conv, seen

    def test_success_items_env(self):
        conv, seen = self.answers(bytearray(b"secret"))
        p = pam.Pam("portals-login", "alice", conv, lib=self.lib)
        p.set_item(pam.PAM_TTY, "/dev/tty1")
        p.authenticate()
        p.acct_mgmt()
        self.assertEqual(p.get_item(pam.PAM_USER), "alice")
        self.assertEqual(p.get_item(pam.PAM_TTY), "/dev/tty1")
        self.assertEqual(p.get_item(pam.PAM_RHOST), "")
        for k, v in session.pam_env_items(1).items():
            p.putenv(k, v)
        p.setcred()
        p.open_session()
        env = p.getenvlist()
        self.assertEqual(env["XDG_SESSION_CLASS"], "user")
        self.assertEqual(env["XDG_VTNR"], "1")
        self.assertTrue(env["XDG_SESSION_ID"].startswith("fake"))
        p.close_session()
        p.end()
        p.end()  # twice is harmless
        self.assertEqual(seen, [(pam.PAM_PROMPT_ECHO_OFF, "Password: ")])

    def test_answer_bytearray_is_wiped(self):
        secret = bytearray(b"secret")
        p = pam.Pam("portals-login", "alice", lambda s, t: secret, lib=self.lib)
        p.authenticate()
        self.assertEqual(secret, bytearray(6))

    def test_wrong_password_and_abort(self):
        p = pam.Pam("portals-login", "alice", lambda s, t: "nope", lib=self.lib)
        with self.assertRaises(pam.PamError) as cm:
            p.authenticate()
        self.assertEqual(cm.exception.code, pam.PAM_AUTH_ERR)
        self.assertEqual(pam.friendly_error(cm.exception.code), "That password is incorrect. Try again.")
        p = pam.Pam("portals-login", "alice", lambda s, t: None, lib=self.lib)
        with self.assertRaises(pam.PamError) as cm:
            p.authenticate()
        self.assertEqual(cm.exception.code, pam.PAM_CONV_ERR)
        p = pam.Pam("portals-login", "alice", lambda s, t: "x" * 600, lib=self.lib)
        with self.assertRaises(pam.PamError) as cm:
            p.authenticate()
        self.assertEqual(cm.exception.code, pam.PAM_CONV_ERR)

    def test_conversation_exception_does_not_escape(self):
        def boom(style, text):
            raise RuntimeError("bug")
        p = pam.Pam("portals-login", "alice", boom, lib=self.lib)
        with self.assertRaises(pam.PamError) as cm:
            p.authenticate()
        self.assertEqual(cm.exception.code, pam.PAM_CONV_ERR)

    def test_expired_password_flow(self):
        conv, seen = self.answers("old", "old", "n3w", "n3w")
        p = pam.Pam("portals-login", "bob", conv, lib=self.lib)
        p.authenticate()
        with self.assertRaises(pam.PamError) as cm:
            p.acct_mgmt()
        self.assertEqual(cm.exception.code, pam.PAM_NEW_AUTHTOK_REQD)
        p.chauthtok()
        p.acct_mgmt()
        self.assertEqual([t for _s, t in seen],
                         ["Password: ", "You are required to change your password immediately",
                          "Current password: ", "New password: ", "Retype new password: "])
        self.assertEqual(seen[1][0], pam.PAM_TEXT_INFO)

    def test_mismatched_new_password(self):
        conv, seen = self.answers("old", "old", "a", "b")
        p = pam.Pam("portals-login", "bob", conv, lib=self.lib)
        p.authenticate()
        with self.assertRaises(pam.PamError) as cm:
            p.chauthtok()
        self.assertEqual(cm.exception.code, pam.PAM_AUTHTOK_ERR)
        self.assertEqual(seen[-1], (pam.PAM_ERROR_MSG, "Sorry, passwords do not match."))

    def test_locked_account(self):
        p = pam.Pam("portals-login", "carol", lambda s, t: "pw", lib=self.lib)
        p.authenticate()
        with self.assertRaises(pam.PamError) as cm:
            p.acct_mgmt()
        self.assertEqual(cm.exception.code, pam.PAM_PERM_DENIED)
        self.assertIn("locked", pam.friendly_error(cm.exception.code))

    def test_putenv_rejects_bad_names(self):
        p = pam.Pam("portals-login", "alice", lambda s, t: None, lib=self.lib)
        with self.assertRaises(ValueError):
            p.putenv("A=B", "c")

    def test_real_libpam_prototypes_bind(self):
        """Only declares the prototypes on the real library (nothing is called)."""
        try:
            lib = ctypes.CDLL("libpam.so.0")
        except OSError:
            self.skipTest("libpam.so.0 not installed")
        pam.bind(lib)
        self.assertEqual(lib.pam_start.restype, ctypes.c_int)


# ----------------------------------------------------------------- session
class Pw:
    def __init__(self, name="maria", uid=1000, gid=1000, home="/home/maria", shell="/bin/bash"):
        self.pw_name, self.pw_uid, self.pw_gid, self.pw_dir, self.pw_shell = name, uid, gid, home, shell


class SessionTests(unittest.TestCase):
    def test_privilege_plan(self):
        plan = session.privilege_plan(Pw(), getgrouplist=lambda n, g: [g, 27, 100, 27])
        self.assertEqual((plan.uid, plan.gid, plan.groups), (1000, 1000, [27, 100, 1000]))
        self.assertEqual(plan.as_popen_kwargs(), {"user": 1000, "group": 1000, "extra_groups": [27, 100, 1000]})
        with self.assertRaises(PermissionError):
            session.privilege_plan(Pw("root", 0, 0, "/root"), getgrouplist=lambda n, g: [0])
        self.assertEqual(session.privilege_plan(Pw("root", 0, 0, "/root"), getgrouplist=lambda n, g: [0],
                                                allow_root=True).uid, 0)

    def test_session_env_is_clean_and_identity_fixed(self):
        os.environ["PORTALS_SECRET_DAEMON_VAR"] = "1"
        plan = session.privilege_plan(Pw(), getgrouplist=lambda n, g: [g])
        env = session.session_env(plan, {"XDG_RUNTIME_DIR": "/run/user/1000", "XDG_SESSION_ID": "3",
                                         "HOME": "/evil", "USER": "root", "LANG": "de_DE.UTF-8"},
                                  vt=1, desktop_names="KDE", session_id="plasma",
                                  lang_env={"LANG": "fr_FR.UTF-8", "LC_TIME": "fr_FR.UTF-8", "EVIL": "x"})
        self.assertEqual(env["HOME"], "/home/maria")
        self.assertEqual(env["USER"], "maria")
        self.assertEqual(env["LOGNAME"], "maria")
        self.assertEqual(env["SHELL"], "/bin/bash")
        self.assertEqual(env["XDG_SESSION_TYPE"], "wayland")
        self.assertEqual(env["XDG_SESSION_CLASS"], "user")
        self.assertEqual(env["XDG_SEAT"], "seat0")
        self.assertEqual(env["XDG_VTNR"], "1")
        self.assertEqual(env["XDG_CURRENT_DESKTOP"], "KDE")
        self.assertEqual(env["XDG_SESSION_DESKTOP"], "KDE")
        self.assertEqual(env["DESKTOP_SESSION"], "plasma")
        self.assertEqual(env["XDG_SESSION_ID"], "3")
        self.assertEqual(env["LANG"], "de_DE.UTF-8")   # PAM (pam_env) wins over /etc/default/locale
        self.assertEqual(env["LC_TIME"], "fr_FR.UTF-8")
        self.assertNotIn("EVIL", env)
        self.assertNotIn("PORTALS_SECRET_DAEMON_VAR", env)
        self.assertEqual(env["PATH"], session.DEFAULT_PATH)

    def test_greeter_env_class(self):
        plan = session.privilege_plan(Pw("portals-login", 120, 130, "/var/lib/portals-login", "/usr/sbin/nologin"),
                                      getgrouplist=lambda n, g: [g])
        env = session.session_env(plan, {}, vt=1, session_class="greeter", extra={"PORTALS_LOGIN_SOCKET": "/s"})
        self.assertEqual(env["XDG_SESSION_CLASS"], "greeter")
        self.assertEqual(env["PORTALS_LOGIN_SOCKET"], "/s")
        self.assertEqual(env["XDG_RUNTIME_DIR"], "/run/user/120")

    def test_session_argv(self):
        exec_ = ["/usr/bin/startplasma-wayland"]
        bash = session.privilege_plan(Pw(), getgrouplist=lambda n, g: [g])
        self.assertEqual(session.session_argv(bash, exec_),
                         ["/bin/bash", "-l", "-c", 'exec "$@"', "portals-session", "/usr/bin/startplasma-wayland"])
        fish = session.privilege_plan(Pw(shell="/usr/bin/fish"), getgrouplist=lambda n, g: [g])
        self.assertEqual(session.session_argv(fish, exec_)[0], "/bin/sh")
        self.assertEqual(session.session_argv(bash, exec_, use_login_shell=False,
                                              log_wrapper=["systemd-cat", "-t", "x", "--"]),
                         ["systemd-cat", "-t", "x", "--", "/usr/bin/startplasma-wayland"])

    def test_login_shell_wrapper_really_runs_the_command(self):
        plan = session.privilege_plan(Pw(name=pwd.getpwuid(os.getuid()).pw_name, uid=max(os.getuid(), 1),
                                         home=tempfile.gettempdir(), shell="/bin/sh"),
                                      getgrouplist=lambda n, g: [g])
        argv = session.session_argv(plan, [sys.executable, "-c", "print('ran with spaces ok')"])
        out = subprocess.run(argv, capture_output=True, text=True, env={"PATH": "/usr/bin:/bin",
                                                                         "HOME": tempfile.gettempdir()})
        self.assertIn("ran with spaces ok", out.stdout)

    def test_read_locale(self):
        with tempfile.NamedTemporaryFile("w", delete=False) as f:
            f.write('# x\nLANG="de_DE.UTF-8"\nLC_TIME=en_GB.UTF-8\n')
        self.addCleanup(os.unlink, f.name)
        self.assertEqual(session.read_locale(f.name), {"LANG": "de_DE.UTF-8", "LC_TIME": "en_GB.UTF-8"})


# ------------------------------------------------------------------ daemon
class DaemonLogicTests(unittest.TestCase):
    def make(self, text=""):
        d = daemon_mod.Daemon(config.parse_config("greeter_failures = 3\ngreeter_failure_window = 60\n" + text))
        d.started_text = 0
        d.start_text_login = lambda: setattr(d, "started_text", d.started_text + 1)
        return d

    def test_backoff_then_text_login(self):
        d = self.make()
        d.greeter_failed()
        self.assertEqual(d.state, "idle")
        first = d.next_greeter_at
        d.greeter_failed()
        self.assertGreater(d.next_greeter_at - first, 0.4)  # longer wait each time
        self.assertEqual(d.started_text, 0)
        d.greeter_failed()
        self.assertEqual(d.started_text, 1)
        self.assertEqual(len(d.failures), 0)

    def test_old_failures_expire(self):
        d = self.make()
        now = time.monotonic()
        d.failures.extend([now - 1000.0, now - 999.0])  # long ago (monotonic clock seconds)
        d.greeter_failed()
        self.assertEqual(d.started_text, 0)
        self.assertEqual(len(d.failures), 1)

    def test_child_env_production_is_minimal(self):
        d = self.make()
        d.test = False
        env = d.child_env()
        self.assertEqual(set(env) - {"PORTALS_LOGIN_CONFIG"}, {"PATH", "PYTHONPATH", "LANG", "PYTHONDONTWRITEBYTECODE"})
        self.assertTrue(os.path.isfile(os.path.join(env["PYTHONPATH"], "portals", "login", "worker.py")))

    def test_test_mode_needs_flag_and_no_systemd(self):
        from portals.login import testmode
        old = dict(os.environ)
        try:
            os.environ.pop("PORTALS_LOGIN_TEST", None)
            self.assertFalse(testmode.active())
            os.environ["PORTALS_LOGIN_TEST"] = "1"
            os.environ.pop("INVOCATION_ID", None)
            self.assertTrue(testmode.active())
            os.environ["INVOCATION_ID"] = "abc"   # started by systemd: never
            self.assertFalse(testmode.active())
        finally:
            os.environ.clear()
            os.environ.update(old)


# --------------------------------------------------------------------- cli
class CliTests(unittest.TestCase):
    def test_switch_plans(self):
        self.assertEqual(cli.switch_plan("portals"),
                         [("run", ["systemctl", "disable", "sddm.service"]),
                          ("write", "/etc/X11/default-display-manager", "/usr/sbin/portals-login\n"),
                          ("run", ["systemctl", "enable", "--force", "portals-login.service"])])
        self.assertEqual(cli.switch_plan("sddm")[2], ("run", ["systemctl", "enable", "--force", "sddm.service"]))
        with self.assertRaises(ValueError):
            cli.switch_plan("gdm")

    def test_dry_run_changes_nothing(self):
        import io
        out = io.StringIO()
        self.assertEqual(cli.run_plan(cli.switch_plan("sddm"), dry_run=True, out=out), 0)
        self.assertIn("systemctl enable --force sddm.service", out.getvalue())


# ------------------------------------------------------------ share files
class ShareFileTests(unittest.TestCase):
    def test_pam_files(self):
        for name in ("portals-login", "portals-login-autologin", "portals-login-greeter"):
            with open(os.path.join(SHARE, "pam.d", name)) as f:
                text = f.read()
            self.assertTrue(text.startswith("#%PAM-1.0"))
            for line in text.splitlines():
                if line.strip() and not line.startswith("#"):
                    first = line.split()[0].lstrip("-")
                    self.assertIn(first, ("auth", "account", "session", "password", "@include"), line)
        with open(os.path.join(SHARE, "pam.d", "portals-login")) as f:
            t = f.read()
        for want in ("@include common-auth", "@include common-account", "@include common-session",
                     "@include common-password", "pam_loginuid.so", "pam_keyinit.so", "pam_kwallet6.so",
                     "pam_env.so"):
            self.assertIn(want, t)
        with open(os.path.join(SHARE, "pam.d", "portals-login-greeter")) as f:
            self.assertIn("pam_systemd.so", f.read())

    def test_unit_file(self):
        with open(os.path.join(SHARE, "systemd", "portals-login.service")) as f:
            t = f.read()
        for want in ("Conflicts=getty@tty1.service", "Alias=display-manager.service", "Restart=always",
                     "ExecStartPre=-/usr/bin/portals-splash --quit", "After=systemd-user-sessions.service",
                     "plymouth-quit.service", "OnFailure=getty@tty1.service", "StartLimitBurst="):
            self.assertIn(want, t)

    def test_systemd_analyze_verify(self):
        if not shutil.which("systemd-analyze"):
            self.skipTest("systemd-analyze not installed")
        tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmp, True)
        with open(os.path.join(SHARE, "systemd", "portals-login.service")) as f:
            t = f.read()
        # the programs are not installed here: point at an existing executable
        t = t.replace("/usr/sbin/portals-login", "/bin/true").replace("/usr/bin/portals-splash", "/bin/true")
        p = os.path.join(tmp, "portals-login.service")
        with open(p, "w") as f:
            f.write(t)
        r = subprocess.run(["systemd-analyze", "verify", "--man=no", p], capture_output=True, text=True)
        problems = [ln for ln in (r.stdout + r.stderr).splitlines() if "portals-login" in ln]
        self.assertEqual(problems, [], r.stdout + r.stderr)

    def test_launchers_compile(self):
        import py_compile
        py_compile.compile(os.path.join(SHARE, "portals-login"), doraise=True,
                           cfile=os.path.join(tempfile.gettempdir(), "pl-launcher.pyc"))
        r = subprocess.run(["sh", "-n", os.path.join(SHARE, "portals-login-greeter")])
        self.assertEqual(r.returncode, 0)

    def test_launcher_help_from_source_tree(self):
        r = subprocess.run([sys.executable, os.path.join(SHARE, "portals-login"), "--help"],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0)
        self.assertIn("use portals|sddm", r.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
