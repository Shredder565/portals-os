"""The portals-login daemon (runs as root, started by portals-login.service).

Cycle:  [automatic sign-in once per boot]
        -> greeter (worker --greeter: compositor + greeter as portals-login)
        -> greeter sends user + password over the socket
        -> sign-in worker checks them with PAM (prompts relayed both ways)
        -> greeter fades out and exits -> worker opens the PAM session and
           starts the desktop as the user -> session ends -> greeter again.

Robustness rules: nothing here blocks (one select loop, short timeouts);
the greeter is restarted when it dies, with back-off; after
``greeter_failures`` failures within ``greeter_failure_window`` seconds a
text login (agetty) is started on the same VT instead, and the greeter is
tried again after that login ends. If the daemon itself keeps crashing,
systemd's start limit hits and the unit's OnFailure= starts getty@tty1.
"""
import base64
import collections
import fcntl
import json
import os
import selectors
import signal
import socket
import subprocess
import sys
import time

from . import config as config_mod
from . import protocol, testmode, users

PKG_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
VT_ACTIVATE = 0x5606


def log(text):
    print(f"portals-login: {text}", file=sys.stderr, flush=True)


class Worker:
    """A worker child process speaking JSON lines on its stdin/stdout."""

    def __init__(self, daemon, kind, argv, env):
        self.daemon, self.kind = daemon, kind
        self.proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     env=env, start_new_session=True, close_fds=True)
        self.started = time.monotonic()
        self.buf = protocol.LineBuffer()
        self.reported = set()
        fd = self.proc.stdout.fileno()
        os.set_blocking(fd, False)
        daemon.sel.register(fd, selectors.EVENT_READ, ("worker", self))
        self.open = True

    def send(self, msg):
        try:
            protocol.send(self.proc.stdin.fileno(), msg)
            return True
        except (OSError, ValueError):
            return False

    def readable(self):
        fd = self.proc.stdout.fileno()
        try:
            data = os.read(fd, 65536)
        except BlockingIOError:
            return []
        except OSError:
            data = b""
        if not data:
            self.close_pipe()
            return []
        try:
            lines = self.buf.feed(data)
        except protocol.ProtocolError:
            self.close_pipe()
            return []
        out = []
        for line in lines:
            try:
                out.append(protocol.decode(line))
            except protocol.ProtocolError:
                continue
        return out

    def close_pipe(self):
        if self.open:
            self.open = False
            try:
                self.daemon.sel.unregister(self.proc.stdout.fileno())
            except (KeyError, ValueError):
                pass

    def poll(self):
        rc = self.proc.poll()
        if rc is not None:
            if self.open:
                for msg in self.readable():  # drain the last messages
                    self.daemon.on_worker(self, msg)
            self.close_pipe()
            for f in (self.proc.stdin, self.proc.stdout):
                try:
                    f.close()
                except OSError:
                    pass
        return rc

    def terminate(self):
        try:
            self.proc.send_signal(signal.SIGTERM)
        except ProcessLookupError:
            pass

    def kill(self):
        try:
            self.proc.kill()
        except ProcessLookupError:
            pass


