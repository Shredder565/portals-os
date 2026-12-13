"""Models for the Start menu (MenuView.qml, copied from org.portals.start).

They have the names, roles and invokables of Plasma's kicker models that
MenuView.qml uses (RootModel, the favorites model, RunnerModel,
RecentUsageModel, SessionManagement), backed by portals.shell.desktop_entries
instead of KService / KRunner / KActivities.
"""
import os
import pwd
import time
import xml.etree.ElementTree as ET
from urllib.parse import unquote, urlsplit

from PySide6.QtCore import (QAbstractListModel, QByteArray, QModelIndex, QObject, Property, Qt,
                            Signal, Slot)

from . import power

ROLES = ["display", "decoration", "description", "group", "favoriteId", "url", "hasActionList",
         "actionList"]
ROLE_IDS = {name: int(Qt.UserRole) + 1 + i for i, name in enumerate(ROLES)}
ROLE_IDS["display"] = int(Qt.DisplayRole)
ROLE_IDS["decoration"] = int(Qt.DecorationRole)
ROLE_BY_ID = {v: k for k, v in ROLE_IDS.items()}

# `portals settings PAGE` pages, offered in search like Windows does
SETTINGS_PAGES = [
    ("display", "Display", "video-display", "brightness resolution screen night light"),
    ("sound", "Sound", "audio-speakers", "volume speakers microphone audio"),
    ("network", "Network & internet", "network-wireless", "wifi wi-fi ethernet internet vpn"),
    ("bluetooth", "Bluetooth & devices", "preferences-system-bluetooth", "bluetooth devices"),
    ("mouse", "Mouse", "input-mouse", "mouse touchpad pointer"),
    ("power", "Power & battery", "battery", "power battery sleep energy"),
    ("accounts", "Accounts", "system-users", "accounts user password picture"),
    ("time", "Time & language", "preferences-system-time", "time date clock language region"),
    ("appearance", "Personalization", "preferences-desktop-theme", "theme dark light colours wallpaper"),
    ("apps", "Apps", "applications-other", "apps programs uninstall"),
    ("defaults", "Default apps", "preferences-desktop-default-applications", "default browser open with"),
    ("updates", "Windows Update", "system-software-update", "updates update upgrade"),
    ("about", "About", "help-about", "about system version computer name"),
]


class ListModel(QAbstractListModel):
    """Rows are dicts with the ROLES keys plus private "_*" keys."""
    countChanged = Signal()

    def __init__(self, description="", parent=None):
        super().__init__(parent)
        self._rows = []
        self._description = description
        self.on_trigger = None          # fn(row dict, actionId) -> bool (close Start)

    def roleNames(self):
        return {rid: QByteArray(name.encode()) for name, rid in ROLE_IDS.items()}

    def rowCount(self, parent=QModelIndex()):
        return 0 if parent.isValid() else len(self._rows)

    def data(self, index, role=Qt.DisplayRole):
        if not index.isValid() or not 0 <= index.row() < len(self._rows):
            return None
        name = ROLE_BY_ID.get(int(role))
        return self._rows[index.row()].get(name) if name else None

    def set_rows(self, rows):
        self.beginResetModel()
        self._rows = list(rows)
        self.endResetModel()
        self.countChanged.emit()

    def rows(self):
        return list(self._rows)

    count = Property(int, lambda self: len(self._rows), notify=countChanged)
    description = Property(str, lambda self: self._description, constant=True)

    @Slot(int, str, "QVariant", result=bool)
    def trigger(self, row, action_id, argument=None):
        if not 0 <= row < len(self._rows) or self.on_trigger is None:
            return False
        return bool(self.on_trigger(self._rows[row], action_id or ""))

    @Slot(int, result=QObject)
    def modelForRow(self, row):
        return None

    @Slot(int, result=str)
    def labelForRow(self, row):
        return self._rows[row].get("display", "") if 0 <= row < len(self._rows) else ""

    @Slot()
    def refresh(self):
        pass


def app_row(entry, group="", pinned_in_taskbar=None):
    actions = []
    if pinned_in_taskbar is not None and not pinned_in_taskbar(entry.id):
        actions.append({"text": "Pin to taskbar", "icon": "pin", "actionId": "addToTaskManager"})
    return {"display": entry.name, "decoration": entry.icon or "application-x-executable",
            "description": entry.generic_name or entry.comment, "group": group or entry.name,
            "favoriteId": entry.id, "url": "applications:" + entry.id,
            "hasActionList": bool(actions), "actionList": actions, "_kind": "app", "_entry": entry}


