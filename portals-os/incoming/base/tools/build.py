#!/usr/bin/python3
"""Build a Portals base recipe into a .ppkg, reproducibly.

    python3 base/tools/build.py base/recipes/less [--out DIR] [--version V]
            [--source-date-epoch N] [--sources DIR] [--work DIR] [--keep-work]

Runs the recipe's build steps in the current environment, which must be the
clean Debian 13 build root (base/tools/buildroot.sh makes one; CI uses the
debian:trixie container). Reproducible: same recipe + same source + same
build root -> byte-identical .ppkg (SOURCE_DATE_EPOCH, sorted tar members,
root:root owners, fixed mtimes, umask 022, LC_ALL=C.UTF-8, TZ=UTC, a fixed
PATH and HOME, and the work folder at the same path every time).

recipe.toml (all keys, see base/DESIGN.md "Recipes"):

    [package]
    name = "less"
    version = "668-1"                 # upstream-portalsrevision
    arch = "amd64"                    # or "all"
    summary = "..."  license = "..."  homepage = "..."
    origin = "upstream"               # "portals" for our own components
    depends = ["deb:libc6"]           # added to the automatic deb: dependencies
    provides = []  conflicts = []  replaces_deb = []
    auto_depends = true               # deb: dependencies from the ELF files' libraries
    source_date_epoch = 1700000000    # used when neither --source-date-epoch nor the
                                      # SOURCE_DATE_EPOCH environment variable is set

    [source]                          # either a tarball ...
    url = "https://.../less-668.tar.gz"
    mirrors = ["https://..."]         # same file, tried in order
    sha256 = "..."
    strip = 1                         # leading folders to drop when unpacking
    # ... or folders of this repository (copied, never built in place):
    # repo = ["portals"]

    [build]
    steps = ["./configure --prefix=/usr", "make -j$JOBS", "make install DESTDIR=$DESTDIR"]
    env = { CFLAGS = "-O2" }
    needs = ["build-essential", "libncurses-dev"]   # Debian build dependencies (CI installs them)

    [files]
    exclude = ["usr/share/info/dir"]  # fnmatch patterns, relative paths
    compress_man = true               # gzip usr/share/man (default)
    config = ["etc/foo.conf"]         # kept when the user changed them

    [[actions]]                       # portals/lib/portals/pkg/actions.py
    type = "trigger"
    name = "ldconfig"
"""
import argparse
import fnmatch
import gzip
import hashlib
import os
import shutil
import subprocess
import sys
import tarfile
import tomllib
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
REPO_TOP = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO_TOP, "portals", "lib"))

from portals.pkg import archive, manifest as M  # noqa: E402

BUILDER = "portals-base-build/1"
CLEAN_PATH = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
PASS_ENV = ("http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY", "no_proxy", "NO_PROXY",
            "SSL_CERT_FILE", "CARGO_HOME", "RUSTUP_HOME", "CARGO_HTTP_CAINFO")
REPO_SKIP = {"__pycache__", "target", "out", "build-deb", ".git", ".cache"}
SYSTEM_DIRS = ("usr/", "etc/", "opt/", "var/lib/", "var/cache/")


class BuildError(RuntimeError):
    pass


def log(msg):
    print(f"build: {msg}", flush=True)


def load_recipe(path):
    rdir = path if os.path.isdir(path) else os.path.dirname(path)
    rfile = os.path.join(rdir, "recipe.toml") if os.path.isdir(path) else path
    with open(rfile, "rb") as f:
        r = tomllib.load(f)
    pkg = r.get("package") or {}
    for k in ("name", "version", "arch"):
        if not isinstance(pkg.get(k), str):
            raise BuildError(f"{rfile}: [package] {k} is missing")
    src = r.get("source") or {}
    if bool(src.get("url")) == bool(src.get("repo")):
        raise BuildError(f"{rfile}: [source] needs either url (+ sha256) or repo")
    if src.get("url") and not M.SHA_RE.fullmatch(src.get("sha256") or ""):
        raise BuildError(f"{rfile}: [source] url needs a sha256")
    steps = (r.get("build") or {}).get("steps")
    if not isinstance(steps, list) or not steps:
        raise BuildError(f"{rfile}: [build] steps are missing")
    r["_dir"] = rdir
    return r


