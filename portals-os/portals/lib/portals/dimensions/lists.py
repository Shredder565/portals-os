"""Filter lists: EasyList and EasyPrivacy, downloaded on first run and
refreshed every 4 days, cached in ~/.local/share/dimensions/lists.

Same rules as the Windows version (Program.cs): a download shorter than 10 KB is not a real list and
is ignored; writes are atomic; when offline the cached copies are kept.
The engine is rebuilt in a background thread and swapped in when ready.
"""
import os
import threading
import time
import urllib.request

from . import filters
from .logic import write_atomic

LISTS = (
    ("easylist.txt", "https://easylist.to/easylist/easylist.txt"),
    ("easyprivacy.txt", "https://easylist.to/easylist/easyprivacy.txt"),
)
REFRESH_SECONDS = 4 * 24 * 3600
MIN_SIZE = 10_000
TIMEOUT = 60
USER_AGENT = "Dimensions/1.0 (Portals; filter list update)"


def is_stale(path, now=None):
    now = time.time() if now is None else now
    try:
        return now - os.path.getmtime(path) >= REFRESH_SECONDS
    except OSError:
        return True


def fetch(url, timeout=TIMEOUT):
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    with urllib.request.urlopen(req, timeout=timeout) as r:  # noqa: S310 - fixed https URLs
        return r.read().decode("utf-8", errors="replace")


def build(list_dir, lists=LISTS):
    """Built-in rules plus every cached list."""
    def lines():
        yield from filters.BUILT_IN
        for name, _url in lists:
            p = os.path.join(list_dir, name)
            try:
                with open(p, encoding="utf-8", errors="replace") as f:
                    yield from f
            except OSError:
                pass
    return filters.FilterEngine.from_lines(lines())


def refresh(list_dir, lists=LISTS, fetcher=fetch, now=None):
    """Download stale lists; returns True when any file changed."""
    os.makedirs(list_dir, exist_ok=True)
    changed = False
    for name, url in lists:
        path = os.path.join(list_dir, name)
        if os.path.exists(path) and not is_stale(path, now):
            continue
        try:
            text = fetcher(url)
        except Exception:  # noqa: BLE001 - offline: keep whatever is cached
            continue
        if len(text) < MIN_SIZE:
            continue  # not a real list
        try:
            write_atomic(path, text)
            changed = True
        except OSError:
            pass
    return changed


class ListManager:
    """Holds the current engine; update() runs in a daemon thread."""

    def __init__(self, list_dir, lists=LISTS, fetcher=fetch, on_engine=None):
        self.list_dir = list_dir
        self.lists = lists
        self.fetcher = fetcher
        self.on_engine = on_engine
        self.engine = filters.FilterEngine.from_lines(filters.BUILT_IN)
        self.thread = None

    def _swap(self, engine):
        self.engine = engine        # a single assignment: readers see old or new
        if self.on_engine:
            self.on_engine(engine)

    def update(self):
        try:
            if any(os.path.exists(os.path.join(self.list_dir, n)) for n, _ in self.lists):
                self._swap(build(self.list_dir, self.lists))
            if refresh(self.list_dir, self.lists, self.fetcher):
                self._swap(build(self.list_dir, self.lists))
        except Exception:  # noqa: BLE001 - the built-in list keeps working
            pass

    def start(self):
        self.thread = threading.Thread(target=self.update, name="dimensions-lists", daemon=True)
        self.thread.start()
        return self.thread
