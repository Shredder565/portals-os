"""Building and starting a session: environment, privilege drop, command.

Everything that decides *what* happens is a pure function (tested without
root); ``spawn`` does it, with the privilege drop done by subprocess in the
forked child (setgroups/initgroups -> setgid -> setuid, in that order) so no
Python code runs between fork and exec.
"""
import os
import subprocess
from dataclasses import dataclass

DEFAULT_PATH = "/usr/local/bin:/usr/bin:/bin:/usr/games"
POSIX_SHELLS = {"sh", "bash", "dash", "zsh", "ksh", "mksh", "ksh93", "posh", "yash"}

# Never let these come from PAM modules or the old environment.
IDENTITY = ("HOME", "USER", "LOGNAME", "SHELL")


@dataclass
class PrivilegePlan:
    uid: int
    gid: int
    groups: list
    home: str
    shell: str
    user: str

    def as_popen_kwargs(self):
        return {"user": self.uid, "group": self.gid, "extra_groups": list(self.groups)}


def privilege_plan(pw, getgrouplist=os.getgrouplist, allow_root=False):
    """The identity a session runs as (computed, not applied). ``pw`` is a
    pwd.struct_passwd-like object."""
    if pw.pw_uid == 0 and not allow_root:
        raise PermissionError("root may not sign in here")
    if pw.pw_uid < 0 or pw.pw_gid < 0:
        raise PermissionError("bad uid/gid")
    groups = sorted(set(getgrouplist(pw.pw_name, pw.pw_gid)))
    return PrivilegePlan(pw.pw_uid, pw.pw_gid, groups, pw.pw_dir or "/", pw.pw_shell or "/bin/sh",
                         pw.pw_name)


def session_env(plan, pam_env, *, vt, seat="seat0", session_type="wayland", session_class="user",
                desktop_names="", session_id="", lang_env=None, path=DEFAULT_PATH, extra=None):
    """The complete, clean environment of a session (nothing inherited from
    the daemon). PAM's variables (XDG_RUNTIME_DIR, XDG_SESSION_ID, locale
    from pam_env...) are added, identity variables always come from passwd."""
    env = {"PATH": path, "TERM": "linux", "LANG": "C.UTF-8"}
    if lang_env:
        env.update({k: v for k, v in lang_env.items() if k == "LANG" or k.startswith("LC_")})
    env.update({k: v for k, v in (pam_env or {}).items() if k not in IDENTITY})
    env.update({
        "HOME": plan.home, "USER": plan.user, "LOGNAME": plan.user, "SHELL": plan.shell,
        "XDG_SESSION_TYPE": session_type, "XDG_SESSION_CLASS": session_class,
        "XDG_SEAT": seat, "XDG_VTNR": str(vt),
    })
    if desktop_names:
        first = desktop_names.split(";")[0]
        env["XDG_CURRENT_DESKTOP"] = desktop_names.rstrip(";").replace(";", ":")
        env["XDG_SESSION_DESKTOP"] = first
    if session_id:
        env["DESKTOP_SESSION"] = session_id
    if "XDG_RUNTIME_DIR" not in env and plan.uid != os.getuid():
        env["XDG_RUNTIME_DIR"] = f"/run/user/{plan.uid}"
    if extra:
        env.update(extra)
    return env


def pam_env_items(vt, seat="seat0", session_type="wayland", session_class="user", desktop=""):
    """Variables put into PAM before pam_open_session, read by pam_systemd."""
    items = {"XDG_SESSION_TYPE": session_type, "XDG_SESSION_CLASS": session_class,
             "XDG_SEAT": seat, "XDG_VTNR": str(vt)}
    if desktop:
        items["XDG_SESSION_DESKTOP"] = desktop
    return items


def session_argv(plan, exec_argv, use_login_shell=True, log_wrapper=()):
    """The user's session command. Through the login shell (so ~/.profile
    is read, like a console login) when it is a POSIX shell, else /bin/sh."""
    argv = list(log_wrapper) + list(exec_argv)
    if not use_login_shell:
        return argv
    shell = plan.shell if os.path.basename(plan.shell) in POSIX_SHELLS else "/bin/sh"
    return [shell, "-l", "-c", 'exec "$@"', "portals-session"] + argv


def read_locale(path="/etc/default/locale"):
    out = {}
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.strip()
                if "=" in line and not line.startswith("#"):
                    k, v = line.split("=", 1)
                    out[k.strip()] = v.strip().strip('"').strip("'")
    except OSError:
        pass
    return out


def spawn(argv, env, plan, *, drop=True, cwd=None):
    """Start the session process in its own process group/session."""
    kwargs = dict(env=env, cwd=cwd or plan.home, start_new_session=True, close_fds=True,
                  stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if drop:
        kwargs.update(plan.as_popen_kwargs())
    try:
        return subprocess.Popen(argv, **kwargs)
    except OSError:
        # e.g. the home folder is not reachable for root (NFS root squash):
        # start in / instead; the login shell still knows $HOME.
        if kwargs["cwd"] == "/":
            raise
        kwargs["cwd"] = "/"
        return subprocess.Popen(argv, **kwargs)
