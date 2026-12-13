"""The fixed set of things a package may ask for at install and removal.

There are no maintainer scripts. A package lists actions from this table and
the package manager carries them out the same way every time (and undoes
them on removal), like Windows Installer's standard actions:

    systemd-enable  {"units": [...], "scope": "system"|"global"}   remove: disable
    sysuser         {"name", "home", "shell", "comment", "groups": [...]}
                    system user + group; added to existing groups only.
                    remove: kept (files may still belong to it), like Debian
    dir             {"path", "mode", "owner", "group"}  remove: deleted if empty
    default-config  {"path": "/etc/..", "from": "/usr/share/.."}  copied when missing;
                    remove: kept; purge: deleted
    alternative     {"name", "link", "path", "priority"}   (update-alternatives)
    trigger         {"name": one of TRIGGERS}    run once per transaction, after
                    all files are in place, on install and on removal
    hook            {"run": [argv], "on": "install"|"remove", "may_fail": bool}
                    Portals' own packages only (origin "portals"): a program from
                    the package itself or the portals command, no shell. Third-
                    party packages never get hooks. (Meant to shrink to zero.)

The Executor turns them into commands. With --defer-actions (always when
installing into another root, e.g. an image) they are written to
var/lib/portals/pkg/deferred.json instead and `portals pkg run-deferred` runs
them later (in a chroot of the image, or at first boot).
"""
import json
import os
import posixpath
import re
import shutil
import subprocess

TRIGGERS = {
    "ldconfig": [["ldconfig"]],
    "desktop-database": [["update-desktop-database", "-q", "/usr/share/applications"]],
    "mime-database": [["update-mime-database", "/usr/share/mime"]],
    "glib-schemas": [["glib-compile-schemas", "/usr/share/glib-2.0/schemas"]],
    "icon-cache": [["gtk-update-icon-cache", "-q", "-t", "-f", "/usr/share/icons/hicolor"]],
    "fontconfig": [["fc-cache", "-s"]],
    "systemd-reload": [["systemctl", "daemon-reload"]],
    "initramfs": [["update-initramfs", "-u"]],
    "grub": [["update-grub"]],
}
UNIT_RE = re.compile(r"[A-Za-z0-9@_.:-]+\.(service|timer|socket|path|target|mount)")
USER_RE = re.compile(r"[a-z_][a-z0-9_-]{0,31}")
OWN_ORIGIN = "portals"


class ActionError(ValueError):
    pass


def _abs(p, what):
    if not isinstance(p, str) or not p.startswith("/") or posixpath.normpath(p) != p or "\0" in p:
        raise ActionError(f"{what}: bad absolute path {p!r}")
    return p


