"""ZIP and tar support in Portals Files (no GUI)."""
import os
import sys
import tarfile
import tempfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))

from portals.files import archive  # noqa: E402


def make_tree(root):
    os.makedirs(os.path.join(root, "Photos", "2026"))
    with open(os.path.join(root, "Photos", "2026", "a.jpg"), "wb") as f:
        f.write(os.urandom(300_000))
    with open(os.path.join(root, "notes.txt"), "w") as f:
        f.write("hello\n" * 1000)


def test_compress_then_extract_round_trip():
    t = tempfile.mkdtemp()
    make_tree(t)
    srcs = [os.path.join(t, "Photos"), os.path.join(t, "notes.txt")]
    seen = []
    op = archive.ArchiveOperation("compress", srcs, progress=lambda d, n, name: seen.append((d, n)))
    op.run()
    assert not op.errors and op.created == [os.path.join(t, os.path.basename(t) + ".zip")]
    assert seen and seen[-1][0] == seen[-1][1] > 300_000
    with zipfile.ZipFile(op.dest) as z:
        names = sorted(z.namelist())
        assert "notes.txt" in names and "Photos/2026/a.jpg" in names
        assert z.getinfo("notes.txt").compress_type == zipfile.ZIP_DEFLATED
    # one file: named after it
    one = archive.ArchiveOperation("compress", [os.path.join(t, "notes.txt")])
    assert os.path.basename(one.dest) == "notes.zip"
    # extract into "<name>", then "<name> (2)"
    ex = archive.ArchiveOperation("extract", [op.dest]).run()
    assert not ex.errors and ex.dest == os.path.join(t, os.path.basename(t))
    with open(os.path.join(ex.dest, "Photos", "2026", "a.jpg"), "rb") as a, \
            open(os.path.join(t, "Photos", "2026", "a.jpg"), "rb") as b:
        assert a.read() == b.read()
    ex2 = archive.ArchiveOperation("extract", [op.dest]).run()
    assert ex2.dest.endswith(" (2)") and os.path.isdir(ex2.dest)


def test_unsafe_entries_are_skipped():
    t = tempfile.mkdtemp()
    bad = os.path.join(t, "bad.zip")
    with zipfile.ZipFile(bad, "w") as z:
        z.writestr("../escape.txt", "x")
        z.writestr("ok.txt", "fine")
    ex = archive.ArchiveOperation("extract", [bad]).run()
    assert not os.path.exists(os.path.join(t, "escape.txt"))
    assert os.path.exists(os.path.join(ex.dest, "ok.txt"))
    assert any("outside" in e for e in ex.errors)
    tb = os.path.join(t, "bad.tar.gz")
    with tarfile.open(tb, "w:gz") as tf:
        info = tarfile.TarInfo("../../evil")
        info.size = 1
        import io
        tf.addfile(info, io.BytesIO(b"x"))
        info = tarfile.TarInfo("good/file")
        info.size = 2
        tf.addfile(info, io.BytesIO(b"ok"))
    ex = archive.ArchiveOperation("extract", [tb]).run()
    assert ex.dest == os.path.join(t, "bad (2)")   # "bad" holds the zip above
    assert os.path.exists(os.path.join(ex.dest, "good", "file"))
    assert ex.errors


def test_cancel_and_broken_archive_leave_nothing_behind():
    t = tempfile.mkdtemp()
    make_tree(t)
    op = archive.ArchiveOperation("compress", [os.path.join(t, "Photos")])
    op.cancel()
    op.run()
    assert op.cancelled and not os.path.exists(op.dest) and op.created == []
    broken = os.path.join(t, "broken.zip")
    with open(broken, "wb") as f:
        f.write(b"PK\x03\x04 not really a zip")
    ex = archive.ArchiveOperation("extract", [broken]).run()
    assert ex.errors and not os.path.exists(ex.dest)


def test_kinds_and_names():
    assert archive.archive_kind("/x/a.ZIP") == "zip"
    assert archive.archive_kind("/x/a.tar.gz") == "tar"
    assert archive.archive_kind("/x/a.txt") is None
    assert archive.stem("/x/backup.tar.gz") == "backup"
    assert archive.stem("/x/My Files.zip") == "My Files"