class FavoritesModel(ListModel):
    """Pinned apps of Start (config: start.favorites)."""

    def __init__(self, index, config, parent=None):
        super().__init__("KICKER_FAVORITES_MODEL", parent)
        self.apps_index = index
        self.config = config
        self.pinned_in_taskbar = None
        self.reload()

    def reload(self):
        rows = []
        for fid in self.config.start_favorites:
            e = self.apps_index.get(fid)
            if e is not None:
                rows.append(app_row(e, pinned_in_taskbar=self.pinned_in_taskbar))
        self.set_rows(rows)

    def _ids(self):
        return [r["favoriteId"] for r in self._rows]

    @Slot(str, result=bool)
    def isFavorite(self, fid):
        return fid in self.config.start_favorites

    @Slot(str)
    @Slot(str, int)
    def addFavorite(self, fid, index=-1):
        favs = self.config.start_favorites
        if fid in favs or self.apps_index.get(fid) is None:
            return
        if index is None or index < 0 or index > len(favs):
            favs.append(fid)
        else:
            favs.insert(index, fid)
        self.config.start_favorites = favs
        self.reload()

    @Slot(str)
    def removeFavorite(self, fid):
        favs = [f for f in self.config.start_favorites if f != fid]
        self.config.start_favorites = favs
        self.reload()

    @Slot(int, int)
    def moveRow(self, src, dst):
        favs = self.config.start_favorites
        if 0 <= src < len(favs) and 0 <= dst < len(favs):
            favs.insert(dst, favs.pop(src))
            self.config.start_favorites = favs
            self.reload()


class AllAppsModel(ListModel):
    def __init__(self, index, parent=None):
        super().__init__("KICKER_ALL_MODEL", parent)
        self.apps_index = index
        self.pinned_in_taskbar = None
        self.reload()

    def reload(self):
        rows = []
        for e in self.apps_index.visible():
            first = e.name[:1].upper()
            rows.append(app_row(e, group=first if first.isalpha() else "#",
                                pinned_in_taskbar=self.pinned_in_taskbar))
        self.set_rows(rows)


class RootModel(QObject):
    """count / modelForRow(1) = all apps, favoritesModel, refresh()."""
    refreshed = Signal()
    countChanged = Signal()

    def __init__(self, favorites, all_apps, parent=None):
        super().__init__(parent)
        self._fav = favorites
        self._all = all_apps
        self._placeholder = ListModel("KICKER_FAVORITES_MODEL", self)

    count = Property(int, lambda self: 2, notify=countChanged)
    favoritesModel = Property(QObject, lambda self: self._fav, constant=True)

    @Slot(int, result=QObject)
    def modelForRow(self, row):
        return self._placeholder if row == 0 else (self._all if row == 1 else None)

    @Slot(int, result=str)
    def labelForRow(self, row):
        return {0: "Favorites", 1: "All Applications"}.get(row, "")

    @Slot()
    def refresh(self):
        self.refreshed.emit()


def search_rows(index, query, pinned_in_taskbar=None, limit=30):
    rows = [app_row(e, group="Apps", pinned_in_taskbar=pinned_in_taskbar) for e in index.search(query, limit)]
    q = query.strip().casefold()
    if q:
        for page, title, icon, words in SETTINGS_PAGES:
            if title.casefold().startswith(q) or any(w.startswith(q) for w in words.split()) \
                    or (len(q) >= 3 and q in title.casefold()):
                rows.append({"display": title, "decoration": icon, "description": "Settings",
                             "group": "Settings", "favoriteId": "", "url": "", "hasActionList": False,
                             "actionList": [], "_kind": "settings", "_page": page})
    return rows


class RunnerModel(QObject):
    """query in, one merged matches model out (kicker RunnerModel, mergeResults)."""
    queryChanged = Signal()
    countChanged = Signal()
    requestUpdateQuery = Signal(str)
    queryFinished = Signal()

    def __init__(self, index, parent=None):
        super().__init__(parent)
        self.apps_index = index
        self._query = ""
        self.matches = ListModel("Search results", self)
        self.pinned_in_taskbar = None

    def _get_query(self):
        return self._query

    def _set_query(self, q):
        if q == self._query:
            return
        self._query = q
        self.matches.set_rows(search_rows(self.apps_index, q, self.pinned_in_taskbar) if q.strip() else [])
        self.queryChanged.emit()
        self.countChanged.emit()
        self.queryFinished.emit()

    query = Property(str, _get_query, _set_query, notify=queryChanged)
    count = Property(int, lambda self: 1 if self.matches.rowCount() else 0, notify=countChanged)

    @Slot(int, result=QObject)
    def modelForRow(self, row):
        return self.matches if row == 0 else None


# ------------------------------------------------------------------- recent