def validate(a, manifest):
    """Normalised copy of one action, or ActionError."""
    if not isinstance(a, dict) or not isinstance(a.get("type"), str):
        raise ActionError(f"bad action {a!r}")
    t = a["type"]
    if t == "systemd-enable":
        units = a.get("units")
        if not isinstance(units, list) or not units or not all(
                isinstance(u, str) and UNIT_RE.fullmatch(u) for u in units):
            raise ActionError(f"systemd-enable: bad units {units!r}")
        scope = a.get("scope", "system")
        if scope not in ("system", "global"):
            raise ActionError(f"systemd-enable: scope must be system or global, not {scope!r}")
        return {"type": t, "units": list(units), "scope": scope}
    if t == "sysuser":
        name = a.get("name")
        if not isinstance(name, str) or not USER_RE.fullmatch(name):
            raise ActionError(f"sysuser: bad name {name!r}")
        groups = a.get("groups", [])
        if not isinstance(groups, list) or not all(isinstance(g, str) and USER_RE.fullmatch(g)
                                                   for g in groups):
            raise ActionError(f"sysuser: bad groups {groups!r}")
        return {"type": t, "name": name, "home": _abs(a.get("home", "/nonexistent"), "sysuser"),
                "shell": _abs(a.get("shell", "/usr/sbin/nologin"), "sysuser"),
                "comment": str(a.get("comment", "")).replace(":", " "), "groups": list(groups)}
    if t == "dir":
        mode = a.get("mode", "0755")
        if not isinstance(mode, str) or not re.fullmatch(r"0?[0-7]{3,4}", mode):
            raise ActionError(f"dir: bad mode {mode!r}")
        owner, group = a.get("owner", "root"), a.get("group", a.get("owner", "root"))
        for x in (owner, group):
            if not isinstance(x, str) or not USER_RE.fullmatch(x):
                raise ActionError(f"dir: bad owner/group {x!r}")
        path = _abs(a.get("path"), "dir")
        if not path.startswith(("/var/", "/etc/", "/srv/")):
            raise ActionError(f"dir: only under /var, /etc or /srv: {path}")
        return {"type": t, "path": path, "mode": "%04o" % int(mode, 8), "owner": owner, "group": group}
    if t == "default-config":
        path, src = _abs(a.get("path"), "default-config"), _abs(a.get("from"), "default-config")
        if not path.startswith("/etc/"):
            raise ActionError(f"default-config: path must be under /etc: {path}")
        if not any(f["path"] == src[1:] for f in manifest.get("files", [])):
            raise ActionError(f"default-config: {src} is not a file of the package")
        return {"type": t, "path": path, "from": src}
    if t == "alternative":
        prio = a.get("priority")
        name = a.get("name")
        if not isinstance(name, str) or not re.fullmatch(r"[A-Za-z0-9._-]+", name):
            raise ActionError(f"alternative: bad name {name!r}")
        if not isinstance(prio, int):
            raise ActionError("alternative: priority must be a number")
        return {"type": t, "name": name, "link": _abs(a.get("link"), "alternative"),
                "path": _abs(a.get("path"), "alternative"), "priority": prio}
    if t == "trigger":
        if a.get("name") not in TRIGGERS:
            raise ActionError(f"trigger: unknown {a.get('name')!r} (one of {', '.join(sorted(TRIGGERS))})")
        return {"type": t, "name": a["name"]}
    if t == "hook":
        if manifest.get("origin") != OWN_ORIGIN:
            raise ActionError("hook: only Portals' own packages (origin \"portals\") may have hooks")
        run = a.get("run")
        if not isinstance(run, list) or not run or not all(isinstance(x, str) and "\0" not in x for x in run):
            raise ActionError(f"hook: bad run {run!r}")
        prog = run[0]
        own = {"/" + f["path"] for f in manifest.get("files", []) if f["type"] in ("file", "link")}
        if prog not in own and prog not in ("/usr/bin/portals", "/usr/bin/python3"):
            raise ActionError(f"hook: {prog} is neither a file of the package nor /usr/bin/portals")
        when = a.get("on", "install")
        if when not in ("install", "remove"):
            raise ActionError(f"hook: on must be install or remove, not {when!r}")
        return {"type": t, "run": list(run), "on": when, "may_fail": bool(a.get("may_fail", False))}
    raise ActionError(f"unknown action type {t!r}")


def install_commands(a):
    """[(argv, may_fail)] for doing action A on the running system ('/')."""
    t = a["type"]
    if t == "systemd-enable":
        g = ["--global"] if a["scope"] == "global" else []
        return [(["systemctl", *g, "enable", *a["units"]], True)]
    if t == "sysuser":
        return [(["portals-pkg-internal", "sysuser", json.dumps(a)], False)]
    if t in ("dir", "default-config"):
        return [(["portals-pkg-internal", t, json.dumps(a)], False)]
    if t == "alternative":
        return [(["update-alternatives", "--install", a["link"], a["name"], a["path"],
                  str(a["priority"])], False)]
    if t == "trigger":
        return [(argv, True) for argv in TRIGGERS[a["name"]]]
    if t == "hook":
        return [(a["run"], a["may_fail"])] if a["on"] == "install" else []
    return []


def remove_commands(a):
    t = a["type"]
    if t == "systemd-enable":
        g = ["--global"] if a["scope"] == "global" else []
        return [(["systemctl", *g, "disable", *a["units"]], True)]
    if t == "dir":
        return [(["portals-pkg-internal", "rmdir-empty", json.dumps(a)], True)]
    if t == "alternative":
        return [(["update-alternatives", "--remove", a["name"], a["path"]], True)]
    if t == "trigger":
        return [(argv, True) for argv in TRIGGERS[a["name"]]]
    if t == "hook":
        return [(a["run"], a["may_fail"])] if a["on"] == "remove" else []
    return []   # sysuser and default-config are kept


def key(a):
    return json.dumps(a, sort_keys=True)


