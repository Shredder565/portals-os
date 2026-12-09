"""A child process on a pseudo-terminal (no Qt here)."""
import errno
import fcntl
import os
import pwd
import shutil
import signal
import struct
import termios
import warnings


def default_shell():
    shell = os.environ.get("SHELL")
    if not shell or not os.access(shell, os.X_OK):
        try:
            shell = pwd.getpwuid(os.getuid()).pw_shell
        except KeyError:
            shell = ""
    if not shell or not os.access(shell, os.X_OK):
        shell = "/bin/bash" if os.access("/bin/bash", os.X_OK) else "/bin/sh"
    return shell


def shell_command():
    return [default_shell(), "-l"]


def command_from_args(args):
    """-e CMD [ARGS]: one argument with spaces that is not a program is run by
    the shell (as xterm does)."""
    args = list(args)
    if len(args) == 1 and " " in args[0].strip() and not shutil.which(args[0]):
        return ["/bin/sh", "-c", args[0]]
    return args


def child_env(extra=None):
    env = dict(os.environ)
    for k in ("LINES", "COLUMNS", "TERMCAP", "DESKTOP_STARTUP_ID", "XDG_ACTIVATION_TOKEN"):
        env.pop(k, None)
    env.update({"TERM": "xterm-256color", "COLORTERM": "truecolor",
                "TERM_PROGRAM": "portals-terminal"})
    if extra:
        env.update(extra)
    return env


def _winsize(rows, cols, xpix=0, ypix=0):
    return struct.pack("HHHH", rows, cols, xpix, ypix)


class PtyProcess:
    def __init__(self, argv, cwd=None, env=None, rows=24, cols=80):
        self.argv = list(argv)
        self.pid = 0
        self.fd = -1
        self.exit_status = None     # set by poll(): exit code, or 128+signal
        self.is_shell = True        # False for `-e CMD`: then the child itself is "a job"
        cwd = cwd if cwd and os.path.isdir(cwd) else os.path.expanduser("~")
        env = env if env is not None else child_env()
        env["PWD"] = cwd
        prog = self.argv[0]
        path = prog if "/" in prog else (shutil.which(prog, path=env.get("PATH")) or prog)
        size = _winsize(rows, cols)
        err = f"portals terminal: cannot run {prog}\r\n".encode()
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", DeprecationWarning)   # fork with threads
            pid, fd = os.forkpty()
        if pid == 0:                     # child: only async-safe-ish work, then exec
            try:
                try:
                    fcntl.ioctl(0, termios.TIOCSWINSZ, size)
                except OSError:
                    pass
                try:
                    os.chdir(cwd)
                except OSError:
                    pass
                for s in (signal.SIGINT, signal.SIGQUIT, signal.SIGTERM, signal.SIGPIPE,
                          signal.SIGCHLD, signal.SIGHUP, signal.SIGTSTP, signal.SIGTTIN,
                          signal.SIGTTOU):
                    signal.signal(s, signal.SIG_DFL)
                os.execve(path, self.argv, env)
            except BaseException:  # noqa: BLE001
                try:
                    os.write(2, err)
                finally:
                    os._exit(127)
        self.pid, self.fd = pid, fd
        os.set_blocking(fd, False)
        try:
            flags = fcntl.fcntl(fd, fcntl.F_GETFD)
            fcntl.fcntl(fd, fcntl.F_SETFD, flags | fcntl.FD_CLOEXEC)
        except OSError:
            pass

    # ------------------------------------------------------------------ io ---
    def read(self, size=4096):
        """bytes; b"" at end of output (the terminal is closed); None if
        nothing is available now."""
        if self.fd < 0:
            return b""
        try:
            return os.read(self.fd, size)
        except BlockingIOError:
            return None
        except OSError as e:
            if e.errno == errno.EINTR:
                return None
            return b""                   # EIO: every process left the terminal

    def write(self, data):
        """Write what the pty takes now; returns the number of bytes written."""
        if self.fd < 0:
            return len(data)
        try:
            return os.write(self.fd, data)
        except BlockingIOError:
            return 0
        except OSError:
            return len(data)

    def resize(self, rows, cols):
        if self.fd < 0:
            return
        try:
            fcntl.ioctl(self.fd, termios.TIOCSWINSZ, _winsize(rows, cols))
        except OSError:
            pass
        # The kernel sends SIGWINCH to the foreground group itself.

    # ----------------------------------------------------------- process ---
    def poll(self):
        """Exit status if the child has ended, else None."""
        if self.exit_status is None and self.pid:
            try:
                pid, status = os.waitpid(self.pid, os.WNOHANG)
            except ChildProcessError:
                self.exit_status = 0
                return 0
            if pid == self.pid:
                if os.WIFSIGNALED(status):
                    self.exit_status = 128 + os.WTERMSIG(status)
                else:
                    self.exit_status = os.waitstatus_to_exitcode(status)
        return self.exit_status

    @property
    def alive(self):
        return self.poll() is None

    def foreground_pid(self):
        if self.fd < 0:
            return 0
        try:
            return os.tcgetpgrp(self.fd)
        except OSError:
            return 0

    def has_running_job(self):
        """True when something other than the shell runs in the foreground
        (or the child itself is not a shell)."""
        if not self.alive:
            return False
        if not self.is_shell:
            return True
        fg = self.foreground_pid()
        return bool(fg) and fg != self.pid

    def process_name(self, pid=None):
        pid = pid or self.foreground_pid() or self.pid
        try:
            with open(f"/proc/{pid}/comm", encoding="utf-8", errors="replace") as f:
                return f.read().strip()
        except OSError:
            return os.path.basename(self.argv[0])

    def cwd(self):
        for pid in (self.foreground_pid(), self.pid):
            if pid:
                try:
                    return os.readlink(f"/proc/{pid}/cwd")
                except OSError:
                    continue
        return ""

    def close(self, kill=True):
        if kill and self.pid and self.exit_status is None:
            for sig in (signal.SIGHUP, signal.SIGCONT):
                try:
                    os.killpg(self.pid, sig)
                except OSError:
                    try:
                        os.kill(self.pid, sig)
                    except OSError:
                        pass
        if self.fd >= 0:
            try:
                os.close(self.fd)
            except OSError:
                pass
            self.fd = -1
        if self.poll() is None:
            _ORPHANS.append(self)


_ORPHANS = []


def reap_orphans():
    """waitpid() closed children that had not ended yet (no zombies)."""
    _ORPHANS[:] = [p for p in _ORPHANS if p.poll() is None]
    return len(_ORPHANS)