def sha256(path):
    return archive.sha256_file(path)


def fetch_source(src, cache):
    """The verified source tarball in CACHE (downloaded from url or a mirror)."""
    os.makedirs(cache, exist_ok=True)
    name = os.path.basename(src["url"].split("?")[0])
    dest = os.path.join(cache, f"{src['sha256'][:12]}-{name}")
    if os.path.exists(dest) and sha256(dest) == src["sha256"]:
        return dest
    errors = []
    for url in [src["url"], *src.get("mirrors", [])]:
        try:
            log(f"downloading {url}")
            req = urllib.request.Request(url, headers={"User-Agent": "portals-base-build"})
            with urllib.request.urlopen(req, timeout=120) as r, open(dest + ".part", "wb") as f:
                shutil.copyfileobj(r, f)
        except OSError as e:
            errors.append(f"{url}: {e}")
            continue
        if sha256(dest + ".part") == src["sha256"]:
            os.replace(dest + ".part", dest)
            return dest
        errors.append(f"{url}: sha256 mismatch")
        os.unlink(dest + ".part")
    raise BuildError("could not get the source: " + "; ".join(errors))


def unpack(tarball, dest, strip):
    os.makedirs(dest)
    with tarfile.open(tarball) as tar:
        members = []
        for m in tar.getmembers():
            parts = m.name.split("/")[strip:]
            if not parts or parts == [""]:
                continue
            m.name = "/".join(parts)
            if m.islnk():
                m.linkname = "/".join(m.linkname.split("/")[strip:])
            members.append(m)
        kw = {"filter": "data"} if hasattr(tarfile, "data_filter") else {}
        tar.extractall(dest, members=members, **kw)


def copy_repo(paths, dest):
    """Copy folders of this repository into DEST (same relative paths)."""
    h = hashlib.sha256()
    for rel in paths:
        src = os.path.join(REPO_TOP, rel)
        if not os.path.exists(src):
            raise BuildError(f"repo path {rel} does not exist")
        for top, dirs, files in os.walk(src):
            dirs[:] = sorted(d for d in dirs if d not in REPO_SKIP)
            for fn in sorted(files):
                if fn.endswith((".pyc", ".deb", ".ppkg")):
                    continue
                s = os.path.join(top, fn)
                r = os.path.relpath(s, REPO_TOP)
                d = os.path.join(dest, r)
                os.makedirs(os.path.dirname(d), exist_ok=True)
                if os.path.islink(s):
                    os.symlink(os.readlink(s), d)
                    h.update(f"L {r} {os.readlink(s)}\n".encode())
                else:
                    shutil.copy2(s, d)
                    os.utime(d, (0, 0))
                    h.update(f"F {r} {os.stat(s).st_mode & 0o111 and 'x'} {sha256(s)}\n".encode())
    return h.hexdigest()


def run_steps(r, srcdir, destdir, work, version, sde):
    b = r.get("build") or {}
    env = {k: os.environ[k] for k in PASS_ENV if k in os.environ}
    extra = os.environ.get("PPKG_EXTRA_PATH", "")
    env.update({
        "PATH": (extra + ":" if extra else "") + CLEAN_PATH,
        "HOME": os.path.join(work, "home"), "LC_ALL": "C.UTF-8", "LANG": "C.UTF-8", "TZ": "UTC",
        "SOURCE_DATE_EPOCH": str(sde), "DESTDIR": destdir, "SRC": srcdir, "WORK": work,
        "RECIPE": os.path.abspath(r["_dir"]),
        "PPKG_NAME": r["package"]["name"], "PPKG_VERSION": version,
        "JOBS": str(os.cpu_count() or 1),
    })
    for k, v in (b.get("env") or {}).items():
        env[k] = str(v)
    os.makedirs(env["HOME"], exist_ok=True)
    cwd = os.path.join(srcdir, b.get("dir", ""))
    for step in b["steps"]:
        log(f"$ {step}")
        rc = subprocess.run(["sh", "-euc", "umask 022\n" + step], cwd=cwd, env=env).returncode
        if rc != 0:
            raise BuildError(f"step failed ({rc}): {step}")


