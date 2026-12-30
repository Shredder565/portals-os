"""QML types in one folder that need each other do not load ("Type X unavailable", an empty taskbar): there must be none."""
import collections
import pathlib
import re

SHARE = pathlib.Path(__file__).resolve().parent.parent / "share"


def code(path):
    s = path.read_text(encoding="utf-8")
    s = re.sub(r"/\*.*?\*/", " ", s, flags=re.S)
    return re.sub(r'//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', " ", s)


def test_no_cycles():
    folders = collections.defaultdict(dict)
    for f in SHARE.rglob("*.qml"):
        if f.stem[0].isupper():
            folders[f.parent][f.stem] = f
    assert folders
    bad = []
    for folder, files in folders.items():
        needs = {n: {w for w in re.findall(r"(?<![.\w])[A-Z]\w*", code(f)) if w in files and w != n} for n, f in files.items()}
        for start in needs:
            seen, todo = set(), list(needs[start])
            while todo:
                n = todo.pop()
                if n == start:
                    bad.append(f"{folder.relative_to(SHARE)}: {start}")
                    break
                if n not in seen:
                    seen.add(n)
                    todo += needs[n]
    assert not bad, "types that need each other: " + ", ".join(sorted(bad))
