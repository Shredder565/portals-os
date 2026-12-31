"""Every icon a Portals program names with a portals- name must be in the package (else: a blank page in the taskbar)."""
import pathlib
import re

SHARE = pathlib.Path(__file__).resolve().parent.parent / "share"


def test_own_icons_exist():
    have = {f.stem for f in SHARE.rglob("*.svg")} | {f.stem for f in SHARE.rglob("*.png")}
    want = {m for f in SHARE.rglob("*.desktop") if f.is_file() for m in re.findall(r"^Icon=(portals-[\w-]+)$", f.read_text(encoding="utf-8"), re.M)}
    assert want and not want - have, sorted(want - have)