def tidy(destdir, r):
    """Apply [files] exclude; drop empty folders left behind."""
    pats = (r.get("files") or {}).get("exclude", [])
    for top, dirs, files in os.walk(destdir, topdown=False):
        for fn in files + [d for d in dirs if os.path.islink(os.path.join(top, d))]:
            full = os.path.join(top, fn)
            rel = os.path.relpath(full, destdir)
            if any(fnmatch.fnmatch(rel, p) for p in pats):
                os.unlink(full)
        for d in dirs:
            full = os.path.join(top, d)
            rel = os.path.relpath(full, destdir)
            if os.path.isdir(full) and not os.path.islink(full):
                if any(fnmatch.fnmatch(rel, p) for p in pats):
                    shutil.rmtree(full)
                elif not os.listdir(full):
                    os.rmdir(full)


def compress_man(destdir):
    """gzip man pages (fixed mtime, no name: reproducible); links follow."""
    top = os.path.join(destdir, "usr/share/man")
    for d, _dirs, files in os.walk(top):
        for fn in sorted(files):
            p = os.path.join(d, fn)
            if fn.endswith(".gz"):
                continue
            if os.path.islink(p):
                target = os.readlink(p)
                os.unlink(p)
                os.symlink(target if target.endswith(".gz") else target + ".gz", p + ".gz")
                continue
            with open(p, "rb") as f:
                data = f.read()
            mode = os.stat(p).st_mode & 0o7777
            with open(p + ".gz", "wb") as raw:
                with gzip.GzipFile(filename="", mode="wb", fileobj=raw, compresslevel=9, mtime=0) as z:
                    z.write(data)
            os.chmod(p + ".gz", mode)
            os.unlink(p)


def elf_deb_depends(destdir, files):
    """deb:<package> for every shared library the ELF files need (via dpkg -S)."""
    needed = set()
    for f in files:
        if f["type"] != "file":
            continue
        p = os.path.join(destdir, f["path"])
        with open(p, "rb") as fh:
            if fh.read(4) != b"\x7fELF":
                continue
        out = subprocess.run(["readelf", "-d", p], capture_output=True, text=True).stdout
        for line in out.splitlines():
            if "(NEEDED)" in line and "[" in line:
                needed.add(line.split("[", 1)[1].split("]", 1)[0])
    if not needed:
        return []
    cache = subprocess.run(["ldconfig", "-p"], capture_output=True, text=True).stdout
    paths = {}
    for line in cache.splitlines():
        line = line.strip()
        if "=>" in line and "x86-64" in line:
            lib, path = line.split(" ", 1)[0], line.rsplit("=> ", 1)[1]
            paths.setdefault(lib, path)
    debs = set()
    for lib in sorted(needed):
        path = paths.get(lib)
        if not path:
            raise BuildError(f"library {lib} is not in the build root's ld cache")
        r = subprocess.run(["dpkg", "-S", os.path.realpath(path)], capture_output=True, text=True)
        if r.returncode != 0:
            r = subprocess.run(["dpkg", "-S", path], capture_output=True, text=True)
        if r.returncode != 0:
            raise BuildError(f"no Debian package owns {path}")
        debs.add(r.stdout.split(":", 1)[0].split(",")[0].strip())
    return [f"deb:{d}" for d in sorted(debs)]