def recent_files(path=None, limit=6, now=None):
    """Most recently used files from recently-used.xbel (GTK/Qt apps,
    LibreOffice, Firefox downloads...): [(path, modified epoch, mime)]."""
    path = path or os.path.join(os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share"),
                                "recently-used.xbel")
    try:
        root = ET.parse(path).getroot()
    except (OSError, ET.ParseError):
        return []
    out = []
    for b in root.iter("bookmark"):
        href = b.get("href", "")
        if not href.startswith("file://"):
            continue
        p = unquote(urlsplit(href).path)
        if not os.path.isfile(p):
            continue
        stamp = b.get("visited") or b.get("modified") or b.get("added") or ""
        t = _parse_iso(stamp)
        mime = ""
        for el in b.iter():
            if el.tag.endswith("mime-type"):
                mime = el.get("type", "")
        out.append((p, t, mime))
    out.sort(key=lambda x: -x[1])
    seen, res = set(), []
    for p, t, m in out:
        if p not in seen:
            seen.add(p)
            res.append((p, t, m))
    return res[:limit]


def _parse_iso(s):
    from datetime import datetime, timezone
    try:
        d = datetime.fromisoformat(s.strip().replace("Z", "+00:00"))
    except ValueError:
        return 0
    if d.tzinfo is None:
        d = d.replace(tzinfo=timezone.utc)
    return d.timestamp()


def relative_day(t, now=None):
    now = time.time() if now is None else now
    lt, ln = time.localtime(t), time.localtime(now)
    days = (time.mktime((ln.tm_year, ln.tm_mon, ln.tm_mday, 0, 0, 0, 0, 0, -1)) -
            time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday, 0, 0, 0, 0, 0, -1))) / 86400
    days = round(days)
    if days <= 0:
        return time.strftime("Today at %H:%M", lt)
    if days == 1:
        return time.strftime("Yesterday at %H:%M", lt)
    if days < 7:
        return time.strftime("%A", lt)
    if days < 14:
        return "Last week"
    return time.strftime("%b %d", lt).replace(" 0", " ")


class RecentModel(ListModel):
    def __init__(self, parent=None, path=None):
        super().__init__("Recent", parent)
        self.path = path
        self.reload()

    def reload(self):
        from PySide6.QtCore import QMimeDatabase
        db = QMimeDatabase()
        rows = []
        for p, t, mime in recent_files(self.path):
            mt = db.mimeTypeForName(mime) if mime else db.mimeTypeForFile(p)
            rows.append({"display": os.path.basename(p), "description": relative_day(t),
                         "decoration": mt.iconName() or "text-x-generic", "group": "", "favoriteId": "",
                         "url": "file://" + p, "hasActionList": False, "actionList": [],
                         "_kind": "file", "_path": p})
        self.set_rows(rows)


# ------------------------------------------------------------------ session

class Session(QObject):
    """SessionManagement stand-in (canX properties, lock(), suspend() ...)."""
    changed = Signal()

    def __init__(self, parent=None, can=power.can, run=power.run):
        super().__init__(parent)
        self._can = can
        self._run = run
        self._cache = {}
        self.last_action = ""

    def _c(self, action):
        if action not in self._cache:
            self._cache[action] = bool(self._can(action))
        return self._cache[action]

    canLock = Property(bool, lambda self: self._c("lock"), notify=changed)
    canLogout = Property(bool, lambda self: self._c("logout"), notify=changed)
    canSuspend = Property(bool, lambda self: self._c("suspend"), notify=changed)
    canHibernate = Property(bool, lambda self: self._c("hibernate"), notify=changed)
    canReboot = Property(bool, lambda self: self._c("reboot"), notify=changed)
    canShutdown = Property(bool, lambda self: self._c("shutdown"), notify=changed)
    canSwitchUser = Property(bool, lambda self: False, notify=changed)

    def _do(self, action):
        self.last_action = action
        self._run(action)

    @Slot()
    def lock(self):
        self._do("lock")

    @Slot()
    @Slot(int)
    def requestLogout(self, mode=0):
        self._do("logout")

    @Slot()
    def suspend(self):
        self._do("suspend")

    @Slot()
    @Slot(int)
    def requestReboot(self, mode=0):
        self._do("reboot")

    @Slot()
    @Slot(int)
    def requestShutdown(self, mode=0):
        self._do("shutdown")


def user_info(env=None):
    """(display name, avatar file URL or "")."""
    env = os.environ if env is None else env
    try:
        pw = pwd.getpwuid(os.getuid())
        login, gecos, home = pw.pw_name, pw.pw_gecos.split(",")[0], pw.pw_dir
    except KeyError:
        login, gecos, home = env.get("USER", ""), "", env.get("HOME", "")
    face = ""
    for cand in (os.path.join(home, ".face.icon"), os.path.join(home, ".face"),
                 f"/var/lib/AccountsService/icons/{login}"):
        if os.path.isfile(cand):
            face = "file://" + cand
            break
    return (gecos or login), face
