"""Command-line backends for the Settings pages, behind one injectable runner.

Every page talks to the system only through the functions here (run, which,
converse, the D-Bus and KConfig helpers), and these only through RUNNER.
Tests replace RUNNER with a fake that records the commands and answers them.

All functions block: pages call them from worker threads (ui.run_async).
"""
import json
import os
import re
import select
import shutil
import subprocess
import tempfile
import time

try:
    import pty
except ImportError:  # pragma: no cover - not on Linux
    pty = None


class CommandError(Exception):
    """A command failed; str() is a short, user-presentable message."""


class Missing(CommandError):
    def __init__(self, name):
        self.name = name
        super().__init__(f"{name} is not installed.")


class Result:
    __slots__ = ("rc", "out", "err")

    def __init__(self, rc=0, out="", err=""):
        self.rc, self.out, self.err = rc, out or "", err or ""

    @property
    def ok(self):
        return self.rc == 0

    def message(self):
        """The most useful line of the output, for an error message."""
        for text in (self.err, self.out):
            lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
            for ln in reversed(lines):
                if re.search(r"error|fail|not |cannot|can't|denied|invalid|unknown", ln, re.I):
                    return ln
            if lines:
                return lines[-1]
        return f"exit status {self.rc}"

    def __repr__(self):
        return f"Result({self.rc!r}, {self.out!r}, {self.err!r})"


PASSWORD_PROMPT = re.compile(r"(?i)password[^\n:]*:\s*$")


class Runner:
    """Runs real programs. Output is parsed, so the C locale (UTF-8) is used."""

    def env(self):
        env = dict(os.environ)
        env["LC_ALL"] = "C.UTF-8"
        env.pop("LANGUAGE", None)
        return env

    def which(self, name):
        return shutil.which(name)

    def run(self, argv, input=None, timeout=30):
        exe = self.which(argv[0])
        if not exe:
            raise Missing(argv[0])
        try:
            p = subprocess.run([exe] + list(argv[1:]), input=input, capture_output=True,
                               text=True, timeout=timeout, env=self.env(),
                               stdin=None if input is not None else subprocess.DEVNULL)
        except subprocess.TimeoutExpired:
            raise CommandError(f"{argv[0]} did not answer in time.") from None
        except OSError as e:
            raise CommandError(f"Could not run {argv[0]}: {e.strerror or e}") from None
        return Result(p.returncode, p.stdout, p.stderr)

    def converse(self, argv, answers, timeout=60, prompt=PASSWORD_PROMPT):
        """Run argv on a pseudo-terminal and type answers[i] at the i-th
        password prompt (programs like passwd only read secrets from a tty).

        More prompts than answers means the program did not accept them (it
        asks again): it is stopped and rc is non-zero. The answers are never
        in argv, and are scrubbed from the returned transcript."""
        if pty is None:
            raise CommandError("Pseudo-terminals are not available.")
        exe = self.which(argv[0])
        if not exe:
            raise Missing(argv[0])
        secrets = [a for a in answers if a]
        answers = list(answers)
        master, slave = pty.openpty()
        try:
            p = subprocess.Popen([exe] + list(argv[1:]), stdin=slave, stdout=slave,
                                 stderr=slave, start_new_session=True, close_fds=True,
                                 env=self.env())
        except OSError as e:
            os.close(master)
            os.close(slave)
            raise CommandError(f"Could not run {argv[0]}: {e.strerror or e}") from None
        os.close(slave)
        transcript, pending, refused = "", "", False
        deadline = time.monotonic() + timeout
        try:
            while True:
                left = deadline - time.monotonic()
                if left <= 0:
                    p.kill()
                    raise CommandError(f"{argv[0]} did not answer in time.")
                ready, _, _ = select.select([master], [], [], min(left, 0.25))
                if not ready:
                    if p.poll() is not None:
                        # Exited; whatever is left is read on the next round
                        # (or EIO says the terminal is closed).
                        ready, _, _ = select.select([master], [], [], 0.05)
                        if not ready:
                            break
                    continue
                try:
                    data = os.read(master, 4096)
                except OSError:
                    break
                if not data:
                    break
                text = data.decode("utf-8", "replace")
                transcript += text
                pending += text
                if prompt.search(pending):
                    pending = ""
                    if not answers:
                        refused = True
                        p.kill()
                        break
                    os.write(master, (answers.pop(0) + "\n").encode())
        finally:
            os.close(master)
        try:
            rc = p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            rc = p.wait()
        if refused and rc == 0:
            rc = 1
        for s in sorted(secrets, key=len, reverse=True):
            transcript = transcript.replace(s, "********")
        return Result(rc, transcript.replace("\r", ""), "")