def make_manifest(r, destdir, version, sde, source_info):
    pkg = r["package"]
    files = [e for e in archive.scan_tree(destdir)
             if not (e["type"] == "dir" and any(t.startswith(e["path"] + "/") for t in SYSTEM_DIRS))]
    depends = list(pkg.get("depends", []))
    if pkg.get("auto_depends"):
        depends = sorted(set(depends) | set(elf_deb_depends(destdir, files)))
    cfg = list((r.get("files") or {}).get("config", []))
    doc = {"format": M.FORMAT, "name": pkg["name"], "version": version, "arch": pkg["arch"],
           "summary": pkg.get("summary", ""), "license": pkg.get("license", ""),
           "homepage": pkg.get("homepage", ""), "origin": pkg.get("origin", "upstream"),
           "depends": depends, "provides": pkg.get("provides", []),
           "conflicts": pkg.get("conflicts", []), "replaces_deb": pkg.get("replaces_deb", []),
           "config": cfg, "files": files, "actions": r.get("actions", []),
           "build": dict(source_info, recipe=pkg["name"], source_date_epoch=sde, builder=BUILDER)}
    return M.validate(doc)


def build(recipe_path, out, version=None, sde=None, sources=None, work=None, keep=False):
    r = load_recipe(recipe_path)
    pkg = r["package"]
    version = version or pkg["version"]
    if sde is None:
        sde = int(os.environ.get("SOURCE_DATE_EPOCH") or pkg.get("source_date_epoch") or 0)
    # A fixed work path: compilers embed paths, so it must be the same every build.
    work = work or os.path.join("/tmp", f"ppkg-build-{pkg['name']}")
    if os.path.exists(work):
        shutil.rmtree(work)
    os.makedirs(work)
    srcdir, destdir = os.path.join(work, "src"), os.path.join(work, "dest")
    os.makedirs(destdir)
    os.chmod(destdir, 0o755)
    src = r["source"]
    try:
        if src.get("url"):
            tb = fetch_source(src, sources or os.path.join(os.path.expanduser("~"), ".cache",
                                                           "portals-base", "sources"))
            unpack(tb, srcdir, int(src.get("strip", 1)))
            info = {"source_url": src["url"], "source_sha256": src["sha256"]}
        else:
            paths = src["repo"] if isinstance(src["repo"], list) else [src["repo"]]
            os.makedirs(srcdir)
            info = {"source_repo": paths, "source_tree_sha256": copy_repo(paths, srcdir)}
        run_steps(r, srcdir, destdir, work, version, sde)
        tidy(destdir, r)
        if (r.get("files") or {}).get("compress_man", True):
            compress_man(destdir)
        doc = make_manifest(r, destdir, version, sde, info)
        os.makedirs(out, exist_ok=True)
        path = os.path.join(out, M.file_name(doc))
        archive.write(destdir, doc, path, mtime=sde)
    finally:
        if not keep:
            shutil.rmtree(work, ignore_errors=True)
    log(f"{path}  {sha256(path)}  ({len(doc['files'])} entries)")
    return path


def main(argv=None):
    p = argparse.ArgumentParser(description="Build a recipe into a .ppkg")
    p.add_argument("recipe", help="recipe folder (or its recipe.toml)")
    p.add_argument("--out", default="out/ppkg")
    p.add_argument("--version")
    p.add_argument("--source-date-epoch", type=int)
    p.add_argument("--sources", help="download cache for source tarballs")
    p.add_argument("--work", help="work folder (default /tmp/ppkg-build-NAME)")
    p.add_argument("--keep-work", action="store_true")
    a = p.parse_args(argv)
    try:
        build(a.recipe, a.out, a.version, a.source_date_epoch, a.sources, a.work, a.keep_work)
    except (BuildError, M.ManifestError, archive.ArchiveError) as e:
        print(f"build: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
