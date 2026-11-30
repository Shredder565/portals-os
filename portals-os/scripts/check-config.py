#!/usr/bin/env python3
"""Static checks on the Portals build config that run without Debian.

- Calamares YAML files parse and hold the Portals disk layout.
- Package lists have no duplicates.
- Hooks are executable shell scripts.
"""
import os
import sys

import yaml

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CAL = os.path.join(ROOT, "config/includes.chroot/usr/share/portals/calamares")
errors = []


def load(name):
    with open(os.path.join(CAL, name)) as f:
        return yaml.safe_load(f)


part = load("partition.conf")
if part.get("defaultFileSystemType") != "btrfs":
    errors.append("partition.conf: default filesystem must be btrfs")
if part.get("efi", {}).get("recommendedSize") != "1024MiB":
    errors.append("partition.conf: EFI partition must be 1024MiB")
if part.get("requiredPartitionTableType") != "gpt":
    errors.append("partition.conf: partition table must be GPT")

mount = load("mount.conf")
subvols = {s["subvolume"]: s["mountPoint"] for s in mount.get("btrfsSubvolumes", [])}
expected = {"/@": "/", "/@home": "/home", "/@capsules": "/var/lib/portals/capsules",
            "/@snapshots": "/.snapshots"}
for sv, mp in expected.items():
    if subvols.get(sv) != mp:
        errors.append(f"mount.conf: subvolume {sv} must mount at {mp}")
btrfs_opts = [m for m in mount.get("mountOptions", []) if m.get("filesystem") == "btrfs"]
if not btrfs_opts or "compress=zstd" not in btrfs_opts[0].get("options", []):
    errors.append("mount.conf: btrfs must mount with compress=zstd")

brand = load("branding/portals/branding.desc")
for key in ("productLogo", "productIcon", "productWelcome"):
    img = brand["images"][key]
    if not os.path.exists(os.path.join(CAL, "branding/portals", img)):
        errors.append(f"branding: missing image {img}")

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