RUNNER = Runner()


def which(name):
    return RUNNER.which(name)


def have(*names):
    return all(RUNNER.which(n) for n in names)


def run(argv, input=None, timeout=30):
    return RUNNER.run(list(argv), input=input, timeout=timeout)


def out(argv, input=None, timeout=30):
    """stdout of argv; CommandError if it fails."""
    r = run(argv, input=input, timeout=timeout)
    if not r.ok:
        raise CommandError(r.message())
    return r.out


def converse(argv, answers, timeout=60):
    return RUNNER.converse(list(argv), list(answers), timeout=timeout)


# ------------------------------------------------------------------ D-Bus ---
# busctl (systemd) is on every Portals system and gives typed JSON. "--" ends
# its options, so values such as -0.5 are not taken for options.

def _bus(bus):
    return "--system" if bus == "system" else "--user"


def dbus_get(dest, path, iface, prop, bus="session", timeout=5):
    """A D-Bus property's value; CommandError if unavailable."""
    data = json.loads(out(["busctl", _bus(bus), "-j", "get-property", dest, path, iface, prop],
                          timeout=timeout))
    return data.get("data")


def dbus_set(dest, path, iface, prop, sig, value, bus="session", timeout=5):
    if isinstance(value, bool):
        value = "true" if value else "false"
    out(["busctl", _bus(bus), "set-property", "--", dest, path, iface, prop, sig, str(value)],
        timeout=timeout)


def dbus_call(dest, path, iface, method, sig="", *args, bus="session", timeout=10):
    """Call a method; returns the list of reply values (may be empty)."""
    argv = ["busctl", _bus(bus), "-j", "call", "--", dest, path, iface, method]
    if sig:
        argv.append(sig)
        argv += [("true" if a else "false") if isinstance(a, bool) else str(a) for a in args]
    text = out(argv, timeout=timeout).strip()
    if not text:
        return []
    return json.loads(text).get("data") or []


def unvariant(v):
    """{'type': 's', 'data': x} -> x (busctl -j wraps variants this way)."""
    if isinstance(v, dict) and set(v) == {"type", "data"}:
        return v["data"]
    return v


def kwin_reconfigure():
    try:
        dbus_call("org.kde.KWin", "/KWin", "org.kde.KWin", "reconfigure")
        return True
    except CommandError:
        return False


# ---------------------------------------------------------------- KConfig ---

def _groups(groups):
    if isinstance(groups, str):
        groups = [groups]
    argv = []
    for g in groups:
        argv += ["--group", g]
    return argv


def kread(file, groups, key, default=""):
    """A KConfig value (as text), or default when unset or unreadable."""
    try:
        r = run(["kreadconfig6", "--file", file] + _groups(groups) +
                ["--key", key, "--default", str(default)], timeout=10)
    except CommandError:
        return str(default)
    if not r.ok:
        return str(default)
    return r.out.rstrip("\n")


def kread_bool(file, groups, key, default=False):
    v = kread(file, groups, key, "true" if default else "false").strip().lower()
    return v in ("true", "1", "yes", "on")


def kread_int(file, groups, key, default=0):
    try:
        return int(float(kread(file, groups, key, default).strip()))
    except ValueError:
        return default


def kwrite(file, groups, key, value):
    """Write a KConfig key and notify watchers (KWin, PowerDevil reload)."""
    argv = ["kwriteconfig6", "--file", file] + _groups(groups) + ["--key", key, "--notify"]
    if isinstance(value, bool):
        argv += ["--type", "bool", "true" if value else "false"]
    else:
        argv.append(str(value))
    out(argv, timeout=10)


# ------------------------------------------------------------------ misc ---

def nm_split(line):
    """Split a terse nmcli line on ':' (values escape ':' and '\\' with '\\')."""
    fields, cur, esc = [], [], False
    for ch in line:
        if esc:
            cur.append(ch)
            esc = False
        elif ch == "\\":
            esc = True
        elif ch == ":":
            fields.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
    fields.append("".join(cur))
    return fields


def secret_file(text):
    """A private temporary file holding text (for nmcli passwd-file).
    Callers must remove it. Kept in $XDG_RUNTIME_DIR (tmpfs) when there is one."""
    d = os.environ.get("XDG_RUNTIME_DIR")
    fd, path = tempfile.mkstemp(prefix="portals-", dir=d if d and os.path.isdir(d) else None)
    with os.fdopen(fd, "w") as f:
        f.write(text)
    return path