class Daemon:
    def __init__(self, cfg):
        self.cfg = cfg
        self.test = testmode.active()
        self.sel = selectors.DefaultSelector()
        self.listener = None
        self.client = None
        self.client_buf = None
        self.greeter = None       # Worker (--greeter)
        self.login = None         # Worker (sign-in / session)
        self.text_login = None    # Popen (agetty fallback)
        self.state = "idle"       # idle|greeter|auth|handover|session|text|stopping
        self.autologin_pending = False
        self.failures = collections.deque()
        self.next_greeter_at = 0.0
        self.handover_deadline = 0.0
        self.handover_term_sent = 0.0
        self.timers = []
        self.notice = ""
        self.session_choice = ""
        self.stop = False
        self.children = []        # power commands to reap
        self.greeter_uid = None
        self.greeter_gid = None
        self.greeter_hello = False
        self.greeter_term_sent = False

    # ----------------------------------------------------------- helpers
    def child_env(self):
        if self.test:
            env = dict(os.environ)
            env["PYTHONPATH"] = os.pathsep.join([PKG_ROOT] + [p for p in env.get("PYTHONPATH", "").split(os.pathsep) if p])
            return env
        env = {"PATH": "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
               "PYTHONPATH": PKG_ROOT, "LANG": "C.UTF-8", "PYTHONDONTWRITEBYTECODE": "1"}
        if os.environ.get("PORTALS_LOGIN_CONFIG"):
            env["PORTALS_LOGIN_CONFIG"] = os.environ["PORTALS_LOGIN_CONFIG"]
        return env

    def worker_argv(self, *args):
        return [sys.executable, "-m", "portals.login.worker", *args]

    def later(self, delay, fn):
        self.timers.append((time.monotonic() + delay, fn))

    def state_file(self):
        return os.path.join(self.cfg.state_dir, "state.json")

    def read_state(self):
        try:
            with open(self.state_file(), encoding="utf-8") as f:
                data = json.load(f)
            return data if isinstance(data, dict) else {}
        except (OSError, ValueError):
            return {}

    def write_state(self, **kw):
        data = self.read_state()
        data.update(kw)
        try:
            os.makedirs(self.cfg.state_dir, exist_ok=True)
            tmp = self.state_file() + ".tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(data, f)
            os.replace(tmp, self.state_file())
        except OSError as e:
            log(f"cannot save state: {e}")

    # ------------------------------------------------------------ socket
    def open_socket(self):
        path = self.cfg.socket
        d = os.path.dirname(path)
        os.makedirs(d, exist_ok=True)
        try:
            import pwd
            pw = pwd.getpwnam(self.cfg.greeter_user)
            self.greeter_uid, self.greeter_gid = pw.pw_uid, pw.pw_gid
        except KeyError:
            pass
        if not self.test and os.geteuid() == 0:
            os.chmod(d, 0o750)
            if self.greeter_gid is not None:
                os.chown(d, 0, self.greeter_gid)
        try:
            os.unlink(path)
        except FileNotFoundError:
            pass
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM | socket.SOCK_CLOEXEC)
        old = os.umask(0o117)
        try:
            s.bind(path)
        finally:
            os.umask(old)
        if not self.test and os.geteuid() == 0 and self.greeter_gid is not None:
            os.chown(path, 0, self.greeter_gid)
        os.chmod(path, 0o660)
        s.listen(4)
        s.setblocking(False)
        self.listener = s
        self.sel.register(s, selectors.EVENT_READ, ("listen", None))

    def allowed_peer(self, uid):
        if self.test:
            return uid == os.getuid()
        return uid == 0 or (self.greeter_uid is not None and uid == self.greeter_uid)

    def accept(self):
        try:
            conn, _ = self.listener.accept()
        except OSError:
            return
        try:
            uid = protocol.peer_uid(conn)
        except OSError:
            uid = -1
        if not self.allowed_peer(uid):
            log(f"refused a connection from uid {uid}")
            conn.close()
            return
        self.drop_client()
        conn.settimeout(5.0)
        self.client = conn
        self.client_buf = protocol.LineBuffer(protocol.MAX_LINE)
        self.sel.register(conn, selectors.EVENT_READ, ("client", conn))

    def drop_client(self):
        if self.client is not None:
            try:
                self.sel.unregister(self.client)
            except (KeyError, ValueError):
                pass
            self.client.close()
            self.client = None
            if self.client_buf:
                self.client_buf.wipe()

    def to_greeter(self, msg):
        if self.client is None:
            return
        try:
            protocol.send(self.client, msg, timeout=5.0)
        except OSError:
            log("greeter connection lost while sending")
            self.drop_client()

    def client_readable(self):
        try:
            data = self.client.recv(65536)
        except (BlockingIOError, socket.timeout):
            return
        except OSError:
            data = b""
        if not data:
            self.drop_client()
            return
        try:
            lines = self.client_buf.feed(data)
        except protocol.ProtocolError as e:
            log(f"greeter protocol error: {e}")
            self.drop_client()
            return
        finally:
            data = b""
        for line in lines:
            try:
                msg = protocol.validate_greeter_message(protocol.decode(line))
            except protocol.ProtocolError as e:
                self.to_greeter({"type": "error", "text": str(e)})
                continue
            self.on_greeter(msg)

    # --------------------------------------------------- greeter messages
    def hello(self):
        cfg = self.cfg
        people = []
        if cfg.show_user_list:
            for u in users.list_users(cfg, passwd=testmode.passwd_path()):
                icon = users.read_icon(u)
                people.append({"name": u.name, "real_name": u.real_name,
                               "icon": base64.b64encode(icon).decode() if icon else ""})
        sessions = users.list_sessions(cfg.sessions_dir_list())
        st = self.read_state()
        default = config_mod.normalize_session(st.get("last_session") or cfg.session)
        can_suspend = bool(cfg.command("suspend_command"))
        if can_suspend and not self.test:
            try:
                with open("/sys/power/state") as f:
                    can_suspend = bool({"mem", "freeze"} & set(f.read().split()))
            except OSError:
                can_suspend = False
        msg = {"type": "hello", "users": people, "last_user": st.get("last_user", ""),
               "sessions": [{"id": s.id, "name": s.name} for s in sessions],
               "session": default, "hostname": socket.gethostname(),
               "can": {"poweroff": bool(cfg.command("poweroff_command")),
                       "reboot": bool(cfg.command("reboot_command")), "suspend": can_suspend},
               "notice": self.notice}
        self.notice = ""
        return msg

    def on_greeter(self, msg):
        t = msg["type"]
        if t == "hello":
            self.greeter_hello = True
            self.to_greeter(self.hello())
        elif t == "login":
            password = msg.pop("password")
            if self.state != "greeter" or self.login is not None:
                self.to_greeter({"type": "failed", "text": "Please wait a moment and try again."})
                return
            self.session_choice = msg.get("session", "")
            log(f"sign-in attempt for {msg['user']}")
            self.start_login(msg["user"], password, autologin=False)
            password = ""
        elif t in ("response", "cancel"):
            if self.state == "auth" and self.login is not None:
                self.login.send(msg)
        elif t == "power":
            self.power(msg["action"])

    def power(self, action):
        if self.state not in ("greeter", "auth"):
            self.to_greeter({"type": "power", "ok": False, "action": action})
            return
        argv = self.cfg.command(f"{action}_command")
        if not argv:
            self.to_greeter({"type": "power", "ok": False, "action": action})
            return
        log(f"power action: {action}")
        try:
            self.children.append(subprocess.Popen(argv, stdin=subprocess.DEVNULL, start_new_session=True,
                                                   env=self.child_env(), close_fds=True))
            ok = True
        except OSError as e:
            log(f"{action} failed: {e}")
            ok = False
        self.to_greeter({"type": "power", "ok": ok, "action": action})

    # ------------------------------------------------------------ workers
    def start_greeter(self):
        if self.stop:
            return
        self.activate_vt()
        try:
            self.greeter = Worker(self, "greeter", self.worker_argv("--greeter"), self.child_env())
        except OSError as e:
            log(f"cannot start the greeter worker: {e}")
            self.greeter = None
            self.greeter_failed()
            return
        self.state = "greeter"
        self.greeter_hello = False
        self.greeter_term_sent = False
        self.remember_greeter_pid()
        log("greeter started")

    def start_login(self, user, password, autologin):
        try:
            self.login = Worker(self, "login", self.worker_argv(), self.child_env())
        except OSError as e:
            log(f"cannot start the sign-in worker: {e}")
            self.login = None
            self.to_greeter({"type": "failed", "text": "Couldn't sign in. Try again."})
            return False
        self.login.send({"type": "auth", "user": user, "password": password, "autologin": autologin})
        self.state = "auth_auto" if autologin else "auth"
        return True

    def on_worker(self, w, msg):
        t = msg.get("type")
        w.reported.add(t)
        if w is self.greeter:
            if t == "failed":
                log(f"greeter failed: {msg.get('text', '')}")
            return
        if w is not self.login:
            return
        if t in ("prompt", "message"):
            if self.state == "auth":
                self.to_greeter({"type": t, **{k: msg[k] for k in ("echo", "kind", "text") if k in msg}})
            elif t == "prompt":  # nobody to answer (automatic sign-in)
                w.send({"type": "cancel"})
        elif t == "auth_failed":
            log(f"sign-in failed (PAM {msg.get('code')})")
            text = str(msg.get("text") or "That password is incorrect. Try again.")
            if self.state == "auth":
                self.later(float(self.cfg.fail_delay),
                           lambda: self.to_greeter({"type": "failed", "text": text}))
        elif t == "auth_ok":
            user = str(msg.get("user", ""))
            log(f"{user} signed in")
            if self.state == "auth_auto":
                self.write_state(last_user=user)
                w.send({"type": "start", "session": self.session_choice})
                self.state = "session"
                return
            self.write_state(last_user=user, last_session=self.session_choice)
            self.state = "handover"
            self.handover_deadline = time.monotonic() + float(self.cfg.handover_timeout)
            self.handover_term_sent = 0.0
            self.to_greeter({"type": "success"})
            if self.greeter is None:
                self.begin_session()
        elif t == "started":
            self.state = "session"
        elif t == "failed":
            self.notice = str(msg.get("text") or "Couldn't start your session.")
            log(f"session failed: {self.notice}")
        elif t == "ended":
            secs = float(msg.get("seconds") or 0)
            if secs < 5 and msg.get("code") not in (0, None):
                self.notice = "Your session ended unexpectedly."

    def begin_session(self):
        if self.login is not None and self.login.send({"type": "start", "session": self.session_choice}):
            self.state = "session"
        else:
            self.state = "idle"

    def greeter_failed(self):
        now = time.monotonic()
        self.failures.append(now)
        while self.failures and now - self.failures[0] > float(self.cfg.greeter_failure_window):
            self.failures.popleft()
        if len(self.failures) >= int(self.cfg.greeter_failures):
            self.failures.clear()
            self.start_text_login()
            return
        delay = min(5.0, 0.5 * 2 ** (len(self.failures) - 1))
        log(f"greeter stopped unexpectedly; trying again in {delay:.1f}s")
        self.state = "idle"
        self.next_greeter_at = now + delay

    def start_text_login(self):
        argv = self.cfg.command("text_login", tty=self.cfg.tty)
        log("the sign-in screen does not start; using the text login on " + self.cfg.tty)
        self.state = "text"
        if not self.test:
            try:
                with open(f"/dev/{self.cfg.tty}", "w") as t:
                    t.write("\033[2J\033[H\nThe Portals sign-in screen could not start.\n"
                            "Sign in below. To start the desktop afterwards, type: startplasma-wayland\n\n")
            except OSError:
                pass
            self.activate_vt()
        try:
            self.text_login = subprocess.Popen(argv, stdin=subprocess.DEVNULL, close_fds=True,
                                               start_new_session=True,
                                               env=self.child_env() if self.test else
                                               {"PATH": "/usr/sbin:/usr/bin:/sbin:/bin", "TERM": "linux"})
        except (OSError, IndexError) as e:
            log(f"text login failed too: {e}")
            self.text_login = None
            self.state = "idle"
            self.next_greeter_at = time.monotonic() + 10

    def activate_vt(self):
        if self.test or os.geteuid() != 0:
            return
        try:
            fd = os.open("/dev/tty0", os.O_RDWR | os.O_NOCTTY)
            try:
                fcntl.ioctl(fd, VT_ACTIVATE, int(self.cfg.vt))
            finally:
                os.close(fd)
        except OSError:
            pass

    # -------------------------------------------------------------- ticks
    def tick(self):
        now = time.monotonic()
        due = [t for t in self.timers if t[0] <= now]
        self.timers = [t for t in self.timers if t[0] > now]
        for _, fn in due:
            fn()

        if self.greeter is not None and self.greeter.poll() is not None:
            g, self.greeter = self.greeter, None
            rc = g.proc.returncode
            if self.state == "handover":
                log("greeter closed; starting the session")
                self.begin_session()
            elif self.state in ("greeter", "auth") and not self.stop:
                log(f"greeter exited (worker status {rc})")
                if self.login is not None and self.state == "auth":
                    self.login.terminate()
                self.drop_client()
                self.greeter_failed()
        if (self.state == "greeter" and self.greeter is not None and not self.greeter_hello
                and now - self.greeter.started > float(self.cfg.greeter_connect_timeout)
                and not self.greeter_term_sent):
            # compositor or greeter hangs (black screen): treat as a failure
            log("the greeter did not connect in time; restarting it")
            self.greeter.terminate()
            self.greeter_term_sent = True
        if self.state == "handover" and self.greeter is not None and now > self.handover_deadline:
            if not self.handover_term_sent:
                log("greeter did not close in time; stopping it")
                self.greeter.terminate()
                self.handover_term_sent = now
            elif now > self.handover_term_sent + 8:
                self.greeter.kill()

        if self.login is not None and self.login.poll() is not None:
            w, self.login = self.login, None
            if self.state in ("auth",):
                if "auth_failed" not in w.reported:
                    self.later(float(self.cfg.fail_delay),
                               lambda: self.to_greeter({"type": "failed", "text": "Couldn't sign in. Try again."}))
                self.state = "greeter"
            elif self.state == "handover":
                # the worker gave up during the hand-over: once the greeter
                # has closed, begin_session() finds no worker and the
                # greeter is shown again with a notice.
                self.notice = self.notice or "Couldn't start your session."
                if self.greeter is None:
                    self.state = "idle"
            elif self.state in ("session", "auth_auto"):
                self.state = "idle"
                self.drop_client()

        if self.text_login is not None and self.text_login.poll() is not None:
            self.text_login = None
            self.state = "idle"
            self.next_greeter_at = now + 1

        if self.state == "idle" and self.greeter is None and self.login is None \
                and not self.stop and now >= self.next_greeter_at:
            self.start_greeter()

        self.children = [c for c in self.children if c.poll() is None]

    # -------------------------------------------------------------- main
    def _worker_pid(self, name):
        """pid from run_dir/<name> if that process is still a worker, else None."""
        path = os.path.join(self.cfg.run_dir, name)
        try:
            with open(path) as f:
                pid = int(f.read().strip())
            with open(f"/proc/{pid}/cmdline", "rb") as f:
                cmd = f.read()
        except (OSError, ValueError):
            return None
        return pid if b"portals.login.worker" in cmd else None

    def previous_session_alive(self):
        return self._worker_pid("session.pid") is not None

    def stop_stale_greeter(self):
        """A greeter left over from a crashed daemon lives in its own logind
        scope (systemd does not kill it); it would hold the screen."""
        pid = self._worker_pid("greeter.pid")
        if pid is None:
            return
        log(f"stopping a greeter left over from before (pid {pid})")
        for sig, wait in ((signal.SIGTERM, 8.0), (signal.SIGKILL, 2.0)):
            try:
                os.kill(pid, sig)
            except ProcessLookupError:
                return
            end = time.monotonic() + wait
            while time.monotonic() < end:
                if self._worker_pid("greeter.pid") != pid:
                    return
                time.sleep(0.1)

    def remember_greeter_pid(self):
        try:
            with open(os.path.join(self.cfg.run_dir, "greeter.pid"), "w") as f:
                f.write(f"{self.greeter.proc.pid}\n")
        except OSError:
            pass

    def autologin(self):
        cfg = self.cfg
        flag = os.path.join(cfg.run_dir, "autologin-done")
        done = os.path.exists(flag)

        def user_ok(name):
            try:
                pw = testmode.getpwnam(name)
            except KeyError:
                return False
            if pw.pw_uid == 0 and not cfg.allow_root:
                return False
            return os.path.basename(pw.pw_shell) not in ("nologin", "false")

        decision = config_mod.decide_autologin(cfg, config_mod.read_cmdline(),
                                               config_mod.sddm_autologin() if not self.test else ("", ""),
                                               user_ok, done)
        if not decision:
            return False
        user, sess, source = decision
        try:
            os.makedirs(cfg.run_dir, exist_ok=True)
            with open(flag, "w") as f:
                f.write(user + "\n")
        except OSError:
            pass
        log(f"automatic sign-in for {user} ({source})")
        self.session_choice = sess
        return self.start_login(user, "", autologin=True)

    def handle_signal(self, *_):
        self.stop = True

    def run(self):
        for w in self.cfg.warnings:
            log(f"login.conf: {w}")
        signal.signal(signal.SIGTERM, self.handle_signal)
        signal.signal(signal.SIGINT, self.handle_signal)
        signal.signal(signal.SIGPIPE, signal.SIG_IGN)
        signal.signal(signal.SIGHUP, signal.SIG_IGN)
        os.makedirs(self.cfg.run_dir, exist_ok=True)
        self.stop_stale_greeter()
        if self.previous_session_alive():
            log("a session from before a restart is still running; waiting for it to end")
            while self.previous_session_alive() and not self.stop:
                time.sleep(1)
        self.open_socket()
        if not self.autologin():
            self.start_greeter()
        try:
            while not self.stop:
                for key, _ in self.sel.select(0.2):
                    kind, obj = key.data
                    if kind == "listen":
                        self.accept()
                    elif kind == "client" and obj is self.client:
                        self.client_readable()
                    elif kind == "worker":
                        for msg in obj.readable():
                            self.on_worker(obj, msg)
                self.tick()
        finally:
            self.shutdown()
        return 0

    def shutdown(self):
        log("stopping")
        self.drop_client()
        if self.greeter is not None:
            self.greeter.terminate()
        if self.login is not None and self.state in ("auth", "auth_auto", "handover"):
            self.login.terminate()
        if self.text_login is not None:
            self.text_login.terminate()
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            alive = [w for w in (self.greeter,) if w is not None and w.proc.poll() is None]
            if not alive:
                break
            time.sleep(0.1)
        if self.greeter is not None and self.greeter.proc.poll() is None:
            self.greeter.kill()
        # A running user session is left alone: it keeps going if only the
        # daemon is restarted; the next daemon waits for it (session.pid).
        if self.listener is not None:
            try:
                os.unlink(self.cfg.socket)
            except OSError:
                pass
            self.listener.close()


def main(argv=None):
    cfg = config_mod.load_config()
    if os.geteuid() != 0 and not testmode.active():
        print("portals-login: the sign-in service must run as root "
              "(set PORTALS_LOGIN_TEST=1 for a test run)", file=sys.stderr)
        return 1
    return Daemon(cfg).run()


if __name__ == "__main__":
    sys.exit(main())
