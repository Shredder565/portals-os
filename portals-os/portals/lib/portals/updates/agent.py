"""Windows Update for Portals: download in the background, install at restart.

    check      what is newer (GitHub releases, the tested base); no root
    download   fetch everything into the stage, mark the update "ready"
               (portals-update.timer: 10 minutes after boot, then daily)
    schedule   point /system-update at our folder and restart
               (systemd.offline-updates(7)); the next boot runs only
               portals-offline-update.service, which calls ...
    offline    snapper "pre" snapshot, install with apt (no network, old
               config files kept), record, remove /system-update, restart
    boot check after the restart: confirm when the graphical target is reached,
               or roll back to the pre snapshot (see rollback.py)

Everything that touches the system goes through a System object, so tests
replace it with a fake.
"""
import datetime
import hashlib
import json
import os
import subprocess

from .. import update as U
from . import aptstage, base, rollback
from ..pkg import updates as ppkg_updates

HISTORY_MAX = 30
DEFAULT_SETTINGS = {"use_base": True, "paused_until": "", "health_minutes": 10}
OWN_KINDS = ("portals", "runtime", "kernel", "core")
TITLES = {"portals": "Portals", "runtime": "Windows app runtime", "kernel": "Linux kernel",
          "core": "Portals Core (preview)"}
STATE_FILE = "/var/lib/portals/update-state.json"   # inside the root, wherever it is mounted
BOOT_CHECK = "/var/lib/portals/boot-check.json"
OFFLINE_DIR = "/var/lib/portals/offline-update"     # what /system-update points to


class Paths:
    def __init__(self, root="/"):
        def p(path):
            return os.path.join(root, path.lstrip("/"))
        self.root = root
        self.state = p(STATE_FILE)
        self.legacy_stamp = p("/var/lib/portals/runtime-release")
        self.cache = p("/var/cache/portals")
        self.stage = p("/var/cache/portals/apt")
        self.base_default = p("/usr/share/portals/base-snapshot")
        self.base_pin = p("/var/lib/portals/base-snapshot")
        self.sources_dir = p("/etc/apt/sources.list.d")
        self.sources_list = p("/etc/apt/sources.list")
        self.apt_lists = p("/var/lib/apt/lists")
        self.system_update = p("/system-update")
        self.offline_dir = p(OFFLINE_DIR)
        self.boot_check = p(BOOT_CHECK)
        self.top = p("/run/portals-update/top")


class System:
    """The real system. Every method is replaced by the fakes in the tests."""

    def run(self, argv, env=None):
        e = dict(os.environ, **env) if env else None
        try:
            r = subprocess.run(argv, env=e, stdout=subprocess.PIPE, text=True)
        except OSError as ex:
            return 127, str(ex)
        return r.returncode, r.stdout or ""

    def releases(self):
        rel = U.fetch_releases()
        if not isinstance(rel, list):
            raise ValueError("unexpected answer from GitHub")
        return rel

    def fetch(self, asset):
        """Small asset (base.json) as bytes, checked against GitHub's digest."""
        with U.get(asset["browser_download_url"], accept="application/octet-stream") as r:
            data = r.read(1 << 20)
        want = (asset.get("digest") or "").removeprefix("sha256:")
        if want and hashlib.sha256(data).hexdigest() != want:
            raise RuntimeError(f"checksum mismatch for {asset.get('name')}")
        return data

    def download(self, kind, asset, cache):
        return U.download(kind, asset, cache=cache)

    def dpkg_version(self, pkg):
        return U.dpkg_version(pkg)

    def now(self):
        return datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0)

    def is_root(self):
        return U.is_root()

    def is_live(self):
        return U.is_live()


def iso(dt):
    return dt.isoformat() if dt else ""


def parse(text):
    try:
        dt = datetime.datetime.fromisoformat((text or "").replace("Z", "+00:00"))
    except ValueError:
        return None
    return dt if dt.tzinfo else dt.replace(tzinfo=datetime.timezone.utc)


def deb_version(name):
    parts = name[:-len(".deb")].split("_") if name.endswith(".deb") else []
    return parts[1] if len(parts) == 3 else ""


