"""Root helper: one process per greeter run or per sign-in attempt.

    portals-login worker            sign-in (first stdin line: {"type":"auth",...})
    portals-login worker --greeter  greeter session (compositor + greeter)

It talks JSON lines with the daemon on stdin/stdout. pam_systemd moves the
process that opens a session into that session's scope, which is why this
is a separate process and not the daemon itself (as with sddm-helper).

Messages to the daemon:
  prompt {echo, text}         PAM asks something -> greeter (answer: response/cancel)
  message {kind, text}        PAM info / error text
  auth_failed {code, text}    wrong password, locked account, ...
  auth_ok {user}              authenticated; waits for {"type":"start","session":id}
  started {pid}               session (or greeter) process running
  failed {text}               could not start the session
  ended {code, seconds}       session finished, PAM session closed
"""
import os
import select
import shutil
import signal
import sys
import time

from . import config as config_mod
from . import pam as pam_mod
from . import protocol, session, testmode, users
from .. import gpuquirks

_stop = False


def log(text):
    print(f"portals-login worker[{os.getpid()}]: {text}", file=sys.stderr, flush=True)


class Channel:
    """JSON lines over the worker's stdin/stdout."""

    def __init__(self, rfd=0, wfd=1):
        self.rfd, self.wfd = rfd, wfd
        self.buf = protocol.LineBuffer()
        self.pending = []
        self.closed = False

    def send(self, msg):
        try:
            protocol.send(self.wfd, msg)
        except OSError:
            self.closed = True

    def read(self, timeout):
        """Next message, or None on timeout / end of input / stop signal."""
        deadline = time.monotonic() + timeout
        while not self.pending:
            if self.closed or _stop:
                return None
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            try:
                r, _, _ = select.select([self.rfd], [], [], min(left, 0.5))
            except InterruptedError:
                continue
            if not r:
                continue
            data = os.read(self.rfd, 65536)
            if not data:
                self.closed = True
                return None
            try:
                for line in self.buf.feed(data):
                    self.pending.append(protocol.decode(line))
            except protocol.ProtocolError:
                self.closed = True
                return None
        return self.pending.pop(0)


def load_pam_lib():
    fake = testmode.load_fake_pam()
    return fake if fake is not None else pam_mod.load_libpam()


def _on_term(_sig, _frm):
    global _stop
    _stop = True


def _log_wrapper(cfg, tag):
    if cfg.session_log == "journal" and shutil.which("systemd-cat") and not testmode.active():
        return ["systemd-cat", "-t", tag, "--"]
    return []


def _wait_child(proc, grace=10.0):
    """Wait for the session; on SIGTERM end its process group politely."""
    while True:
        try:
            return proc.wait(timeout=0.5)
        except Exception:  # noqa: BLE001 - TimeoutExpired
            pass
        if _stop:
            _kill_group(proc, grace)
            return proc.wait()


def _kill_group(proc, grace):
    for sig, wait in ((signal.SIGTERM, grace), (signal.SIGKILL, 5)):
        try:
            os.killpg(proc.pid, sig)
        except ProcessLookupError:
            return
        except PermissionError:
            proc.send_signal(sig)
        try:
            proc.wait(timeout=wait)
            return
        except Exception:  # noqa: BLE001
            continue


def _write_pidfile(cfg):
    try:
        os.makedirs(cfg.run_dir, exist_ok=True)
        path = os.path.join(cfg.run_dir, "session.pid")
        with open(path + ".tmp", "w") as f:
            f.write(f"{os.getpid()}\n")
        os.replace(path + ".tmp", path)
        return path
    except OSError:
        return None


# ----------------------------------------------------------------- greeter ---