def plan(old_actions, new_actions, removing=False):
    """Commands for going from a package's old actions to its new ones.

    Install (or upgrade): run every new action (all are idempotent), undo the
    old ones that are gone. Triggers are returned separately (run once)."""
    old = {key(a): a for a in old_actions or []}
    new = {} if removing else {key(a): a for a in new_actions or []}
    cmds, triggers = [], set()
    for k, a in old.items():
        if k not in new:
            if a["type"] == "trigger":
                triggers.add(a["name"])
            else:
                cmds += remove_commands(a)
    for k, a in new.items():
        if a["type"] == "trigger":
            triggers.add(a["name"])
        else:
            cmds += install_commands(a)
    return cmds, triggers


class ActionFailed(RuntimeError):
    pass


class Executor:
    """Runs action commands on the running system. root must be '/'."""

    def __init__(self, root="/", log=print, runner=None):
        self.root = root
        self.log = log
        self.runner = runner or self._run

    @staticmethod
    def _run(argv):
        try:
            r = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        except OSError as e:
            return 127, str(e)
        return r.returncode, r.stdout or ""

    def p(self, path):
        return os.path.join(self.root, path.lstrip("/"))

    def internal(self, what, a):
        if what == "sysuser":
            rc, _ = self.runner(["getent", "passwd", a["name"]])
            if rc != 0:
                rc, out = self.runner(["useradd", "--system", "--user-group", "--home-dir", a["home"],
                                       "--no-create-home", "--shell", a["shell"],
                                       "--comment", a["comment"], a["name"]])
                if rc != 0:
                    return rc, out
            for g in a["groups"]:
                if self.runner(["getent", "group", g])[0] == 0:
                    self.runner(["usermod", "-a", "-G", g, a["name"]])
            return 0, ""
        if what == "dir":
            path = self.p(a["path"])
            os.makedirs(path, exist_ok=True)
            os.chmod(path, int(a["mode"], 8))
            if a["owner"] != "root" or a["group"] != "root":
                shutil.chown(path, a["owner"], a["group"])
            return 0, ""
        if what == "default-config":
            dst = self.p(a["path"])
            if not os.path.lexists(dst):
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                tmp = dst + ".ppkg-tmp"
                shutil.copy2(self.p(a["from"]), tmp)
                os.replace(tmp, dst)
            return 0, ""
        if what == "rmdir-empty":
            try:
                os.rmdir(self.p(a["path"]))
            except OSError:
                pass
            return 0, ""
        return 2, f"unknown internal action {what}"

    def run(self, cmds, triggers=()):
        """Run commands in order, then each trigger once. Raises ActionFailed."""
        todo = list(cmds)
        for name in sorted(triggers):
            todo += [(argv, True) for argv in TRIGGERS[name]]
        for argv, may_fail in todo:
            if argv[0] == "portals-pkg-internal":
                try:
                    rc, out = self.internal(argv[1], json.loads(argv[2]))
                except (OSError, KeyError, LookupError) as e:
                    rc, out = 1, str(e)
            else:
                if argv[0] in ("systemctl",) and not os.path.isdir("/run/systemd/system") \
                        and "daemon-reload" in argv:
                    continue   # chroot / image build: nothing to reload
                rc, out = self.runner(argv)
            if rc != 0:
                msg = f"{' '.join(argv[:4])} failed ({rc}): {out.strip()[-300:]}"
                if may_fail or rc == 127:
                    self.log(f"warning: {msg}")
                else:
                    raise ActionFailed(msg)


class Deferred:
    """Records the commands instead of running them (image builds, --root)."""

    def __init__(self, path, log=print):
        self.path = path
        self.log = log

    def load(self):
        try:
            with open(self.path) as f:
                d = json.load(f)
            return d if isinstance(d, dict) else {"cmds": [], "triggers": []}
        except (OSError, ValueError):
            return {"cmds": [], "triggers": []}

    def run(self, cmds, triggers=()):
        d = self.load()
        d["cmds"] += [[argv, may_fail] for argv, may_fail in cmds]
        d["triggers"] = sorted(set(d["triggers"]) | set(triggers))
        os.makedirs(os.path.dirname(self.path), exist_ok=True)
        tmp = self.path + ".tmp"
        with open(tmp, "w") as f:
            json.dump(d, f, indent=1)
        os.replace(tmp, self.path)

    def replay(self, executor):
        d = self.load()
        if not d["cmds"] and not d["triggers"]:
            return 0
        executor.run([(argv, mf) for argv, mf in d["cmds"]], d["triggers"])
        os.unlink(self.path)
        return len(d["cmds"]) + len(d["triggers"])
