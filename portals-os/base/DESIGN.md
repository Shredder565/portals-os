# Portals base: our own packages, package manager, builder and repository

> [!WARNING]
> **In early development and not meant to be used.** Test in a virtual machine only.

Portals today is Debian 13 ("trixie") packages put together by live-build, plus
our own components built as `.deb`s. "Portals base" replaces that step by
step with our own package format, package manager, build system and
repository. Two rules shape it:

- **Start light.** Milestone 1 is small and useful on its own while Debian
  still provides almost the whole system. Nothing about the shipped ISO has to
  change for it to be useful.
- **Not a multi-year rewrite.** Debian is replaced from the top down, a layer
  at a time, and each layer is a working state. Debian packages and Portals
  packages live side by side for as long as needed, without ever overwriting
  each other.

## 1. What milestone 1 is

| Path | What it is |
| --- | --- |
| `portals/lib/portals/pkg/` | `portals pkg`, the on-device package manager (Python standard library only) |
| `portals/tests/pkg/test_pkg.py` | unit tests (36) |
| `base/tools/build.py` | builds a recipe into a `.ppkg`, reproducibly |
| `base/tools/repo.py` | makes, signs and verifies the repository index; key generation |
| `base/tools/buildroot.sh` | makes a clean Debian 13 build root and builds a recipe inside it |
| `base/recipes/*/recipe.toml` | 7 recipes for our own components, 3 for upstream programs |
| `base/keys/portals-repo.pem` | placeholder for the public repository key (section 8) |
| `base/integration/` | apt guard and first-boot unit, shipped by the portals package once integrated |
| `base/build-base.yml` | draft GitHub workflow: build, test, sign, publish release `repo-N` |
| `base/tests/` | builder/repository tests and the end-to-end integration test |

What works now (tested here):

- Building all our own components except the compositor (needs wlroots 0.18, CI
  only) and three upstream programs (zstd 1.5.7, less 668, nano 8.4) from
  source; building twice gives byte-identical packages.
- Installing, upgrading and removing them with `portals pkg` on a root,
  transactionally, with rollback, with a signed repository served over HTTP.
- `portals pkg` already runs on a Portals system once `cli.py` routes to it
  (section 11). Until the signing key exists it installs local `.ppkg` files
  only; `refresh` refuses every index.

## 2. The package format: `.ppkg`

A `.ppkg` is a **tar.xz**:

```
.ppkg/manifest.json      always the first member
usr/...  etc/...         the files, sorted by path, owner root:root, mtime = SOURCE_DATE_EPOCH
```

- **xz, not zstd.** The package manager must run with `python3` alone. Python
  has `lzma` but no zstd before 3.14 (Debian 13 has 3.13), and shelling out to
  `zstd` for every install is a dependency the first package manager should not
  have. xz decompresses fast enough for our sizes (the portals package: 450 KB,
  same as its `.deb`). Switch to zstd when Python 3.14 is the base (format 2).
- Any `tar -xJf` can unpack a `.ppkg`, which helps when everything else is broken.
- The manifest is read without unpacking the rest; every member is checked
  against it (type, link target, size, sha256 while copying). A member not in
  the manifest, or a missing one, makes the package invalid.
- File names are `name_version_arch.ppkg`, with characters GitHub renames in
  release assets (`~ + :`) replaced by `.`.

### The manifest

```json
{"format": 1, "name": "less", "version": "668-1", "arch": "amd64",
 "summary": "...", "license": "...", "homepage": "...", "origin": "upstream",
 "depends": ["deb:libc6", "deb:libtinfo6"], "provides": ["pager"], "conflicts": [],
 "replaces_deb": ["less"], "config": [],
 "files": [{"path": "usr/bin/less", "type": "file", "mode": "0755", "size": 197336, "sha256": "..."},
           {"path": "usr/share/doc/less", "type": "dir", "mode": "0755"},
           {"path": "usr/bin/unzstd", "type": "link", "target": "zstd"}],
 "actions": [{"type": "alternative", "name": "pager", "link": "/usr/bin/pager",
              "path": "/usr/bin/less", "priority": 77}],
 "build": {"recipe": "less", "source_sha256": "...", "source_date_epoch": 1730505600,
           "builder": "portals-base-build/1"}}
```

- Versions use dpkg's ordering (epoch, `~`, revision), so Portals and Debian
  versions compare the same way. Our revision is the part after `-`.
- `depends`: `name (>= 1)`, alternatives with `|`. A `deb:` prefix means a
  **Debian** package, checked against dpkg's database. While Debian provides
  most of the system, packages say exactly which Debian packages they need; the
  builder fills these in automatically from the ELF files' libraries
  (`auto_depends`).