def run_greeter(cfg, chan, lib, libc=None):
    drop = not testmode.active()
    try:
        pw = testmode.getpwnam(cfg.greeter_user)
    except KeyError:
        if drop:
            chan.send({"type": "failed", "text": f"no user {cfg.greeter_user}"})
            return 3
        import pwd
        pw = pwd.getpwuid(os.getuid())
    plan = session.privilege_plan(pw, allow_root=not drop)
    p = pam_mod.Pam(cfg.pam_service_greeter, plan.user, lambda style, text: None, lib=lib, libc=libc)
    opened = False
    try:
        p.set_item(pam_mod.PAM_TTY, f"/dev/{cfg.tty}")
        p.acct_mgmt()
        for k, v in session.pam_env_items(cfg.vt, cfg.seat, "wayland", "greeter").items():
            p.putenv(k, v)
        p.setcred(pam_mod.PAM_ESTABLISH_CRED)
        p.open_session()
        opened = True
        extra = {"PORTALS_LOGIN_SOCKET": cfg.socket,
                 "PORTALS_LOGIN_CONFIG": os.environ.get("PORTALS_LOGIN_CONFIG", config_mod.CONFIG_PATH),
                 "QT_QUICK_CONTROLS_STYLE": "Basic", "XDG_CURRENT_DESKTOP": "KDE",
                 **gpuquirks.cursor_env()}
        env = session.session_env(plan, p.getenvlist(), vt=cfg.vt, seat=cfg.seat,
                                  session_class="greeter", lang_env=session.read_locale(), extra=extra)
        if not drop:
            env = dict(os.environ, **{k: v for k, v in env.items() if k not in ("HOME", "PATH")})
        greeter = str(cfg.greeter)
        argv = cfg.command("compositor", greeter=greeter) or cfg.command("greeter")
        if argv and argv[0] == "dbus-run-session" and not shutil.which("dbus-run-session") \
                and "--" in argv:
            argv = argv[argv.index("--") + 1:]  # run the compositor without its own bus
        argv = _log_wrapper(cfg, "portals-login-greeter") + argv
        if not argv:
            chan.send({"type": "failed", "text": "no greeter command"})
            return 3
        try:
            proc = session.spawn(argv, env, plan, drop=drop)
        except OSError as e:
            chan.send({"type": "failed", "text": f"cannot start {argv[0]}: {e.strerror}"})
            return 3
        chan.send({"type": "started", "pid": proc.pid})
        t0 = time.monotonic()
        code = _wait_child(proc)
        chan.send({"type": "ended", "code": code, "seconds": round(time.monotonic() - t0, 1)})
        return 0
    except pam_mod.PamError as e:
        chan.send({"type": "failed", "text": str(e)})
        return 3
    finally:
        if opened:
            for fn in (p.close_session, lambda: p.setcred(pam_mod.PAM_DELETE_CRED)):
                try:
                    fn()
                except pam_mod.PamError:
                    pass
        p.end()


# ------------------------------------------------------------------ sign-in ---

def _looks_like_current_password(text):
    t = text.lower()
    return "current" in t or "old" in t or "(current)" in t


