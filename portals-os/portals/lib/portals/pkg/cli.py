"""portals pkg: install, remove and update Portals packages (.ppkg).

    portals pkg refresh                  fetch the newest signed package index
    portals pkg install NAME|FILE.ppkg   install (with what it needs)
    portals pkg remove NAME...           remove (refused while others need it)
    portals pkg upgrade                  install every newer version (refresh first)
    portals pkg list [--available]       installed (or available) packages
    portals pkg info NAME|FILE.ppkg      details of a package
    portals pkg files NAME               the files of an installed package
    portals pkg owns PATH                which package (ppkg or Debian) owns PATH
    portals pkg verify [NAME...]         compare installed files with the database
    portals pkg recover                  undo a transaction a crash interrupted
    portals pkg run-deferred             run actions recorded with --defer-actions
    portals pkg guard --apt              (apt hook) refuse .debs that would overwrite ppkg files

Options for every command:
    --root DIR          manage the system mounted at DIR (an image being built);
                        no snapshot, actions are deferred
    --no-snapshot       do not take a Snapper snapshot first (not recommended)
    --defer-actions     record actions instead of running them
    --force-overwrite   replace files that exist but belong to no package
    --source URL        use this package source instead of the configured ones
    --key FILE.pem      trust this public key (in addition to the installed ones)
    --json              machine-readable output (list, info, files, owns, verify)

Changing commands need root (or a --root you can write to). Debian packages
stay with apt: Portals packages never overwrite their files, and apt is kept
from overwriting Portals packages' files.
"""
import argparse
import json
import os
import sys

from . import archive, guard, repo as R, sign
from . import manager as Mg
from . import manifest as M
from . import transaction as T

CHANGING = ("install", "remove", "upgrade", "refresh", "recover", "run-deferred")


def _parser():
    p = argparse.ArgumentParser(prog="portals pkg", add_help=False)
    p.add_argument("command", nargs="?")
    p.add_argument("args", nargs="*")
    p.add_argument("--root", default="/")
    p.add_argument("--no-snapshot", action="store_true")
    p.add_argument("--defer-actions", action="store_true", default=None)
    p.add_argument("--force-overwrite", action="store_true")
    p.add_argument("--reinstall", action="store_true")
    p.add_argument("--available", action="store_true")
    p.add_argument("--source", action="append")
    p.add_argument("--key", action="append")
    p.add_argument("--json", action="store_true")
    p.add_argument("--apt", action="store_true")
    p.add_argument("-y", "--yes", action="store_true")
    p.add_argument("-h", "--help", action="store_true")
    return p


def _out(obj, as_json, text):
    if as_json:
        print(json.dumps(obj, indent=2, sort_keys=True))
    else:
        for line in text:
            print(line)


def main(argv=None):
    argv = sys.argv[1:] if argv is None else list(argv)
    a, unknown = _parser().parse_known_intermixed_args(argv)
    if a.help or not a.command or a.command == "help":
        print(__doc__.strip("\n"))
        return 0 if (a.help or a.command == "help") else 2
    if unknown:
        print(f"portals pkg: unknown option {unknown[0]}", file=sys.stderr)
        return 2
    root = os.path.abspath(a.root)
    if a.command == "guard":
        return guard.main(["--apt"] if a.apt else a.args, root=root)

    def log(msg):
        print(f"portals pkg: {msg}", file=sys.stderr if a.json else sys.stdout, flush=True)

    keys = None
    if a.key:
        keys = sign.trusted_keys(root) + [os.path.abspath(k) for k in a.key]
    if a.command in CHANGING and root == "/" and os.geteuid() != 0:
        print(f"portals pkg {a.command}: needs root (sudo portals pkg {a.command} ...)",
              file=sys.stderr)
        return 1
    m = Mg.Manager(root, log=log, no_snapshot=a.no_snapshot, defer_actions=a.defer_actions,
                   sources=a.source, keys=keys, force_overwrite=a.force_overwrite)
    try:
        if a.command in CHANGING:
            with m.db:
                return _changing(m, a, log)
        return _query(m, a, root)
    except (Mg.PkgError, R.RepoError, sign.SignatureError, M.ManifestError,
            archive.ArchiveError, T.TransactionError) as e:
        print(f"portals pkg: {e}", file=sys.stderr)
        return 1
    except Mg.DB.LockedError as e:
        print(f"portals pkg: {e}", file=sys.stderr)
        return 1


