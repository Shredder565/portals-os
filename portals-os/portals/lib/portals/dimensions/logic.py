"""Dimensions: the parts without Qt (address bar, HTTPS upgrade, Shields,
where data lives). Ported from the Windows version's BrowserForm.cs and Program.cs."""
import ipaddress
import os
import tempfile
import urllib.parse

APP_NAME = "Dimensions"
DESKTOP_ID = "portals-dimensions"
SEARCH_URL = "https://search.brave.com/search?q="   # App.SearchUrl of the Windows version


# -------------------------------------------------------------------- paths ---

def data_dir(env=None):
    """~/.local/share/dimensions (profile, filter lists, Shields, extensions)."""
    env = os.environ if env is None else env
    base = env.get("XDG_DATA_HOME") or os.path.join(env.get("HOME") or os.path.expanduser("~"),
                                                    ".local", "share")
    return os.path.join(base, "dimensions")


def cache_dir(env=None):
    env = os.environ if env is None else env
    base = env.get("XDG_CACHE_HOME") or os.path.join(env.get("HOME") or os.path.expanduser("~"), ".cache")
    return os.path.join(base, "dimensions")


def downloads_dir(env=None):
    """The user's Downloads folder (xdg-user-dirs), else ~/Downloads."""
    env = os.environ if env is None else env
    home = env.get("HOME") or os.path.expanduser("~")
    conf = os.path.join(env.get("XDG_CONFIG_HOME") or os.path.join(home, ".config"), "user-dirs.dirs")
    try:
        with open(conf, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line.startswith("XDG_DOWNLOAD_DIR="):
                    val = line.split("=", 1)[1].strip().strip('"').replace("$HOME", home)
                    if val and os.path.isabs(val) and os.path.normpath(val) != os.path.normpath(home):
                        return val
    except OSError:
        pass
    return os.path.join(home, "Downloads")


def write_atomic(path, text):
    """Write a text file so readers never see half of it."""
    d = os.path.dirname(path) or "."
    os.makedirs(d, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix=os.path.basename(path) + ".", suffix=".tmp", dir=d)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
        os.replace(tmp, path)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


# -------------------------------------------------------------- address bar ---

def search_url(text):
    return SEARCH_URL + urllib.parse.quote(text, safe="-_.~")


def address_to_url(text):
    """What the address bar loads for the typed text (Go() in BrowserForm.cs), or
    None for nothing. A bare host name ("example.com") is given as http://
    so the HTTPS upgrade below tries https:// first and asks before falling
    back (the Windows version loads https:// straight away, with no fallback)."""
    text = text.strip()
    if not text:
        return None
    low = text.lower()
    if "://" in text or low.startswith("about:"):
        return text
    if " " not in text and low.startswith("localhost"):
        return "http://" + text
    if " " not in text and "." in text:
        return "http://" + text
    return search_url(text)


def _host_is_ip(host):
    try:
        ipaddress.ip_address(host.strip("[]"))
        return True
    except ValueError:
        return False


def _is_loopback(host):
    h = host.strip("[]").lower()
    if h == "localhost" or h.endswith(".localhost"):
        return True
    try:
        return ipaddress.ip_address(h).is_loopback
    except ValueError:
        return False


# Addresses that are files to keep, not pages to show
DOWNLOAD_SUFFIXES = (".exe", ".msi", ".msix", ".zip", ".7z", ".rar", ".cab", ".iso", ".img", ".gz", ".xz", ".bz2", ".zst", ".tgz", ".deb",
                     ".rpm", ".apk", ".jar", ".dmg", ".appimage", ".bin", ".torrent", ".doc", ".docx", ".xls", ".xlsx", ".ppt", ".pptx")


def download_name(url):
    """The file's name if the address looks like a file to download, else ""."""
    name = urllib.parse.unquote(urllib.parse.urlsplit(url).path.rsplit("/", 1)[-1])
    name = "".join(c for c in name if c.isprintable())
    return name[-80:] if name.lower().endswith(DOWNLOAD_SUFFIXES) else ""


def upgrade_target(url, http_allowed=()):
    """The https:// address to try first for a plain http:// one, or None.
    Same test as BrowserForm.cs: http, default port, not loopback, a DNS name with
    a dot, and not a host the user agreed to load insecurely this run."""
    try:
        u = urllib.parse.urlsplit(url)
        port = u.port
    except ValueError:
        return None
    if u.scheme.lower() != "http":
        return None
    host = (u.hostname or "").lower()
    if not host or port not in (None, 80):
        return None
    if _is_loopback(host) or _host_is_ip(host) or "." not in host:
        return None
    if host in {h.lower() for h in http_allowed}:
        return None
    netloc = u.netloc.rsplit("@", 1)
    hostport = netloc[-1]
    if port is not None:
        hostport = hostport.rsplit(":", 1)[0]
    userinfo = netloc[0] + "@" if len(netloc) == 2 else ""
    return urllib.parse.urlunsplit(("https", userinfo + hostport, u.path or "/", u.query, u.fragment))


def host_of(url):
    try:
        return (urllib.parse.urlsplit(url).hostname or "").lower()
    except ValueError:
        return ""


def shorten(title, limit=28):
    """Tab caption (Shorten in BrowserForm.cs)."""
    if not title or not title.strip():
        return "New tab"
    return title if len(title) <= limit else title[:limit - 1] + "…"


# ------------------------------------------------------------------ Shields ---

class Shields:
    """Sites where the user switched blocking off; saved in shields-off.txt."""

    def __init__(self, path):
        self.path = path
        self.off = set()
        self.load()

    def load(self):
        self.off = set()
        try:
            with open(self.path, encoding="utf-8") as f:
                for line in f:
                    line = line.strip().lower()
                    if line:
                        self.off.add(line)
        except OSError:
            pass

    def save(self):
        try:
            write_atomic(self.path, "".join(h + "\n" for h in sorted(self.off)))
        except OSError:
            pass

    def is_off(self, host):
        return bool(host) and host.lower() in self.off

    def toggle(self, host):
        """Switch blocking for host; returns True when Shields are now on."""
        host = (host or "").lower()
        if not host:
            return True
        if host in self.off:
            self.off.discard(host)
            on = True
        else:
            self.off.add(host)
            on = False
        self.save()
        return on
