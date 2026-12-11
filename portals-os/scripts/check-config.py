#!/usr/bin/env python3
"""Static checks on the Portals build config that run without Debian.

- The Portals installer (portals os-install) holds the Portals disk layout.
- Calamares is gone: Portals installs with its own installer.
- Package lists have no duplicates.
- Hooks are executable shell scripts.
"""
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "portals", "lib"))
errors = []

from portals.osinstall import plan  # noqa: E402

subvols = dict(plan.SUBVOLUMES)
expected = {"@": "/", "@home": "/home", "@capsules": "/var/lib/portals/capsules",
            "@snapshots": "/.snapshots"}
for sv, mp in expected.items():
    if subvols.get(sv) != mp:
        errors.append(f"installer: subvolume {sv} must mount at {mp}")
if "compress=zstd" not in plan.BTRFS_OPTS:
    errors.append("installer: btrfs must mount with compress=zstd")

seen = {}
lists = os.path.join(ROOT, "config/package-lists")
for name in sorted(os.listdir(lists)):
    with open(os.path.join(lists, name)) as f:
        for line in f:
            pkg = line.split("#", 1)[0].strip()
            if not pkg:
                continue
            if pkg in seen:
                errors.append(f"package {pkg} listed in both {seen[pkg]} and {name}")
            if pkg.startswith("calamares"):
                errors.append(f"{name}: {pkg} is no longer used (Portals has its own installer)")
            seen[pkg] = name

hooks = os.path.join(ROOT, "config/hooks/normal")
for name in sorted(os.listdir(hooks)):
    path = os.path.join(hooks, name)
    if not os.access(path, os.X_OK):
        errors.append(f"hook {name} is not executable")
    with open(path) as f:
        if not f.readline().startswith("#!/bin/sh"):
            errors.append(f"hook {name} must start with #!/bin/sh")

if errors:
    print("\n".join(errors))
    sys.exit(1)
print(f"config ok: {len(seen)} packages, {len(subvols)} subvolumes, "
      f"{len(os.listdir(hooks))} hooks")