def run_login(cfg, chan, lib, libc=None):
    first = chan.read(30)
    if not first or first.get("type") != "auth" or not isinstance(first.get("user"), str):
        return 2
    user = first["user"]
    autologin = bool(first.get("autologin"))
    secret = bytearray(str(first.get("password", "")).encode("utf-8"))
    first["password"] = ""
    state = {"phase": "auth", "used": False, "old_used": False}

    def ask(style, text):
        chan.send({"type": "prompt", "echo": style == pam_mod.PAM_PROMPT_ECHO_ON, "text": text})
        reply = chan.read(cfg.prompt_timeout)
        if not reply or reply.get("type") != "response":
            return None
        answer = bytearray(str(reply.get("text", "")).encode("utf-8"))
        reply["text"] = ""
        return answer

    def conv(style, text):
        if style in (pam_mod.PAM_ERROR_MSG, pam_mod.PAM_TEXT_INFO):
            chan.send({"type": "message", "kind": "error" if style == pam_mod.PAM_ERROR_MSG else "info",
                       "text": text})
            return None
        if style == pam_mod.PAM_PROMPT_ECHO_OFF:
            if state["phase"] == "auth" and not state["used"] and not autologin:
                state["used"] = True
                return bytearray(secret)
            if (state["phase"] == "chauthtok" and not state["old_used"]
                    and _looks_like_current_password(text)):
                state["old_used"] = True
                return bytearray(secret)
            return ask(style, text)
        if style == pam_mod.PAM_PROMPT_ECHO_ON:
            if state["phase"] == "auth" and "login" in text.lower():
                return user
            return ask(style, text)
        return None

    service = cfg.pam_service_autologin if autologin else cfg.pam_service
    try:
        p = pam_mod.Pam(service, user, conv, lib=lib, libc=libc)
    except pam_mod.PamError as e:
        chan.send({"type": "auth_failed", "code": e.code, "text": pam_mod.friendly_error(e.code)})
        return 1
    opened = False
    try:
        try:
            p.set_item(pam_mod.PAM_TTY, f"/dev/{cfg.tty}")
            p.authenticate(0)  # accounts without a password are allowed (Install Portals option)
            try:
                p.acct_mgmt()
            except pam_mod.PamError as e:
                if e.code != pam_mod.PAM_NEW_AUTHTOK_REQD:
                    raise
                chan.send({"type": "message", "kind": "info",
                           "text": "Your password has expired. Choose a new one."})
                state["phase"] = "chauthtok"
                p.chauthtok(pam_mod.PAM_CHANGE_EXPIRED_AUTHTOK)
                state["phase"] = "auth"
        except pam_mod.PamError as e:
            chan.send({"type": "auth_failed", "code": e.code, "text": pam_mod.friendly_error(e.code)})
            return 1
        finally:
            secret[:] = b"\0" * len(secret)
        name = p.get_item(pam_mod.PAM_USER) or user
        drop = not testmode.active()
        try:
            pw = testmode.getpwnam(name)
            plan = session.privilege_plan(pw, allow_root=bool(cfg.allow_root))
        except (KeyError, PermissionError):
            chan.send({"type": "auth_failed", "code": pam_mod.PAM_PERM_DENIED,
                       "text": "This account can't sign in here."})
            return 1
        if os.path.basename(plan.shell) in ("nologin", "false"):
            chan.send({"type": "auth_failed", "code": pam_mod.PAM_PERM_DENIED,
                       "text": "This account can't sign in here."})
            return 1
        chan.send({"type": "auth_ok", "user": name})

        msg = chan.read(float(cfg.handover_timeout) + 30)
        if not msg or msg.get("type") != "start":
            return 1
        sessions = users.list_sessions(cfg.sessions_dir_list())
        sess = users.pick_session(sessions, config_mod.normalize_session(str(msg.get("session") or "")),
                                  config_mod.normalize_session(cfg.session))
        if sess is None:
            chan.send({"type": "failed", "text": "No desktop session is installed."})
            return 1
        for k, v in session.pam_env_items(cfg.vt, cfg.seat, "wayland", "user",
                                          sess.desktop_names.split(";")[0]).items():
            p.putenv(k, v)
        try:
            p.setcred(pam_mod.PAM_ESTABLISH_CRED)
            p.open_session()
            opened = True
        except pam_mod.PamError as e:
            chan.send({"type": "failed", "text": f"Couldn't start your session ({e.code})."})
            return 1
        pidfile = _write_pidfile(cfg)
        env = session.session_env(plan, p.getenvlist(), vt=cfg.vt, seat=cfg.seat,
                                  desktop_names=sess.desktop_names, session_id=sess.id,
                                  lang_env=session.read_locale(), extra=gpuquirks.cursor_env() or None)
        argv = session.session_argv(plan, sess.exec, bool(cfg.use_login_shell),
                                    _log_wrapper(cfg, f"portals-session-{plan.user}"))
        try:
            proc = session.spawn(argv, env, plan, drop=drop)
        except OSError as e:
            chan.send({"type": "failed", "text": f"Couldn't start {sess.name}: {e.strerror}"})
            return 1
        log(f"session {sess.id} for {plan.user} started (pid {proc.pid})")
        chan.send({"type": "started", "pid": proc.pid})
        t0 = time.monotonic()
        code = _wait_child(proc)
        log(f"session for {plan.user} ended ({code})")
        if pidfile:
            try:
                os.unlink(pidfile)
            except OSError:
                pass
        chan.send({"type": "ended", "code": code, "seconds": round(time.monotonic() - t0, 1)})
        return 0
    finally:
        secret[:] = b"\0" * len(secret)
        if opened:
            for fn in (p.close_session, lambda: p.setcred(pam_mod.PAM_DELETE_CRED)):
                try:
                    fn()
                except pam_mod.PamError:
                    pass
        p.end()


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    signal.signal(signal.SIGTERM, _on_term)
    signal.signal(signal.SIGHUP, signal.SIG_IGN)
    signal.signal(signal.SIGPIPE, signal.SIG_IGN)
    cfg = config_mod.load_config()
    chan = Channel()
    try:
        lib = load_pam_lib()
    except OSError as e:
        chan.send({"type": "failed", "text": f"PAM not available: {e}"})
        return 3
    if argv[:1] == ["--greeter"]:
        return run_greeter(cfg, chan, lib)
    return run_login(cfg, chan, lib)


if __name__ == "__main__":
    sys.exit(main())
