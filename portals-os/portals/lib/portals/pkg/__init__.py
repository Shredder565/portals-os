"""portals pkg: Portals' own package manager (Portals base, milestone 1).

Packages are .ppkg files (see archive.py and base/DESIGN.md): a tar.xz with
.ppkg/manifest.json first, then the files. The manager coexists with dpkg:
it never writes a path dpkg owns, and dpkg is kept from writing ours by the
apt guard (guard.py).

    version      Debian-compatible version comparison
    manifest     the manifest: parse, validate, dependency syntax
    archive      write (builder) and read (installer) .ppkg files
    db           the installed-package database in /var/lib/portals/pkg
    dpkgdb       read-only view of dpkg's database (owners, status)
    resolve      dependency resolution (small, greedy, no SAT)
    actions      the fixed set of declarative install actions (no shell)
    snapshot     the Btrfs/Snapper snapshot taken before every transaction
    transaction  stage, commit atomically, roll back on failure
    sign         ed25519 signatures of the repository index (openssl)
    repo         the signed static repository: index, mirrors, resumable downloads
    guard        apt hook: refuse .debs that would overwrite ppkg files
    updates      the hook `portals update` uses for ppkg packages
    cli          `portals pkg ...`
"""
