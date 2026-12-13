#!/usr/bin/python3
"""Make, sign and check the Portals package repository (repo-N releases).

    repo.py index  --serial N --out DIR [--previous OLD/index.json] [--previous-tag repo-M]
                   [--valid-days D] FILE.ppkg...
        index.json for release repo-N: the given packages plus every package of
        the previous index that was not rebuilt with a new version (those keep
        pointing at the release that has them: ../repo-M/x.ppkg). Copies the new
        .ppkg files into DIR and lists them in DIR/upload.txt (the release assets).
    repo.py sign   --key PRIVATE.pem DIR       writes DIR/index.json.sig
    repo.py verify --pubkey PUBLIC.pem DIR     checks the signature and the index
    repo.py keygen PRIVATE.pem PUBLIC.pem      a new Ed25519 key pair

The private key is the GitHub Actions secret PORTALS_REPO_KEY (see DESIGN.md);
it is written to a temporary file only for `sign` and deleted right after.
"""
import argparse
import datetime
import json
import os
import posixpath
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "portals", "lib"))

from portals.pkg import archive, repo as R, sign, version as V  # noqa: E402


def carry_url(url, prev_tag):
    """URL of an entry of the previous index (relative to repo-M/) as seen from repo-N/."""
    if "://" in url:
        return url
    full = posixpath.normpath(posixpath.join("/", prev_tag, url))
    return posixpath.relpath(full, "/repo-new")


def cmd_index(a):
    os.makedirs(a.out, exist_ok=True)
    new = {}
    for p in a.files:
        doc = archive.Archive(p).manifest()
        key = (doc["name"], doc["arch"])
        if key in new and V.compare(new[key][0]["version"], doc["version"]) >= 0:
            continue
        new[key] = (doc, p)
    entries, upload = {}, []
    if a.previous:
        with open(a.previous, "rb") as f:
            prev = json.load(f)
        if not a.previous_tag:
            print("repo.py: --previous needs --previous-tag (the release it came from)", file=sys.stderr)
            return 2
        for e in prev.get("packages", []):
            e = dict(e, url=carry_url(e["url"], a.previous_tag))
            entries[(e["name"], e["arch"])] = e
    for key, (doc, p) in sorted(new.items()):
        old = entries.get(key)
        if old and old["version"] == doc["version"]:
            continue   # same version already published: keep the published file
        if old and V.compare(old["version"], doc["version"]) > 0:
            print(f"repo.py: {doc['name']} {doc['version']} is older than the published "
                  f"{old['version']}", file=sys.stderr)
            return 1
        dest = os.path.join(a.out, os.path.basename(p))
        if os.path.abspath(p) != os.path.abspath(dest):
            shutil.copyfile(p, dest)
        entries[key] = R.entry_for(dest, doc)
        upload.append(os.path.basename(p))
    now = datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0)
    if a.generated:
        now = datetime.datetime.fromisoformat(a.generated.replace("Z", "+00:00"))
    until = (now + datetime.timedelta(days=a.valid_days)).isoformat().replace("+00:00", "Z") \
        if a.valid_days else ""
    data = R.make_index(list(entries.values()), a.serial,
                        now.isoformat().replace("+00:00", "Z"), until)
    with open(os.path.join(a.out, "index.json"), "wb") as f:
        f.write(data)
    with open(os.path.join(a.out, "upload.txt"), "w") as f:
        f.write("".join(n + "\n" for n in sorted(upload)))
    print(f"repo.py: index {a.serial}: {len(entries)} packages, {len(upload)} new file(s)")
    return 0


def cmd_sign(a):
    with open(os.path.join(a.dir, "index.json"), "rb") as f:
        data = f.read()
    sig = sign.sign(data, a.key)
    with open(os.path.join(a.dir, "index.json.sig"), "wb") as f:
        f.write(sig)
    print("repo.py: signed index.json")
    return 0


def cmd_verify(a):
    with open(os.path.join(a.dir, "index.json"), "rb") as f:
        data = f.read()
    with open(os.path.join(a.dir, "index.json.sig"), "rb") as f:
        sig = f.read()
    sign.verify(data, sig, [a.pubkey])
    doc = R.check_index(json.loads(data))
    for e in doc["packages"]:
        local = os.path.join(a.dir, e["url"])
        if os.path.exists(local) and not R.Client._ok(local, e):
            print(f"repo.py: {e['file']} does not match the index", file=sys.stderr)
            return 1
    print(f"repo.py: index {doc['serial']} verified ({len(doc['packages'])} packages)")
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = p.add_subparsers(dest="cmd", required=True)
    i = sub.add_parser("index")
    i.add_argument("--serial", type=int, required=True)
    i.add_argument("--out", required=True)
    i.add_argument("--previous")
    i.add_argument("--previous-tag")
    i.add_argument("--valid-days", type=int, default=0)
    i.add_argument("--generated", help="fixed time (tests)")
    i.add_argument("files", nargs="*")
    s = sub.add_parser("sign")
    s.add_argument("--key", required=True)
    s.add_argument("dir")
    v = sub.add_parser("verify")
    v.add_argument("--pubkey", required=True)
    v.add_argument("dir")
    k = sub.add_parser("keygen")
    k.add_argument("private")
    k.add_argument("public")
    a = p.parse_args(argv)
    try:
        if a.cmd == "index":
            return cmd_index(a)
        if a.cmd == "sign":
            return cmd_sign(a)
        if a.cmd == "verify":
            return cmd_verify(a)
        sign.generate(a.private, a.public)
        print(f"repo.py: wrote {a.private} (secret) and {a.public}")
        return 0
    except (OSError, ValueError, R.RepoError, sign.SignatureError, archive.ArchiveError) as e:
        print(f"repo.py: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
