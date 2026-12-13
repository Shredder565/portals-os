"""Settings of the sign-in screen: /etc/portals/login.conf.

The file is a list of ``key = value`` lines (``#`` comments, an optional
``[login]`` header). A broken file must never stop people from signing in, so
every bad line or value is skipped with a warning and the default is kept.

Automatic sign-in (``decide_autologin``) comes, in this order, from:
  1. ``autologin_user`` in login.conf (``autologin_user = -`` switches it off),
  2. SDDM's own ``[Autologin] User=`` (/etc/sddm.conf, /etc/sddm.conf.d/*.conf),
     so the Install Portals option and live-config keep working unchanged,
  3. the live system's kernel command line (``boot=live ... username=NAME``).
It happens at most once per boot; after signing out the greeter is shown.
"""
import configparser
import glob
import os
import shlex

CONFIG_PATH = "/etc/portals/login.conf"

# The greeter compositor is configured in exactly one place (here / the
# ``compositor`` key); ``{greeter}`` is replaced by the greeter command.
# Empty compositor = run the greeter directly (tests, nested debugging).
DEFAULT_COMPOSITOR = ("dbus-run-session -- kwin_wayland --drm --no-lockscreen "
                      "--no-global-shortcuts --locale1 --exit-with-session={greeter}")

DEFAULTS = {
    "autologin_user": "",
    "autologin_session": "",
    "session": "plasma",
    "import_sddm_autologin": True,
    "live_autologin": True,
    "vt": 1,
    "seat": "seat0",
    "greeter_user": "portals-login",
    "compositor": DEFAULT_COMPOSITOR,
    "greeter": "/usr/libexec/portals-login-greeter",
    "theme": "/usr/share/portals/login/greeter",
    "background": "",
    "accent": "",
    "clock24h": "",
    "sessions_dirs": "/usr/share/wayland-sessions",
    "socket": "/run/portals-login/greeter.sock",
    "state_dir": "/var/lib/portals/login",  # root-only; NOT the greeter user's home
    "run_dir": "/run/portals-login",
    "pam_service": "portals-login",
    "pam_service_greeter": "portals-login-greeter",
    "pam_service_autologin": "portals-login-autologin",
    "fail_delay": 2.0,
    "allow_root": False,
    "hide_users": "",
    "show_user_list": True,
    "use_login_shell": True,
    "session_log": "journal",
    "greeter_failures": 3,
    "greeter_failure_window": 60,
    "greeter_connect_timeout": 90,
    "greeter_software_render": "auto",
    "text_login": "/sbin/agetty --noclear {tty} linux",
    "poweroff_command": "systemctl poweroff",
    "reboot_command": "systemctl reboot",
    "suspend_command": "systemctl suspend",
    "prompt_timeout": 180,
    "handover_timeout": 10,
}

_ALIASES = {"plasma-wayland": "plasma", "plasmawayland": "plasma"}


class Config(dict):
    """dict of settings plus the warnings met while reading them."""

    def __init__(self, *a, **kw):
        super().__init__(*a, **kw)
        self.warnings = []

    def __getattr__(self, name):
        try:
            return self[name]
        except KeyError:
            raise AttributeError(name) from None

    def command(self, key, **subst):
        """A command setting as an argv list (shell-like quoting, {x} filled)."""
        text = str(self.get(key) or "").strip()
        if not text:
            return []
        try:
            argv = shlex.split(text)
        except ValueError:
            return []
        return [a.format(**subst) if "{" in a else a for a in argv]

    @property
    def tty(self):
        return f"tty{int(self['vt'])}"

    def sessions_dir_list(self):
        return [d for d in str(self["sessions_dirs"]).split(":") if d]

    def hidden_users(self):
        return {u.strip() for u in str(self["hide_users"]).split(",") if u.strip()}


def _bool(text):
    t = text.strip().lower()
    if t in ("1", "yes", "true", "on"):
        return True
    if t in ("0", "no", "false", "off"):
        return False
    raise ValueError(f"not a yes/no value: {text!r}")


