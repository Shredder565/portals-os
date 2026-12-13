"""A read-only view of dpkg's database, so ppkg and dpkg never step on each other.

    owner(path)       the Debian package that owns a path (info/*.list, diversions)
    installed()       {name: version} of installed Debian packages, with Provides

Paths are compared in their canonical form: Debian 13 is merged-/usr, so dpkg
may list /bin/sh while the file is /usr/bin/sh. Nothing here writes to dpkg's
database except handover(), which installs a tiny empty "handover" .deb with
dpkg itself (see DESIGN.md, "Taking a Debian package over").
"""
import os
import subprocess
import tempfile

MERGED = ("bin", "sbin", "lib", "lib32", "lib64", "libx32")


class DpkgDb:
    def __init__(self, root="/"):
        self.root = root
        self.admin = os.path.join(root, "var/lib/dpkg")
        self._owners = None
        self._installed = None
        self._aliases = None

    # ----------------------------------------------------------- paths ---
    def aliases(self):
        if self._aliases is None:
            self._aliases = {}
            for top in MERGED:
                p = os.path.join(self.root, top)
                if os.path.islink(p) and os.readlink(p).lstrip("/") == f"usr/{top}":
                    self._aliases[top] = f"usr/{top}"
        return self._aliases

    def canonical(self, path):
        """'/bin/sh' or 'bin/sh' -> 'usr/bin/sh' on merged-/usr systems."""
        p = path.strip("/")
        if p.startswith("./"):
            p = p[2:]
        top, _, rest = p.partition("/")
        alias = self.aliases().get(top)
        if alias:
            p = alias + ("/" + rest if rest else "")
        return p

    # ---------------------------------------------------------- owners ---
    def owners(self):
        """{canonical path: package} for every path dpkg knows (files and folders)."""
        if self._owners is None:
            own = {}
            info = os.path.join(self.admin, "info")
            try:
                names = sorted(os.listdir(info))
            except OSError:
                names = []
            for n in names:
                if not n.endswith(".list"):
                    continue
                pkg = n[:-len(".list")].split(":")[0]
                try:
                    with open(os.path.join(info, n), encoding="utf-8", errors="surrogateescape") as f:
                        for line in f:
                            line = line.rstrip("\n")
                            if line and line != "/.":
                                own.setdefault(self.canonical(line), pkg)
                except OSError:
                    continue
            for src, dst, pkg in self.diversions():
                own.setdefault(self.canonical(src), f"{pkg} (diversion)")
                own.setdefault(self.canonical(dst), f"{pkg} (diversion)")
            self._owners = own
        return self._owners

    def owner(self, path):
        return self.owners().get(self.canonical(path))

    def is_dir_entry(self, path):
        """True when dpkg owns PATH and it is a folder on disk (shared folders are fine)."""
        return os.path.isdir(os.path.join(self.root, self.canonical(path)))

    def diversions(self):
        out = []
        try:
            with open(os.path.join(self.admin, "diversions"), encoding="utf-8",
                      errors="surrogateescape") as f:
                lines = f.read().split("\n")
        except OSError:
            return out
        for i in range(0, len(lines) - 2, 3):
            out.append((lines[i], lines[i + 1], lines[i + 2]))
        return out

    # ---------------------------------------------------------- status ---
    def installed(self):
        """{name: version} of installed Debian packages; Provides map to the provider's
        version (or the provided version when given)."""
        if self._installed is None:
            inst, provided = {}, {}
            try:
                with open(os.path.join(self.admin, "status"), encoding="utf-8", errors="replace") as f:
                    text = f.read()
            except OSError:
                text = ""
            for para in text.split("\n\n"):
                fields = {}
                last = None
                for line in para.split("\n"):
                    if line[:1] in (" ", "\t") and last:
                        fields[last] += "\n" + line
                    elif ":" in line:
                        last, _, v = line.partition(":")
                        fields[last] = v.strip()
                name, status = fields.get("Package"), fields.get("Status", "")
                if not name or not status.endswith(" installed"):
                    continue
                ver = fields.get("Version", "")
                inst[name] = ver
                for prov in (fields.get("Provides") or "").split(","):
                    prov = prov.strip()
                    if not prov:
                        continue
                    pname, _, rest = prov.partition("(")
                    pver = rest.strip(" )=") if rest else ver
                    provided.setdefault(pname.strip().split(":")[0], pver)
            for k, v in provided.items():
                inst.setdefault(k, v)
            self._installed = inst
        return self._installed

    def invalidate(self):
        self._owners = self._installed = None


HANDOVER_CONTROL = """Package: {name}
Version: {version}
Architecture: all
Maintainer: Portals project <portals@example.invalid>
Section: oldlibs
Priority: optional
Description: {name} is now managed by portals pkg
 This empty package keeps dpkg and apt aware that {name} is installed.
 Its files belong to the {name} package of the Portals package manager
 (portals pkg files {name}).
"""


def handover_version(version):
    """The handover .deb sorts after the last real .deb of the same version."""
    return f"{version}+ppkg"


def handover(name, version, root="/", runner=None):
    """Replace the installed Debian package NAME with an empty one of the same
    name: dpkg removes NAME's files (the old package's "upgrade" scripts run,
    not its "remove" ones), Debian packages that depend on NAME stay
    satisfied, and the files are then free for the ppkg package. The package
    is put on hold, so apt does not bring the real one back over our files
    (the apt guard would stop it, but a held package keeps `apt upgrade` working)."""
    def default_run(argv, input=None):
        return subprocess.run(argv, capture_output=True, text=True, input=input).returncode
    run = runner or default_run
    with tempfile.TemporaryDirectory(prefix="ppkg-handover-") as tmp:
        tree = os.path.join(tmp, "tree")
        os.makedirs(os.path.join(tree, "DEBIAN"))
        os.chmod(tree, 0o755)
        with open(os.path.join(tree, "DEBIAN", "control"), "w") as f:
            f.write(HANDOVER_CONTROL.format(name=name, version=handover_version(version)))
        deb = os.path.join(tmp, f"{name}_handover.deb")
        if run(["dpkg-deb", "--root-owner-group", "--build", tree, deb]) != 0:
            raise RuntimeError(f"could not build the handover package for {name}")
        argv = ["dpkg", "--force-confold"]
        if root != "/":
            argv += [f"--root={root}"]
        if run(argv + ["--install", deb]) != 0:
            raise RuntimeError(f"dpkg could not hand {name} over")
        sel = ["dpkg"] + ([f"--root={root}"] if root != "/" else []) + ["--set-selections"]
        run(sel, input=f"{name} hold\n")