class Agent:
    def __init__(self, sx=None, paths=None, log=print):
        self.sx = sx or System()
        self.paths = paths or Paths()
        self.log = log
        self.stage = aptstage.Stage(self.paths.stage, self.sx.run)

    # ----------------------------------------------------------- state ---
    def load(self):
        saved = (U.STATE, U.LEGACY_STAMP)
        U.STATE, U.LEGACY_STAMP = self.paths.state, self.paths.legacy_stamp
        try:
            state = U.load_state()
        finally:
            U.STATE, U.LEGACY_STAMP = saved
        state.setdefault("phase", "idle")
        state.setdefault("pending", None)
        state.setdefault("history", [])
        state.setdefault("blocked", {})
        state["settings"] = dict(DEFAULT_SETTINGS, **(state.get("settings") or {}))
        return state

    def save(self, state):
        saved = (U.STATE, U.LEGACY_STAMP)
        U.STATE, U.LEGACY_STAMP = self.paths.state, self.paths.legacy_stamp
        try:
            U.save_state(state)
        finally:
            U.STATE, U.LEGACY_STAMP = saved

    def add_history(self, state, status, items, message=""):
        state["history"] = ([{"at": iso(self.sx.now()), "status": status,
                              "items": list(items), "message": message}]
                            + list(state.get("history") or []))[:HISTORY_MAX]

    def paused(self, state):
        until = parse(state["settings"].get("paused_until"))
        return bool(until and until > self.sx.now())

    def pin(self):
        return base.read_pin(self.paths.base_pin, self.paths.base_default)

    # ----------------------------------------------------------- check ---
    def check(self, state, releases):
        """Fill state["available"] and state["base"]. Returns (todo, base_target):
        todo = {kind: release} of Portals' own packages to fetch, base_target = the
        manifest the pin should move to (or None)."""
        state["settings"] = dict(DEFAULT_SETTINGS, **(state.get("settings") or {}))
        todo = U.check(state, releases)
        for kind in ppkg_updates.handed_over(self.paths.root):
            todo.pop(kind, None)          # updated through the Portals package index now
            if kind in state.get("available", {}):
                state["available"][kind] = None
        blocked = state.get("blocked") or {}
        for kind in list(todo):
            if blocked.get(kind) and U.tag_number(kind, todo[kind]["tag_name"]) <= \
                    U.tag_number(kind, blocked[kind]):
                state["available"][kind] = None   # this one was rolled back: skip it
                del todo[kind]
        cur = self.pin()
        info = {"use_base": state["settings"]["use_base"], "snapshot": cur, "available": None}
        target = None
        if state["settings"]["use_base"]:
            portals_ver = self.sx.dpkg_version("portals")
            if "portals" in todo:
                vers = [deb_version(a["name"]) for a in U.assets_of("portals", todo["portals"])]
                portals_ver = next((v for v in vers if v), portals_ver)
            target = base.choose(cur, releases, self.sx.fetch, portals_ver,
                                 blocked=blocked.get("base", ""))
            info["available"] = target["snapshot"] if target else None
        state["base"] = info
        return todo, target

    # -------------------------------------------------------- download ---
    def download(self, scheduled=False):
        """Fetch everything and mark the update ready (no install). Returns exit code."""
        state = self.load()
        if state["phase"] in ("scheduled", "installing"):
            self.log("an update is already waiting for the restart")
            return 0
        if scheduled and self.paused(state):
            self.log(f"updates are paused until {state['settings']['paused_until']}")
            return 0
        try:
            releases = self.sx.releases()
        except Exception as e:  # noqa: BLE001 - offline
            self.log(f"could not reach GitHub ({e}); will try again later")
            state["last_error"] = f"could not reach GitHub: {e}"
            self.save(state)
            return 0
        todo, target = self.check(state, releases)
        state["phase"] = "downloading"
        state["last_error"] = ""
        self.save(state)

        items, debs = [], []
        try:
            for kind, rel in todo.items():
                files = [self.sx.download(kind, a, self.paths.cache) for a in U.assets_of(kind, rel)]
                debs += files
                items.append({"kind": kind, "tag": rel["tag_name"], "files": files,
                              "title": f"{TITLES.get(kind, kind)} {rel['tag_name']}"})
            snapshot = None
            if state["settings"]["use_base"]:
                snapshot = target["snapshot"] if target else self.pin() or None
            if target:
                items.append({"kind": "base", "from": self.pin(), "to": target["snapshot"],
                              "title": f"Tested Debian base of {base.pretty(target['snapshot'])}"})
            self.stage.prepare(snapshot)
            if not self.stage.refresh():
                raise RuntimeError("could not read the Debian package lists")
            pkgs = self.stage.plan(debs)
            if pkgs and not self.stage.download(debs):
                raise RuntimeError("could not download the Debian packages")
        except Exception as e:  # noqa: BLE001 - try again next time
            self.log(f"download failed ({e}); will try again later")
            state["phase"] = "idle"
            state["last_error"] = f"download failed: {e}"
            self.save(state)
            return 1
        sys_pkgs = [p for p in pkgs if not any(
            os.path.basename(d).startswith(p["name"] + "_") for d in debs)]
        if sys_pkgs:
            items.append({"kind": "apt", "packages": sys_pkgs,
                          "title": f"{len(sys_pkgs)} Debian package update"
                                   + ("s" if len(sys_pkgs) != 1 else "")})
        try:
            ppkg_item = ppkg_updates.download(self.paths.root, self.log)
        except Exception as e:  # noqa: BLE001 - must never block the Debian updates
            self.log(f"Portals packages: {e}")
            ppkg_item = None
        if ppkg_item:
            items.append(ppkg_item)
        if not items:
            state["phase"] = "idle"
            state["pending"] = None
            self.log("up to date")
            self.save(state)
            return 0
        pid = hashlib.sha256(json.dumps(
            [(i["kind"], i.get("tag") or i.get("to") or [p["to"] for p in i.get("packages", [])])
             for i in items], sort_keys=True).encode()).hexdigest()[:12]
        state["pending"] = {"id": pid, "downloaded": iso(self.sx.now()), "items": items,
                            "snapshot": snapshot or "", "debs": debs, "after": "reboot"}
        state["phase"] = "ready"
        state["notify"] = {"id": pid, "kind": "ready"}
        self.log("ready to install at the next restart: " + ", ".join(i["title"] for i in items))
        self.save(state)
        return 0

    # -------------------------------------------------------- schedule ---
    def schedule(self, reboot=True, poweroff=False):
        """Install at the next boot (systemd offline update), then restart now."""
        state = self.load()
        if state["phase"] not in ("ready", "scheduled") or not state.get("pending"):
            self.log("no downloaded updates to install (run  portals update --download)")
            return 1
        os.makedirs(self.paths.offline_dir, exist_ok=True)
        with open(os.path.join(self.paths.offline_dir, "request.json"), "w") as f:
            json.dump({"id": state["pending"]["id"], "at": iso(self.sx.now())}, f)
        if os.path.lexists(self.paths.system_update):
            os.unlink(self.paths.system_update)
        os.symlink(OFFLINE_DIR, self.paths.system_update)
        state["phase"] = "scheduled"
        state["pending"]["after"] = "poweroff" if poweroff else "reboot"
        self.save(state)
        self.log("updates will be installed while the computer restarts")
        if reboot:
            self.sx.run(["systemctl", "reboot"])
        return 0

    def cancel(self):
        state = self.load()
        if os.path.lexists(self.paths.system_update) and \
                os.readlink(self.paths.system_update) == OFFLINE_DIR:
            os.unlink(self.paths.system_update)
        if state["phase"] == "scheduled":
            state["phase"] = "ready"
            self.save(state)
        return 0

    # --------------------------------------------------------- offline ---
    def offline_install(self):
        """Run by portals-offline-update.service in system-update.target."""
        link = self.paths.system_update
        if not os.path.islink(link) or os.readlink(link) != OFFLINE_DIR:
            self.log("/system-update is not ours; nothing to do")
            return 0
        os.unlink(link)   # first: a failure must never cause an update boot loop
        state = self.load()
        pending = state.get("pending") or {}
        after = pending.get("after", "reboot")
        titles = [i["title"] for i in pending.get("items", [])]
        if not pending:
            state["phase"] = "idle"
            self.save(state)
            return self.finish(after)

        self.splash("--progress", "0")
        rc, out = self.sx.run(["snapper", "--no-dbus", "-c", "root", "create", "--type", "pre",
                               "--print-number", "--cleanup-algorithm", "number",
                               "--userdata", "important=yes",
                               "--description", "before Portals update"])
        pre = out.strip().splitlines()[-1] if rc == 0 and out.strip() else ""
        if not pre.isdigit():
            # Without a snapshot there is no way back: do not touch the system.
            state["phase"] = "ready"
            self.add_history(state, "failed", titles,
                             "Could not take a snapshot first, so nothing was installed.")
            state["notify"] = {"id": pending.get("id", "") + "-nosnap", "kind": "failed"}
            self.save(state)
            self.splash("--message", "We couldn’t complete the updates\nDon’t turn off your computer")
            return self.finish("reboot")

        self.write_check({"pre": int(pre), "phase": "installing", "boots": 0,
                          "id": pending.get("id", ""), "items": titles})
        state["phase"] = "installing"
        self.save(state)
        self.splash("--progress", "10")

        debs = [d for d in pending.get("debs", []) if os.path.exists(d)]
        ok = len(debs) == len(pending.get("debs", []))
        if ok:
            self.stage.prepare(pending.get("snapshot") or None)
            self.splash("--progress", "20")
            ok = self.stage.install(debs)
        for item in pending.get("items", []):
            if ok and item["kind"] == "ppkg":
                self.splash("--progress", "60")
                ok = ppkg_updates.install(self.paths.root, item, self.log)
        if not ok:
            self.log("installing failed; going back to the snapshot taken before")
            self.splash("--message", "We couldn’t complete the updates\nUndoing changes. Don’t turn off your computer")
            if self.roll_back(int(pre), state, "The update could not be installed.") == 2:
                return 0   # restarting into the restored system
            # Could not go back: at least leave dpkg in a consistent state.
            self.sx.run(["dpkg", "--configure", "-a"], env=aptstage.NONINTERACTIVE)
            self.stage.apt("--no-download", "-f", *aptstage.KEEP_CONFIG, "install")
            return self.finish("reboot")

        self.splash("--progress", "90")
        self.sx.run(["snapper", "--no-dbus", "-c", "root", "create", "--type", "post",
                     "--pre-number", pre, "--cleanup-algorithm", "number",
                     "--description", "after Portals update"])
        for item in pending.get("items", []):
            if item["kind"] in OWN_KINDS:
                state[item["kind"]] = item["tag"]
                state["available"][item["kind"]] = None
            elif item["kind"] == "base":
                base.write_pin(self.paths.base_pin, item["to"])
        snapshot = pending.get("snapshot") or None
        if state["settings"]["use_base"] or snapshot is None:
            base.write_sources(self.paths.sources_dir, self.paths.sources_list, snapshot)
        self.stage.publish_lists(self.paths.apt_lists)
        self.stage.clean()
        for kind in OWN_KINDS:
            U.clean_cache(kind, set(debs), cache=self.paths.cache)
        state["pending"] = None
        state["phase"] = "idle"
        state["notify"] = None
        self.add_history(state, "installed", titles)
        self.save(state)
        self.write_check({"pre": int(pre), "phase": "installed", "boots": 0,
                          "id": pending.get("id", ""), "items": titles,
                          "installed": iso(self.sx.now())})
        self.splash("--progress", "100")
        return self.finish(after)

    def splash(self, *args):
        """Tell the start-up screen (portals-splash) how the update goes:
        "Working on updates N%". Returns at once; does nothing when
        portals-splash is not installed (System.run gives 127) or not running."""
        self.sx.run(["portals-splash", *args])

    def finish(self, after):
        self.sx.run(["systemctl", "--no-block", "poweroff" if after == "poweroff" else "reboot"])
        return 0

    # ------------------------------------------------------- boot check ---
    def read_check(self):
        try:
            with open(self.paths.boot_check) as f:
                c = json.load(f)
            return c if isinstance(c, dict) else None
        except (OSError, ValueError):
            return None

    def write_check(self, check):
        os.makedirs(os.path.dirname(self.paths.boot_check), exist_ok=True)
        with open(self.paths.boot_check + ".tmp", "w") as f:
            json.dump(check, f)
        os.replace(self.paths.boot_check + ".tmp", self.paths.boot_check)

    def target_reached(self):
        rc, out = self.sx.run(["systemctl", "get-default"])
        target = out.strip() if rc == 0 and out.strip().endswith(".target") else "graphical.target"
        return self.sx.run(["systemctl", "is-active", "--quiet", target])[0] == 0

    def boot_check(self, event):
        check = self.read_check()
        reached = event != "boot" and self.target_reached()
        decision = rollback.boot_decision(check, event, reached)
        if decision == "none":
            return 0
        if decision == "wait":
            self.write_check(check)
            return 0
        if decision == "ok":
            os.unlink(self.paths.boot_check)
            self.log("the update works: the computer started normally")
            return 0
        state = self.load()
        why = ("The computer did not start properly after the update."
               if check.get("phase") != "installing" else "The update was interrupted.")
        return self.roll_back(int(check["pre"]), state, why, titles=check.get("items"))

    def roll_back(self, pre, state, why, titles=None):
        pending = state.get("pending") or {}
        titles = titles if titles is not None else [i["title"] for i in pending.get("items", [])]
        blocked = dict(state.get("blocked") or {})
        for item in pending.get("items", []):
            if item["kind"] in OWN_KINDS:
                blocked[item["kind"]] = item["tag"]
            elif item["kind"] == "base":
                blocked["base"] = item["to"]
        history = list(state.get("history") or [])
        now = iso(self.sx.now())

        def record(st):
            # The broken root's history is the newer one (it has everything the
            # snapshot's history has, plus the update that was just undone).
            st["history"] = ([{"at": now, "status": "rolled_back", "items": titles,
                               "message": why + " Portals went back to how it was before."}]
                             + history)[:HISTORY_MAX]
            st["blocked"] = dict(st.get("blocked") or {}, **blocked)
            st["pending"] = None
            st["phase"] = "idle"
            st["notify"] = {"id": f"rollback-{now}", "kind": "rolled_back"}

        def edit(new_root):
            rollback.record_in(new_root, STATE_FILE, record)
            for rel in ("system-update", BOOT_CHECK):
                p = os.path.join(new_root, rel.lstrip("/"))
                if os.path.lexists(p):
                    os.unlink(p)

        try:
            p = rollback.plan(self.sx.run, pre)
            old = rollback.swap(self.sx.run, self.paths.top, p, edit_new_root=edit)
        except (rollback.RollbackError, OSError) as e:
            self.log(f"could not go back automatically: {e}")
            record(state)
            state["notify"] = {"id": f"rollback-failed-{now}", "kind": "failed"}
            state["history"][0].update(status="failed",
                                       message=why + f" Going back automatically failed ({e}). "
                                       f"Use snapshot {pre} to restore the system by hand.")
            self.save(state)
            if os.path.exists(self.paths.boot_check):
                os.unlink(self.paths.boot_check)
            return 1
        self.log(f"restored snapshot {pre} as the system; the broken one is kept as {old}")
        self.sx.run(["systemctl", "--no-block", "reboot"])
        return 2

    # ---------------------------------------------------------- settings ---
    def set_pause(self, days):
        state = self.load()
        state["settings"]["paused_until"] = (
            iso(self.sx.now() + datetime.timedelta(days=days)) if days > 0 else "")
        self.save(state)
        return 0

    def set_base(self, on):
        state = self.load()
        state["settings"]["use_base"] = bool(on)
        snapshot = self.pin() if on else None
        if on and not snapshot:
            self.log("no tested base is known on this system yet")
            return 1
        base.write_sources(self.paths.sources_dir, self.paths.sources_list, snapshot)
        if state["phase"] == "ready":   # downloaded for the other sources: fetch again
            state["phase"], state["pending"] = "idle", None
        self.save(state)
        return 0

    def status(self):
        state = self.load()
        state.setdefault("base", {})
        state["base"]["snapshot"] = self.pin()
        state["base"]["use_base"] = state["settings"]["use_base"]
        state["paused"] = self.paused(state)
        state["restart_scheduled"] = os.path.islink(self.paths.system_update)
        state["boot_check"] = self.read_check()
        return state