def parse_config(text, base=None):
    """Parse login.conf text. Never raises: bad lines become warnings."""
    cfg = Config(DEFAULTS if base is None else base)
    for n, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith(("#", ";")):
            continue
        if line.startswith("[") and line.endswith("]"):
            continue
        if "=" not in line:
            cfg.warnings.append(f"line {n}: expected key = value")
            continue
        key, value = (s.strip() for s in line.split("=", 1))
        key = key.lower().replace("-", "_")
        if len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'":
            value = value[1:-1]
        if key not in DEFAULTS:
            cfg.warnings.append(f"line {n}: unknown setting {key!r}")
            continue
        kind = type(DEFAULTS[key])
        try:
            if kind is bool:
                cfg[key] = _bool(value)
            elif kind is int:
                cfg[key] = int(value)
            elif kind is float:
                cfg[key] = float(value)
            else:
                cfg[key] = value
        except ValueError as e:
            cfg.warnings.append(f"line {n}: {key}: {e}")
    if not 1 <= int(cfg["vt"]) <= 63:
        cfg.warnings.append(f"vt {cfg['vt']} out of range, using 1")
        cfg["vt"] = 1
    cfg["fail_delay"] = max(0.0, min(30.0, float(cfg["fail_delay"])))
    return cfg


def load_config(path=None):
    path = path or os.environ.get("PORTALS_LOGIN_CONFIG") or CONFIG_PATH
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
    except FileNotFoundError:
        return Config(DEFAULTS)
    except OSError as e:
        cfg = Config(DEFAULTS)
        cfg.warnings.append(f"cannot read {path}: {e}")
        return cfg
    return parse_config(text)


def normalize_session(name):
    name = (name or "").strip()
    if name.endswith(".desktop"):
        name = name[:-len(".desktop")]
    return _ALIASES.get(name, name)


# ------------------------------------------------------------- autologin ---

def sddm_autologin(paths=None):
    """(user, session) from SDDM's [Autologin] section, later files win."""
    if paths is None:
        paths = ["/etc/sddm.conf"] + sorted(glob.glob("/etc/sddm.conf.d/*.conf"))
    user = session = ""
    for p in paths:
        cp = configparser.ConfigParser(interpolation=None, strict=False)
        try:
            with open(p, encoding="utf-8", errors="replace") as f:
                cp.read_string(f.read(), source=p)
        except (OSError, configparser.Error):
            continue
        if cp.has_section("Autologin"):
            sec = cp["Autologin"]
            if "User" in sec:
                user = sec.get("User", "").strip()
            if "Session" in sec:
                session = sec.get("Session", "").strip()
    return user, normalize_session(session)


def live_autologin(cmdline):
    """The live user (live-config's username=) on a live boot, else ''."""
    words = cmdline.split()
    if "boot=live" not in words:
        return ""
    if "noautologin" in words or "live-config.noautologin" in words:
        return ""
    user = "user"  # live-config's default
    for w in words:
        for prefix in ("username=", "live-config.username="):
            if w.startswith(prefix):
                user = w[len(prefix):]
    return user


def read_cmdline(path="/proc/cmdline"):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def decide_autologin(cfg, cmdline="", sddm=("", ""), user_ok=None, done=False):
    """Return (user, session, source) to sign in automatically, or None.

    ``user_ok(name)`` says whether the account may sign in (exists, not
    root unless allowed); ``done`` = automatic sign-in already happened
    this boot (then never again: a crashing session must not loop).
    """
    if done:
        return None
    configured = str(cfg.get("autologin_user") or "").strip()
    session = normalize_session(cfg.get("autologin_session") or "")
    if configured == "-":
        return None
    candidates = []
    if configured:
        candidates.append((configured, session, "login.conf"))
    if cfg.get("import_sddm_autologin") and sddm and sddm[0]:
        candidates.append((sddm[0], session or sddm[1], "sddm"))
    if cfg.get("live_autologin"):
        live = live_autologin(cmdline)
        if live:
            candidates.append((live, session, "live"))
    for user, sess, source in candidates:
        if user_ok is not None and not user_ok(user):
            continue
        return user, sess or normalize_session(cfg.get("session")), source
    return None