def _changing(m, a, log):
    cmd = a.command
    if cmd == "recover":
        log("rolled back an interrupted transaction" if m.recover() else "nothing to recover")
        return 0
    if cmd == "run-deferred":
        n = m.run_deferred()
        log(f"ran {n} deferred action(s)")
        return 0
    m.recover()
    if cmd == "refresh":
        doc = m.client.refresh()
        log(f"package index {doc['serial']}: {len(doc['packages'])} packages")
        return 0
    if cmd == "install":
        if not a.args:
            print("usage: portals pkg install NAME|FILE.ppkg ...", file=sys.stderr)
            return 2
        done, snap = m.install(a.args, reinstall=a.reinstall)
    elif cmd == "remove":
        if not a.args:
            print("usage: portals pkg remove NAME ...", file=sys.stderr)
            return 2
        done, snap = m.remove(a.args)
    else:  # upgrade
        if not a.args:
            try:
                m.client.refresh()
            except R.RepoError as e:
                log(f"warning: could not refresh the package index ({e}); using the stored one")
        done, snap = m.upgrade()
    if done:
        log("done" + (f" (snapshot {snap} was taken before; undo with: "
                      f"sudo portals boot restore {snap})" if snap else ""))
    return 0


def _query(m, a, root):
    cmd = a.command
    if cmd == "list":
        if a.available:
            pk = m.available()
            inst = m.db.all()
            _out(pk, a.json, [f"{e['name']:<28} {e['version']:<18} {e['arch']:<6} "
                              f"{'[installed ' + inst[e['name']]['version'] + ']' if e['name'] in inst else ''}"
                              for e in pk] or ["no package index yet (sudo portals pkg refresh)"])
        else:
            recs = m.db.all()
            _out({n: {"version": r["version"], "arch": r["arch"],
                      "reason": r.get("installed", {}).get("reason", "")} for n, r in recs.items()},
                 a.json, [f"{n:<28} {r['version']:<18} {r['arch']:<6} "
                          f"{r.get('installed', {}).get('reason', '')}" for n, r in recs.items()]
                 or ["no Portals packages installed"])
        return 0
    if cmd == "info":
        if len(a.args) != 1:
            print("usage: portals pkg info NAME|FILE.ppkg", file=sys.stderr)
            return 2
        t = a.args[0]
        doc = archive.Archive(t).manifest() if t.endswith(".ppkg") and os.path.exists(t) \
            else m.db.get(t) or next((e for e in m.available() if e["name"] == t), None)
        if not doc:
            print(f"portals pkg: {t}: not installed and not in the index", file=sys.stderr)
            return 1
        short = {k: v for k, v in doc.items() if k not in ("files",)}
        short["file_count"] = len(doc.get("files", []))
        _out(short, a.json, [f"{k}: {v}" for k, v in sorted(short.items())])
        return 0
    if cmd == "files":
        if len(a.args) != 1 or not m.db.get(a.args[0]):
            print("usage: portals pkg files NAME (an installed package)", file=sys.stderr)
            return 2 if len(a.args) != 1 else 1
        files = m.db.get(a.args[0])["files"]
        _out(files, a.json, ["/" + f["path"] + ("/" if f["type"] == "dir" else "")
                             + (f" -> {f['target']}" if f["type"] == "link" else "") for f in files])
        return 0
    if cmd == "owns":
        rc, res = 0, {}
        for p in a.args:
            kind, owner = T.owner_of(root, p, m.db, m.dpkg)
            res[p] = {"system": kind, "package": owner}
            if not owner:
                rc = 1
        _out(res, a.json, [f"{p}: " + (f"{v['package']} ({'Portals package' if v['system'] == 'ppkg' else 'Debian package'})"
                                       if v["package"] else "no package") for p, v in res.items()])
        return rc
    if cmd == "verify":
        names = a.args or sorted(m.db.all())
        res, rc = {}, 0
        for n in names:
            rec = m.db.get(n)
            if not rec:
                res[n] = [["", "not installed"]]
                rc = 1
                continue
            probs = T.verify(root, rec)
            res[n] = [list(x) for x in probs]
            if any(not why.startswith("changed (configuration)") for _p, why in probs):
                rc = 1
        _out(res, a.json, [f"{n}: " + ("ok" if not v else "; ".join(f"/{p} {w}" for p, w in v))
                           for n, v in res.items()])
        return rc
    print(f"portals pkg: unknown command {cmd!r} (see portals pkg --help)", file=sys.stderr)
    return 2