- Files may only go under `usr/ etc/ opt/ var/lib/ var/cache/`, never into
  `var/lib/dpkg`, `var/lib/apt`, `var/lib/portals/pkg` or `usr/local`. Paths are
  normalised, every parent folder is listed, set-id files cannot be
  world-writable. The top folders (`usr`, `etc`, ...) belong to the system, not
  to packages.
- `config`: files under `etc/` that the user may change. On upgrade a changed
  file is kept and the new version written next to it as `.ppkg-new` (like
  dpkg's conffiles); removal keeps changed files.

## 3. Actions instead of maintainer scripts

There are no shell scripts in packages. A package lists actions from a fixed
table; the package manager carries them out the same way every time and undoes
them on removal (`portals/lib/portals/pkg/actions.py`):

| Action | Install | Remove |
| --- | --- | --- |
| `systemd-enable` `units`, `scope: system/global` | `systemctl [--global] enable` | disable |
| `sysuser` `name, home, shell, comment, groups` | system user + group, added to existing groups | kept (files may still be owned by it), like Debian |
| `dir` `path, mode, owner, group` (only `/var /etc /srv`) | created with that mode | deleted if empty |
| `default-config` `path, from` | copied when missing | kept |
| `alternative` `name, link, path, priority` | `update-alternatives --install` | `--remove` |
| `trigger` `ldconfig, desktop-database, mime-database, glib-schemas, icon-cache, fontconfig, systemd-reload, initramfs, grub` | once per transaction, after all files | also on removal |
| `hook` `run: [argv], on: install/remove, may_fail` | **only packages with `origin: portals`**; the program must be a file of the package itself, `/usr/bin/portals` or `/usr/bin/python3`; no shell | `on: remove` hooks |

Hooks exist because the portals package still draws its wallpaper and boot
pictures at install time. They are meant to shrink to zero: the next step is
doing that work on first use instead. Third-party packages never get hooks.

When installing into another root (`--root DIR`, image builds) or with
`--defer-actions`, actions are written to `var/lib/portals/pkg/deferred.json`
and `portals pkg run-deferred` runs them later, in a chroot of the image or at
the first start (`portals-pkg-deferred.service`).

## 4. The package manager: `portals pkg`

```
portals pkg refresh | install NAME|FILE.ppkg... | remove NAME... | upgrade
            list [--available] | info | files NAME | owns PATH | verify [NAME...]
            recover | run-deferred | guard --apt
options: --root DIR --no-snapshot --defer-actions --force-overwrite --source URL --key FILE.pem --json
```

Database (inside the root it manages): `/var/lib/portals/pkg/`
`installed/<name>.json` (the manifest plus how and why it was installed),
`journal.json`, `deferred.json`, `repo/` (last verified index, its serial),
`cache/`, `lock` (flock). Every write is temp file + fsync + rename.

**Dependency resolution** is a greedy depth-first walk that takes the newest
version that fits: no SAT solver, because the repository has one version per
package per serial and a small, curated set. It reports exactly what is
missing; missing Debian packages come with the `apt install` command to run.
Removal is refused while another installed package needs the package.

**Transactions** (`transaction.py`), all-or-nothing:

1. **Check** every new path before touching anything: owned by dpkg (unless the
   package takes that Debian package over), owned by another ppkg package, or an
   unowned existing file (allowed only if identical, or with `--force-overwrite`).
2. **Snapshot:** Snapper `pre` snapshot of `/`, the same call as `portals update`,
   looked up again with `portals.boot.snapshots` so it appears in Advanced
   startup and `portals boot restore N` works. No Snapper configuration → refused
   unless `--no-snapshot`. Not taken for `--root`. The matching `post` snapshot is
   taken at the end.
3. **Stage:** each file is unpacked next to its target as
   `.ppkg-new.<name>.<txid>` and checked against its sha256 (mode set only after
   the check, owner root).
4. **Journal:** every planned change and its backup name, fsynced.
5. **Commit:** old file → hard link `.ppkg-old.<name>.<txid>`, then
   `rename(new, target)`: every path flips atomically and never goes missing.
   Files the new version dropped are renamed to backups.
6. **Database**, then **actions** and triggers.
7. **Clean:** backups, empty folders the package owned, journal.

Any failure in 3–6 (bad checksum, full disk, a failing action) puts every
file and database record back from the journal and re-runs triggers. A
crash is rolled back the same way by the next `portals pkg` command
(`recover`). The pre snapshot remains as the last resort.

### Living next to dpkg

- **ppkg never overwrites dpkg's files.** Ownership comes from
  `/var/lib/dpkg/info/*.list` and `/var/lib/dpkg/diversions`, compared in
  canonical form (Debian 13 is merged-/usr: dpkg may list `/bin/ls` for
  `/usr/bin/ls`). Shared folders are fine.
- **dpkg is kept from overwriting ppkg's files** by an apt hook
  (`/etc/apt/apt.conf.d/50portals-pkg-guard`, `DPkg::Pre-Install-Pkgs`): before
  dpkg runs, `portals pkg guard --apt` lists the files of every `.deb` apt is
  about to install and stops apt if one is a ppkg file. It costs nothing while no
  ppkg package is installed. A bare `dpkg -i` bypasses apt and is not guarded
  (documented limitation).

### Taking a Debian package over (`replaces_deb`)

This is how the Debian share shrinks. A ppkg package that lists
`replaces_deb: ["less"]` may install over Debian's `less`. During its first
install the package manager (`dpkgdb.handover`):

1. builds an empty `.deb` named `less`, version `<ppkg version>+ppkg`, with
   `dpkg-deb` and installs it with `dpkg`: dpkg removes the old files (running
   the old package's *upgrade* scripts, not its *remove* ones), and every Debian
   package that depends on `less` stays satisfied;
2. puts `less` on hold so `apt upgrade` does not bring the real one back;
3. installs the ppkg files.

Files of the Debian package that the ppkg does not have disappear (e.g.
`lessfile`); each recipe says which ones it drops. Undoing a takeover is
`portals boot restore N` with the snapshot taken first, or by hand
`portals pkg remove less && apt install --reinstall less` after `apt-mark unhold less`.

## 5. The repository

A static file tree, one GitHub release per **serial** N (tag `repo-N`):

```
repo-N/index.json          all packages (newest version of each)
repo-N/index.json.sig      raw Ed25519 signature of index.json
repo-N/<name>_<ver>_<arch>.ppkg    only the packages that are new in N
```

Unchanged packages are not uploaded again: the index points at the release
that has them with a relative URL (`../repo-3/less_668-1_amd64.ppkg`). So old
`repo-N` releases must not be deleted (unlike the other release kinds, which
keep 5); a full re-upload can be done any time by publishing every package
in one release.

```json
{"format": 1, "origin": "portals-base", "serial": 7, "generated": "...", "valid_until": "",
 "packages": [{"name", "version", "arch", "summary", "depends", "provides", "conflicts",
               "replaces_deb", "origin", "size", "sha256", "file", "url"}]}
```

Client (`repo.py`):

- **Sources** from `/etc/portals/pkg/sources.json` (`{"sources": [...]}`), tried in
  order; default `github:Shredder565/portals-os` (newest `repo-N` with a signed
  index, via the GitHub API) — a mirror is any HTTPS folder with the same tree
  (`https://mirror/portals/latest/` holding the newest index).
- **Signature**: `openssl pkeyutl -verify -rawin` with the keys in
  `/usr/share/portals/pkg/keys/*.pem` (shipped in the portals package) and
  `/etc/portals/pkg/keys/*.pem` (added by an administrator). openssl is always
  there (Debian's `ca-certificates` depends on it) and OpenSSL 3 handles Ed25519
  directly; `ssh-keygen -Y` would need openssh-client. Any trusted key is enough,
  so a new key can be shipped one release before it signs.
- **No rollback / freeze:** the serial may never go down (a mirror cannot serve
  an old index with known-bad packages); optional `valid_until`.
- **Downloads** resume (`.part` + HTTP `Range`), fall back to the next source,
  and are checked against size and sha256 from the signed index. The index
  signs the packages; packages are not signed one by one.

## 6. Recipes and the builder

`base/recipes/<name>/recipe.toml` (TOML: Python 3.11+ reads it with `tomllib`):

```toml
[package]          # name, version, arch, summary, license, homepage, origin,
                   # depends, provides, conflicts, replaces_deb, auto_depends, source_date_epoch
[source]           # url + mirrors + sha256 + strip   OR   repo = ["folders", "of", "this", "repo"]
[build]            # steps (sh -eu), env, needs (Debian build dependencies), dir
[files]            # exclude (fnmatch), config, compress_man (default true)
[[actions]]        # section 3
```

`python3 base/tools/build.py RECIPE --out DIR [--version V] [--source-date-epoch N]`
runs in the **clean Debian 13 build root**: the `debian:trixie` container in
CI, or `sudo sh base/tools/buildroot.sh create DIR` + `buildroot.sh build DIR
RECIPE OUT` locally (copies, never mounts, the repository into the root).

Reproducibility: the source is pinned by sha256 (or is this repository's
tree, copied); steps run with a fixed `PATH`, `HOME`, `LC_ALL=C.UTF-8`,
`TZ=UTC`, `umask 022`, `SOURCE_DATE_EPOCH` and a fixed work folder
(`/tmp/ppkg-build-NAME`, remapped out of binaries with
`-ffile-prefix-map`/`--remap-path-prefix`); the archive has sorted members,
`root:root`, mtime = `SOURCE_DATE_EPOCH`, GNU tar format, and gzip'd man pages
with no timestamps. Tested: portals, zstd and less build byte-identically twice.

Recipes in milestone 1:

| Recipe | Source | Notes |
| --- | --- | --- |
| portals | `portals/` | built by `portals/build-deb.sh` and unpacked, so .deb and .ppkg never drift; maintainer scripts become actions; `replaces_deb: portals` |
| portals-term-core, portals-launch, portals-splash | `rust/` | cargo; portals-launch is an alternative for `/usr/bin/portals-run` instead of a dpkg-divert |
| portals-bootmgr, portals-core | `bootmgr/`, `core/` | mingw-w64 |
| portals-compositor | `compositor/` | meson, wlroots 0.18 (CI only) |
| zstd 1.5.7, less 668, nano 8.4 | upstream tarballs, Debian/Ubuntu orig tarballs as mirrors | each takes over the Debian package of the same version |

## 7. Updates: `portals update` with ppkg

`portals update` stays the one place for updates and keeps doing apt for
Debian packages. Portals packages become one more item of the same pending
update (`portals/lib/portals/pkg/updates.py`):

- `Agent.check()`: kinds of GitHub `.deb` releases that ppkg now owns
  (`handed_over()`, e.g. `portals` once the portals ppkg is installed) are not
  fetched as `.deb`s any more.
- `Agent.download()`: after apt's plan, `updates.download()` refreshes the index
  and downloads every ppkg upgrade; it adds `{"kind": "ppkg", "packages": [...],
  "files": [...], "title": "N Portals package updates"}` to the pending items. It
  does nothing (no network) while no ppkg package is installed.
- `Agent.offline_install()`: after apt installed its part, inside the **same**
  Snapper pre snapshot, `updates.install()` installs the files (no snapshot of
  its own). If it fails, it has already undone its own changes, and the agent rolls
  back the whole update exactly as for an apt failure.

The exact edits are in section 11.

## 8. Signing key (you create it; nobody else ever sees it)

The repository is signed in GitHub Actions with the secret `PORTALS_REPO_KEY`.
Make the key on your own computer (Linux, WSL, or Git Bash on Windows, which
has openssl), in the repository folder:

```sh
openssl genpkey -algorithm ed25519 -out portals-repo.key
openssl pkey -in portals-repo.key -pubout -out portals-os/base/keys/portals-repo.pem
gh secret set PORTALS_REPO_KEY --repo Shredder565/portals-os < portals-repo.key
```

(or paste the content of `portals-repo.key` at GitHub → Settings → Secrets and
variables → Actions → New repository secret, name `PORTALS_REPO_KEY`). Commit
only `base/keys/portals-repo.pem` (the public key). Keep `portals-repo.key` in a
password manager or on an offline USB stick and delete the working copy;
never commit it. Losing it means shipping a new public key in a portals update
before the next index can be signed with a new private key.

## 9. Tests

```
python3 portals/tests/pkg/test_pkg.py        # 36 unit tests, < 2 s
python3 base/tests/test_build.py             # builder + repository tools
python3 base/tests/test_integration.py       # end to end with the real portals package
PPKG_BUILD_ROOT=/srv/base-root python3 base/tests/test_integration.py ThirdParty   # as root
```

Unit: manifest validation, versions, resolver, dpkg ownership with a fake dpkg
database (merged-/usr, diversions), the database, transactions and rollback in
a fake root with a fake snapshotter (action failure, damaged payload, crash
half-way through a commit), handover, deferred actions, Snapper calls,
signatures (throwaway key), repository client against a local HTTP server
(mirror fallback, bad signature, serial rollback, interrupted download +
resume, cache tampering, relative URLs, GitHub release lookup), the apt guard,
the CLI, the update hook. Integration: builds `portals` twice (identical),
compares its files with the `.deb`'s, publishes a signed index, installs with
`portals pkg --root`, verifies, upgrades through `repo-2` keeping a changed
config file, refuses an older index, removes, checks nothing is left. Third
party: zstd built twice in a clean build root (identical), installed,
verified, removed.

## 10. Gaps (honest)

- The portals package's postinst does more than the actions can express: the
  dpkg-divert of Plasma's desktop defaults and lock screen, the SDDM theme, the
  one-time switch to portals-login, Plymouth's default theme. Until a
  `portals setup` command does these (idempotently, from a unit or a hook), the
  `.deb` stays the shipped form of portals, and the ppkg is for testing.
- Handing over a Debian package removes it with its *upgrade* path; obsolete
  conffiles of the old package stay registered with dpkg.
- `dpkg -i` without apt is not guarded.
- No delta updates, no per-package signatures (the signed index covers them),
  no multi-arch.
- The resolver will need backtracking once the set grows past a few hundred
  packages with real version constraints between them; the interface stays.

## 11. Integration (changes to existing files, not made by this milestone)

1. `portals/lib/portals/cli.py`: route `portals pkg` and list it in the help
   (exact text in the hand-over notes).
2. `portals/build-deb.sh`: the `pkg/` subpackage is already copied by the
   existing loop over `lib/portals/*/`. Add: trusted keys from `base/keys/*.pem`
   (only real PEM files) to `/usr/share/portals/pkg/keys/`, the apt guard to
   `/etc/apt/apt.conf.d/50portals-pkg-guard`, `portals-pkg-deferred.service`
   (enabled in postinst), and `openssl` to Depends.
3. `portals/lib/portals/updates/agent.py`: the three hooks of section 7.
4. `.github/workflows/build-base.yml` from `base/build-base.yml`, after the key exists.

## 12. Roadmap: how the Debian share shrinks

Today the ISO is an estimated 1,500–2,000 Debian binary packages (roughly 700–900
source packages; 80 named in `config/package-lists/`, the rest pulled in as
dependencies) around 10 of ours. Measure it from a CI build with
`dpkg-query -W | wc -l` before planning milestone 5. Estimates below are for one or two people working with
AI help; they are guesses, and the later layers are the expensive ones.

| Milestone | What moves to Portals base | Debian share after | Effort |
| --- | --- | --- | --- |
| **1 (this)** | format, manager, repo, builder; our 7 components + 3 small programs | ~99.5% | done |
| **2: ship it** | `portals setup` replaces the remaining postinst work; portals, runtime (Wine), kernel and boot manager are delivered as ppkg; `portals update` uses ppkg for them; ISO installs them with `portals pkg --root` in a live-build hook | ~99% | 3–6 weeks |
| **3: own image builder** | `base/tools/image.py`: debootstrap-free image from a package list: Debian `.deb`s unpacked by our own code (from the pinned snapshot) + ppkg on top, Btrfs subvolumes, systemd-boot/portalsboot, squashfs + ISO with xorriso. live-build and Calamares' unpackfs step retire. Debian packages are still used, but Portals decides the image | ~98% (same packages, our assembly) | 1–2 months |
| **4: toolchain bootstrap** | gcc, binutils, glibc, make, Python, Rust built by our recipes inside the Debian build root, then rebuilt with themselves (stage 2) so the build root no longer needs Debian's toolchain | ~96% | 2–3 months |
| **5: core userland** | ~150 source packages: coreutils, util-linux, bash, systemd, dbus, openssl, zlib/xz/zstd, ncurses, readline, pam, shadow, NetworkManager, PipeWire, firmware; dpkg itself goes from the running system (the handover mechanism, run on everything) | ~75% by count, the bootable base is ours | 4–6 months |
| **6: graphics stack** | Mesa, libdrm, Wayland, wlroots, X libs/Xwayland, fontconfig/freetype/harfbuzz, Vulkan loader; Mesa is the one we update most often (GPUs) | ~60% | 2–3 months |
| **7: Qt and KDE** | Qt 6 (~25 modules) and the parts of KDE Frameworks/Plasma still used by the shell; shrinks as the Portals shell and compositor replace Plasma | ~20% | 4–8 months (less if Plasma goes first) |
| **8: the long tail** | the remaining ~400 packages (Python modules, fonts, CUPS, Bluetooth, Calamares replacement = `portals os-install`) | 0% | 3–6 months |

Total: roughly 1.5–2.5 years of part-time work to reach zero, but every step
before that is a shipped, working Portals. Size: today's ISO is about 1.8 GB;
dropping Plasma for the Portals shell (milestone 7) is what makes it smaller,
not the package format. The repository needs a few GB of release assets, well
within GitHub's limits (2 GB per file).

What makes this affordable: we rebuild only what we ship (a few hundred source
packages instead of Debian's 35,000); recipes for upstream sources are short
(less, nano and zstd are 30–40 lines each); and Debian's own packaging stays
the reference for configure flags and patches.
