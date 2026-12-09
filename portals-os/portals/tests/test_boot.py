#!/usr/bin/python3
"""Tests for starting Portals: splash, boot menu, "Advanced startup".

    python3 portals/tests/test_boot.py

No root needed; nothing outside temp folders is written except the preview
pictures in tests/boot/screens/. GRUB's own tools (grub-script-check,
grub-mkfont) are used when found on PATH or in $PORTALS_TEST_GRUB_BIN.
"""
import configparser
import contextlib
import datetime
import glob
import io
import json
import os
import py_compile
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.dont_write_bytecode = True
os.environ["PYTHONDONTWRITEBYTECODE"] = "1"

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(HERE)
LIB = os.path.join(TOP, "lib")
SHARE = os.path.join(TOP, "share")
SCREENS = os.path.join(HERE, "boot", "screens")
sys.path.insert(0, LIB)

from PIL import Image, ImageDraw  # noqa: E402

from portals.boot import assets, cli, restore, snapshots  # noqa: E402

PLY_DIR = os.path.join(SHARE, "plymouth", "portals")
SCRIPT = os.path.join(PLY_DIR, "portals.script")
GRUB_D = os.path.join(SHARE, "grub", "grub.d")
GEN = os.path.join(GRUB_D, "42_portals_snapshots")
MENU = os.path.join(GRUB_D, "01_portals_menu")
THEME = os.path.join(SHARE, "grub", "theme", "theme.txt")
UUID = "0b5c9a1e-1111-4222-8333-944455556666"

SHELL_SCRIPTS = [
    MENU, GEN,
    os.path.join(SHARE, "grub", "initramfs-tools", "hooks", "portals-snapshot"),
    os.path.join(SHARE, "grub", "initramfs-tools", "scripts", "local-bottom", "portals-snapshot"),
    os.path.join(SHARE, "grub", "build-deb-boot.sh"),
    os.path.join(SHARE, "grub", "postinst-boot.sh"),
    os.path.join(SHARE, "grub", "postrm-boot.sh"),
]


def open_img(path):
    with Image.open(path) as im:
        im.load()
        return im.copy()


def grub_tool(name):
    extra = os.environ.get("PORTALS_TEST_GRUB_BIN")
    if extra and os.path.isfile(os.path.join(extra, name)):
        return os.path.join(extra, name)
    return shutil.which(name)


def strip_script(text):
    """Plymouth script without comments and string contents (for structure checks)."""
    text = re.sub(r'"(\\.|[^"\\])*"', '""', text)
    return re.sub(r"#[^\n]*", "", text)


# ---------------------------------------------------------------- Plymouth

class Plymouth(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        cls.made = assets.make_plymouth(cls.tmp)
        with open(SCRIPT) as f:
            cls.script = f.read()

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp)

    def img(self, name):
        return open_img(os.path.join(self.tmp, name))

    def test_logo_sizes(self):
        for s in assets.LOGO_SIZES:
            im = self.img(f"logo-{s}.png")
            self.assertEqual(im.size, (s, s))
            self.assertEqual(im.mode, "RGBA")
            # Corners are transparent (rounded tile), the middle of the door is brown,
            # the doorway frame cream, the tile pumpkin.
            self.assertEqual(im.getpixel((0, 0))[3], 0)
            k = s / 64
            door = im.getpixel((int(32 * k), int(45 * k)))[:3]
            frame = im.getpixel((int(23 * k), int(45 * k)))[:3]
            tile = im.getpixel((int(10 * k), int(32 * k)))[:3]
            self.assertLess(sum(abs(a - b) for a, b in zip(door, assets.DOOR)), 30)
            self.assertLess(sum(abs(a - b) for a, b in zip(frame, assets.CREAM)), 30)
            self.assertGreater(tile[0], 200)
            self.assertLess(tile[2], 80)

    def test_other_pictures(self):
        self.assertEqual(self.img("dot.png").size, (assets.DOT_SIZE, assets.DOT_SIZE))
        self.assertEqual(self.img("entry.png").size, (360, 44))
        for key in assets.TEXTS:
            one = self.img(f"text-{key}.png")
            two = self.img(f"text-{key}@2x.png")
            self.assertGreater(one.size[0], 10)
            self.assertTrue(20 <= one.size[1] <= 40, one.size)
            self.assertAlmostEqual(two.size[1] / one.size[1], 2, delta=0.25)
        for ch in list("0123456789") + ["percent"]:
            self.assertTrue(os.path.isfile(os.path.join(self.tmp, f"char-{ch}@2x.png")))
        self.assertEqual(sorted(self.made), sorted(os.listdir(self.tmp)))

    def test_theme_file(self):
        cp = configparser.ConfigParser()
        cp.optionxform = str
        cp.read(os.path.join(PLY_DIR, "portals.plymouth"))
        self.assertEqual(cp["Plymouth Theme"]["ModuleName"], "script")
        self.assertEqual(cp["Plymouth Theme"]["Name"], "Portals")
        self.assertEqual(cp["script"]["ImageDir"], "/usr/share/plymouth/themes/portals")
        self.assertEqual(cp["script"]["ScriptFile"],
                         "/usr/share/plymouth/themes/portals/portals.script")
        self.assertTrue(os.path.isfile(SCRIPT))

    def test_script_structure(self):
        code = strip_script(self.script)
        for a, b in ("{}", "()", "[]"):
            self.assertEqual(code.count(a), code.count(b), f"unbalanced {a}{b}")
        depth = 0
        for ch in code:
            depth += {"{": 1, "}": -1}.get(ch, 0)
            self.assertGreaterEqual(depth, 0)
        # Every called function is defined in the script or is a Plymouth built-in.
        defined = set(re.findall(r"\bfun\s+(\w+)", code))
        builtins = {"Image", "Sprite", "if", "for", "while", "return", "fun"}
        for name in re.findall(r"(?<![.\w])(\w+)\s*\(", code):
            self.assertIn(name, defined | builtins, f"unknown function {name}()")
        # Only callbacks the script module has (see script.so in plymouth 24.004).
        known = {"SetRefreshFunction", "SetDisplayNormalFunction", "SetDisplayPasswordFunction",
                 "SetDisplayQuestionFunction", "SetSystemUpdateFunction", "SetDisplayMessageFunction",
                 "SetHideMessageFunction", "SetQuitFunction", "SetBootProgressFunction",
                 "SetRootMountedFunction", "SetKeyboardInputFunction", "SetUpdateStatusFunction"}
        for name in re.findall(r"Plymouth\.(Set\w+)", code):
            self.assertIn(name, known)
        for name in re.findall(r"Plymouth\.Set\w+\s*\(\s*(\w+)\s*\)", code):
            self.assertIn(name, defined)
        # Statements end with ';' (a line ending in a value or ')' that is not a
        # control line or followed by a block).
        lines = [ln.strip() for ln in code.splitlines() if ln.strip()]
        for i, ln in enumerate(lines):
            if re.match(r"^(if|for|while|else|fun)\b", ln) or ln in ("{", "}"):
                continue
            self.assertTrue(ln.endswith((";", "{", "}")), f"missing ';': {ln}")

    def test_script_pictures_exist(self):
        names = set(re.findall(r'Image\("([\w.@-]+\.png)"\)', self.script))
        for base, rest in re.findall(r'Image\("([\w-]+)" \+ suffix \+ "(\.png)"\)', self.script):
            names |= {base + rest, base + "@2x" + rest}
        for key in re.findall(r'load_text\("([\w-]+)"\)', self.script):
            names |= {f"text-{key}.png", f"text-{key}@2x.png"}
        self.assertIn("text-updates.png", names)
        self.assertIn("char-7@2x.png", names)
        for n in names:
            self.assertTrue(os.path.isfile(os.path.join(self.tmp, n)), n)

    def test_spinner_numbers_match(self):
        for key, value in (("count", assets.SPINNER_DOTS), ("period", assets.SPINNER_PERIOD),
                           ("delay", assets.SPINNER_DELAY), ("ease", assets.SPINNER_EASE)):
            m = re.search(rf"spinner\.{key} = ([\d.]+);", self.script)
            self.assertEqual(float(m.group(1)), float(value), key)

    def test_modes(self):
        for mode in ("updates", "system-upgrade", "shutdown", "reboot"):
            self.assertIn(f'"{mode}"', self.script)


# ---------------------------------------------------------------- GRUB theme

def parse_theme(path):
    """theme.txt -> (globals dict, [(type, props)])."""
    glob_, comps, cur = {}, [], None
    with open(path) as f:
        for raw in f:
            ln = raw.strip()
            if not ln or ln.startswith("#"):
                continue
            m = re.match(r"^\+\s*(\w+)\s*\{$", ln)
            if m:
                cur = (m.group(1), {})
                comps.append(cur)
                continue
            if ln == "}":
                cur = None
                continue
            if cur is not None:
                k, v = (x.strip() for x in ln.split("=", 1))
                cur[1][k] = v.strip('"')
            else:
                k, v = (x.strip() for x in ln.split(":", 1))
                glob_[k] = v.strip('"')
    return glob_, comps


def theme_value(expr, total):
    """GRUB's '50%-48' style positions."""
    v = 0.0
    for sign, num, pct in re.findall(r"([+-]?)\s*(\d+(?:\.\d+)?)(%?)", expr):
        n = float(num) * (total / 100.0 if pct else 1)
        v += -n if sign == "-" else n
    return int(round(v))


class GrubTheme(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        cls.made = assets.make_grub(cls.tmp, fonts=False)
        cls.glob, cls.comps = parse_theme(THEME)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp)

    def test_pictures(self):
        bg = open_img(os.path.join(self.tmp, "background.png"))
        self.assertEqual(bg.size, (1920, 1080))
        self.assertEqual(open_img(os.path.join(self.tmp, "logo.png")).size, (96, 96))
        for k in ("nw", "n", "ne", "w", "c", "e", "sw", "s", "se"):
            im = open_img(os.path.join(self.tmp, f"select_{k}.png"))
            self.assertEqual(im.size[0] * im.size[1] > 0, True)
        self.assertEqual(open_img(os.path.join(self.tmp, "select_c.png")).size, (1, 1))
        self.assertEqual(open_img(os.path.join(self.tmp, "select_nw.png")).size, (8, 8))

    def test_theme_refers_to_made_files_and_fonts(self):
        self.assertTrue(os.path.isfile(os.path.join(self.tmp, self.glob["desktop-image"])))
        fonts = {f"Portals {s.capitalize()} {n}" for s, n in assets.GRUB_FONTS}
        used = {self.glob["terminal-font"], self.glob["message-font"]}
        for kind, props in self.comps:
            if kind == "image":
                self.assertTrue(os.path.isfile(os.path.join(self.tmp, props["file"])))
            if "selected_item_pixmap_style" in props:
                pat = props["selected_item_pixmap_style"]
                self.assertEqual(len(glob.glob(os.path.join(self.tmp, pat))), 9)
            used |= {v for k, v in props.items() if k.endswith("font")}
        self.assertLessEqual(used, fonts)
        kinds = [k for k, _ in self.comps]
        self.assertIn("boot_menu", kinds)
        self.assertIn("__timeout__", [p.get("id") for _, p in self.comps])

    def test_fonts_with_grub_mkfont(self):
        mkfont = grub_tool("grub-mkfont")
        if not mkfont or not assets.font_path("regular"):
            self.skipTest("grub-mkfont or a TTF font is not available")
        with tempfile.TemporaryDirectory() as d:
            with mock.patch("shutil.which", return_value=mkfont):
                made = assets.make_grub_fonts(d)
            self.assertEqual(len(made), len(assets.GRUB_FONTS))
            for (style, size), name in zip(assets.GRUB_FONTS, made):
                with open(os.path.join(d, name), "rb") as f:
                    head = f.read(64)
                self.assertTrue(head.startswith(b"FILE\x00\x00\x00\x04PFF2NAME"))
                self.assertIn(f"Portals {style.capitalize()} {size}".encode(), head)
                self.assertLess(os.path.getsize(os.path.join(d, name)), 120_000)


# ---------------------------------------------------------------- snapshots

INFO = """<?xml version="1.0"?>
<snapshot>
  <type>{type}</type>
  <num>{num}</num>
  <date>{date}</date>
  {pre}<description>{desc}</description>
  <cleanup>number</cleanup>
</snapshot>
"""


def fake_snapshots(root, entries):
    """entries: (num, type, desc, kernels) -> a /.snapshots tree."""
    sd = os.path.join(root, ".snapshots")
    for num, typ, desc, kernels in entries:
        d = os.path.join(sd, str(num))
        os.makedirs(os.path.join(d, "snapshot", "boot"))
        pre = f"<pre_num>{num - 1}</pre_num>\n  " if typ == "post" else ""
        with open(os.path.join(d, "info.xml"), "w") as f:
            f.write(INFO.format(type=typ, num=num, date=f"2026-12-0{num % 9 + 1} 10:2{num % 10}:00",
                                pre=pre, desc=desc))
        for k in kernels:
            for name in (f"vmlinuz-{k}", f"initrd.img-{k}"):
                open(os.path.join(d, "snapshot", "boot", name), "w").close()
    return sd


SNAPS = [
    (0, "single", "current", ["6.12.9+deb13-amd64"]),
    (1, "single", "first root filesystem", ["6.12.9+deb13-amd64"]),
    (5, "pre", "apt", ["6.12.9+deb13-amd64", "6.12.10+deb13-amd64"]),
    (6, "post", "apt", ["6.12.10+deb13-amd64"]),
    (12, "single", "Tom's &amp; Ann's backup", ["6.12.10+deb13-amd64"]),
    (13, "single", "broken: no kernel", []),
]


class Generator(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.snapdir = fake_snapshots(self.tmp, SNAPS)
        os.makedirs(os.path.join(self.tmp, "13", "nothing"), exist_ok=True)
        self.bin = os.path.join(self.tmp, "bin")
        os.makedirs(self.bin)
        self.fs = os.path.join(self.tmp, "fs")
        with open(self.fs, "w") as f:
            f.write("btrfs\n")
        self.fake("grub-probe", f"""#!/bin/sh
case "$1" in
--target=fs) cat '{self.fs}' ;;
--target=fs_uuid) echo {UUID} ;;
*) exit 1 ;;
esac
""")
        self.fake("grub-mkrelpath", "#!/bin/sh\necho /@snapshots\n")
        self.defaults = os.path.join(self.tmp, "default-grub")
        with open(self.defaults, "w") as f:
            f.write('GRUB_CMDLINE_LINUX=""\nGRUB_CMDLINE_LINUX_DEFAULT="quiet"\n')
        os.makedirs(self.defaults + ".d")
        with open(os.path.join(self.defaults + ".d", "portals.cfg"), "w") as f:
            f.write('GRUB_CMDLINE_LINUX_DEFAULT="quiet splash loglevel=3"\nGRUB_PORTALS_SNAPSHOTS=3\n')
        self.cfg = os.path.join(self.tmp, "grub", "portals-snapshots.cfg")
        os.makedirs(os.path.dirname(self.cfg))

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def fake(self, name, text):
        p = os.path.join(self.bin, name)
        with open(p, "w") as f:
            f.write(text)
        os.chmod(p, 0o755)

    def run_gen(self, *args, **env_extra):
        env = dict(os.environ, PATH=self.bin + os.pathsep + os.environ["PATH"],
                   PORTALS_SNAPSHOTS_DIR=self.snapdir, PORTALS_GRUB_DIR=os.path.dirname(self.cfg),
                   PORTALS_GRUB_DEFAULTS=self.defaults, **env_extra)
        r = subprocess.run(["sh", GEN, *args], capture_output=True, text=True, env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout

    def read_cfg(self):
        with open(self.cfg) as f:
            return f.read()

    def test_entries(self):
        out = self.run_gen()
        self.assertIn('source "${config_directory}/portals-snapshots.cfg"', out)
        cfg = self.read_cfg()
        titles = re.findall(r"menuentry '((?:[^']|'\\\\'')*)'", cfg)
        # Newest first, limit 3 (GRUB_PORTALS_SNAPSHOTS), 13 skipped (no kernel), 0 never.
        self.assertEqual([t.split(":")[0] for t in titles[:3]],
                         ["Snapshot 12", "Snapshot 6", "Snapshot 5"])
        self.assertEqual(titles[3], "How to keep a snapshot")
        self.assertNotIn("Snapshot 13", cfg)
        self.assertNotIn("Snapshot 0", cfg)
        self.assertNotIn("Snapshot 1:", cfg)
        self.assertIn("Snapshot 5: before apt (2026-12-06 10:25 UTC)", cfg)
        self.assertIn("Snapshot 6: after apt", cfg)
        # Apostrophes quoted for GRUB, XML entities decoded.
        self.assertIn("Snapshot 12: Tom'\\''s & Ann'\\''s backup", cfg)
        self.assertIn("submenu 'Advanced startup'", cfg)
        # The snapshot's own newest kernel (version sort: .10 > .9).
        self.assertIn(f"linux\t/@snapshots/5/snapshot/boot/vmlinuz-6.12.10+deb13-amd64 "
                      f"root=UUID={UUID} ro  quiet splash loglevel=3 "
                      f"rootflags=subvol=@snapshots/5/snapshot portals.snapshot=5", cfg)
        self.assertIn("initrd\t/@snapshots/5/snapshot/boot/initrd.img-6.12.10+deb13-amd64", cfg)
        self.assertIn(f"search --no-floppy --fs-uuid --set=root {UUID}", cfg)
        self.assertEqual(cfg.count("{"), cfg.count("}"))

    def test_refresh_only_writes_file(self):
        self.assertEqual(self.run_gen("--refresh"), "")
        self.assertIn("Snapshot 12", self.read_cfg())

    def test_no_snapshots(self):
        shutil.rmtree(self.snapdir)
        os.makedirs(self.snapdir)
        self.run_gen()
        cfg = self.read_cfg()
        self.assertIn("'No snapshots yet'", cfg)
        self.assertIn("'How to keep a snapshot'", cfg)

    def test_not_btrfs(self):
        self.run_gen()
        with open(self.fs, "w") as f:
            f.write("ext2\n")
        self.assertEqual(self.run_gen(), "")
        self.assertFalse(os.path.exists(self.cfg))

    def test_grub_script_check(self):
        check = grub_tool("grub-script-check")
        if not check:
            self.skipTest("grub-script-check not available")
        out = self.run_gen()
        menu = subprocess.run(["sh", MENU], capture_output=True, text=True,
                              env=dict(os.environ, GRUB_TIMEOUT="0", GRUB_TIMEOUT_STYLE="hidden")).stdout
        for text in (out, self.read_cfg(), menu):
            r = subprocess.run([check], input=text, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr + text)


class MenuScript(unittest.TestCase):
    def test_output(self):
        env = dict(os.environ, GRUB_TIMEOUT="0", GRUB_TIMEOUT_STYLE="hidden",
                   GRUB_RECORDFAIL_TIMEOUT="30")
        out = subprocess.run(["sh", MENU], capture_output=True, text=True, env=env,
                             check=True).stdout
        self.assertIn('if [ "${recordfail}" = 1 ] ; then', out)
        self.assertIn("set timeout_style=menu\n  set timeout=30", out)
        self.assertIn("set timeout_style=hidden\n  set timeout=0", out)
        self.assertIn("keystatus --shift", out)

    def test_defaults_file(self):
        values = {}
        with open(os.path.join(SHARE, "grub", "default", "portals.cfg")) as f:
            for ln in f:
                if "=" in ln and not ln.startswith("#"):
                    k, v = ln.strip().split("=", 1)
                    values[k] = v.strip('"')
        self.assertEqual(values["GRUB_TIMEOUT_STYLE"], "hidden")
        self.assertEqual(values["GRUB_TIMEOUT"], "0")
        self.assertEqual(values["GRUB_DISTRIBUTOR"], "Portals")
        self.assertIn("quiet splash", values["GRUB_CMDLINE_LINUX_DEFAULT"])
        self.assertIn("vt.global_cursor_default=0", values["GRUB_CMDLINE_LINUX_DEFAULT"])
        self.assertEqual(values["GRUB_THEME"], "/usr/share/portals/grub/theme/theme.txt")
        self.assertEqual(values["GRUB_DISABLE_OS_PROBER"], "true")

    def test_units(self):
        for name in ("portals-boot-ok.service", "portals-grub-snapshots.service",
                     "portals-grub-snapshots.path"):
            cp = configparser.ConfigParser(strict=False)
            cp.optionxform = str
            cp.read(os.path.join(SHARE, "grub", "systemd", name))
            self.assertIn("Install", cp)
        cp = configparser.ConfigParser(strict=False)
        cp.optionxform = str
        cp.read(os.path.join(SHARE, "grub", "systemd", "portals-boot-ok.service"))
        self.assertIn("unset recordfail", cp["Service"]["ExecStart"])
        self.assertIn("set recordfail=1", cp["Service"]["ExecStop"])


# ---------------------------------------------------------------- restore

class FakeRun:
    def __init__(self, fail=None):
        self.calls = []
        self.fail = fail

    def __call__(self, argv):
        self.calls.append(list(argv))
        if argv[0] == "findmnt":
            out = "/dev/vda2 btrfs /@snapshots\n"
        else:
            out = ""
        rc = 1 if self.fail and argv[:len(self.fail)] == self.fail else 0
        return subprocess.CompletedProcess(argv, rc, out, "boom" if rc else "")


class Restore(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.snapdir = fake_snapshots(self.tmp, SNAPS)
        self.now = datetime.datetime(2026, 12, 9, 14, 30, 5)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_list(self):
        snaps = snapshots.list_snapshots(self.snapdir)
        self.assertEqual([s.number for s in snaps], [13, 12, 6, 5, 1])
        by = {s.number: s for s in snaps}
        self.assertEqual(by[12].description, "Tom's & Ann's backup")
        self.assertEqual(by[5].kernel, "6.12.10+deb13-amd64")
        self.assertEqual(by[6].pre_number, 5)
        self.assertFalse(by[13].bootable)
        self.assertEqual(by[5].title, "Snapshot 5: before apt (2026-12-06 10:25 UTC)")

    def test_plan(self):
        steps = restore.plan_restore(5, self.snapdir, now=self.now, run=FakeRun())
        self.assertEqual([s.argv for s in steps], [
            ["mkdir", "-p", "/run/portals-restore"],
            ["mount", "-o", "subvolid=5", "/dev/vda2", "/run/portals-restore"],
            ["test", "-d", "/run/portals-restore/@"],
            ["test", "-d", "/run/portals-restore/@snapshots/5/snapshot"],
            ["mv", "/run/portals-restore/@", "/run/portals-restore/@.before-restore-20261209-143005"],
            ["btrfs", "subvolume", "snapshot", "/run/portals-restore/@snapshots/5/snapshot",
             "/run/portals-restore/@"],
            ["umount", "/run/portals-restore"],
        ])

    def test_dry_run_changes_nothing(self):
        run, lines = FakeRun(), []
        with mock.patch("os.geteuid", return_value=1000):
            restore.restore(12, dry_run=True, snapdir=self.snapdir, now=self.now, run=run,
                            log=lines.append)
        self.assertEqual([c[0] for c in run.calls], ["findmnt"])
        self.assertTrue(all(ln.startswith("would run: ") for ln in lines))
        self.assertIn("btrfs subvolume snapshot /run/portals-restore/@snapshots/12/snapshot", lines[5])

    def test_errors(self):
        with self.assertRaisesRegex(restore.RestoreError, "no snapshot 99"):
            restore.plan_restore(99, self.snapdir, run=FakeRun())
        with self.assertRaisesRegex(restore.RestoreError, "no kernel"):
            restore.plan_restore(13, self.snapdir, run=FakeRun())
        with mock.patch("os.geteuid", return_value=1000):
            with self.assertRaisesRegex(restore.RestoreError, "administrator"):
                restore.restore(5, snapdir=self.snapdir, run=FakeRun())

        def not_btrfs(argv):
            return subprocess.CompletedProcess(argv, 0, "/dev/vda2 ext4 /\n", "")
        with self.assertRaisesRegex(restore.RestoreError, "not on Btrfs"):
            restore.plan_restore(5, self.snapdir, run=not_btrfs)

    def test_failure_undoes_rename(self):
        run = FakeRun(fail=["btrfs", "subvolume", "snapshot"])
        with mock.patch("os.geteuid", return_value=0):
            with self.assertRaises(restore.RestoreError):
                restore.restore(5, snapdir=self.snapdir, now=self.now, run=run, log=lambda s: None)
        self.assertEqual(run.calls[-2], ["mv", "/run/portals-restore/@.before-restore-20261209-143005",
                                         "/run/portals-restore/@"])
        self.assertEqual(run.calls[-1], ["umount", "/run/portals-restore"])

    def test_success(self):
        run = FakeRun()
        with mock.patch("os.geteuid", return_value=0):
            restore.restore(5, snapdir=self.snapdir, now=self.now, run=run, log=lambda s: None)
        self.assertEqual(run.calls[-1], ["umount", "/run/portals-restore"])
        self.assertEqual(sum(1 for c in run.calls if c[0] == "mv"), 1)

    def test_cli(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["snapshots", "--json", "--dir", self.snapdir]), 0)
        data = json.loads(out.getvalue())
        self.assertEqual(data[1]["number"], 12)
        self.assertTrue(data[1]["bootable"])
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["snapshots", "--dir", self.snapdir]), 0)
        self.assertIn("before apt", out.getvalue())
        out = io.StringIO()
        with contextlib.redirect_stdout(out), \
                mock.patch.object(restore, "_run", FakeRun()), \
                mock.patch("os.geteuid", return_value=1000):
            self.assertEqual(cli.main(["restore", "6", "--dry-run", "--dir", self.snapdir]), 0)
        self.assertIn("would run: mv /run/portals-restore/@", out.getvalue())
        err = io.StringIO()
        with contextlib.redirect_stderr(err), mock.patch.object(restore, "_run", FakeRun()):
            self.assertEqual(cli.main(["restore", "99", "--dry-run", "--dir", self.snapdir]), 1)
        self.assertIn("no snapshot 99", err.getvalue())


# ---------------------------------------------------------------- previews

def paste_center(canvas, img, cx, y):
    canvas.alpha_composite(img, (int(cx - img.size[0] / 2), int(y)))


def splash_preview(mode, w=1920, h=1080, frame=40, progress=42, bullets=0, asset_dir=None):
    """What portals.script draws (same layout numbers), for looking at it."""
    def load(name):
        return open_img(os.path.join(asset_dir, name)).convert("RGBA")
    canvas = Image.new("RGBA", (w, h), assets.BG + (255,))
    suffix = "@2x" if h > 1600 else ""
    updating = mode == "updates"
    leaving = mode in ("reboot", "shutdown")
    size = max([s for s in assets.LOGO_SIZES if h * 0.18 >= s] or [96])
    logo_img = load(f"logo-{size}.png")
    logo_y = h * 0.42 - size / 2
    if not (updating or leaving):
        paste_center(canvas, logo_img, w / 2, logo_y)
    radius = max(14, int(h * 0.022))
    dot_size = max(4, int(radius * 0.26))
    cy = h * 0.45 if (updating or leaving) else h * 0.75
    dot = load("dot.png").resize((dot_size, dot_size), Image.LANCZOS)
    if mode != "password":
        for x, y in assets.spinner_positions(frame, w / 2, cy, radius):
            canvas.alpha_composite(dot, (int(x - dot_size / 2), int(y - dot_size / 2)))
    cap_y = cy + radius + dot_size + h * 0.04
    if leaving:
        paste_center(canvas, load(f"text-{'restarting' if mode == 'reboot' else 'shutting-down'}{suffix}.png"),
                     w / 2, cap_y)
    if updating:
        title = load(f"text-updates{suffix}.png")
        complete = load(f"text-complete{suffix}.png")
        gap = title.size[1] // 2
        parts = [load(f"char-{c}{suffix}.png") for c in str(progress)] + [load(f"char-percent{suffix}.png")]
        width = title.size[0] + gap + complete.size[0] + gap // 2 + sum(p.size[0] for p in parts)
        x = w / 2 - width / 2
        canvas.alpha_composite(title, (int(x), int(cap_y)))
        x += title.size[0] + gap
        for p in parts:
            canvas.alpha_composite(p, (int(x), int(cap_y)))
            x += p.size[0]
        canvas.alpha_composite(complete, (int(x + gap / 2), int(cap_y)))
        paste_center(canvas, load(f"text-dont-turn-off{suffix}.png"), w / 2, cap_y + title.size[1] * 1.5)
    if mode == "password":
        paste_center(canvas, logo_img, w / 2, logo_y)
        entry = load("entry.png")
        ey = logo_y + size + h * 0.06
        paste_center(canvas, entry, w / 2, ey)
        prompt = load(f"text-password{suffix}.png")
        paste_center(canvas, prompt, w / 2, ey - prompt.size[1] - 10)
        b = load("bullet.png")
        bx = w / 2 - (bullets * (b.size[0] + 6) - 6) / 2
        for i in range(bullets):
            canvas.alpha_composite(b, (int(bx + i * (b.size[0] + 6)), int(ey + entry.size[1] / 2 - b.size[1] / 2)))
    return canvas.convert("RGB")


def grub_preview(theme_dir, items, selected=0, timeout=None, w=1920, h=1080):
    glob_, comps = parse_theme(THEME)
    canvas = open_img(os.path.join(theme_dir, glob_["desktop-image"])).convert("RGBA").resize((w, h))
    d = ImageDraw.Draw(canvas)

    def font(name):
        _, style, size = name.split()
        return assets._font(int(size), style.lower())

    pieces = {k: open_img(os.path.join(theme_dir, f"select_{k}.png")).convert("RGBA")
              for k in ("nw", "n", "ne", "w", "c", "e", "sw", "s", "se")}
    for kind, p in comps:
        left = theme_value(p.get("left", "0"), w)
        top = theme_value(p.get("top", "0"), h)
        width = theme_value(p.get("width", "100%"), w)
        if kind == "image":
            canvas.alpha_composite(open_img(os.path.join(theme_dir, p["file"])).convert("RGBA"), (left, top))
        elif kind == "label":
            text = p["text"]
            if p.get("id") == "__timeout__":
                if timeout is None:
                    continue
                text = text.replace("%d", str(timeout))
            f = font(p["font"])
            tw = d.textlength(text, font=f)
            x = left + (width - tw) / 2 if p.get("align") == "center" else left
            d.text((x, top), text, font=f, fill=p["color"])
        elif kind == "boot_menu":
            ih, sp, pad = int(p["item_height"]), int(p["item_spacing"]), int(p["item_padding"])
            for i, item in enumerate(items):
                y = top + i * (ih + sp)
                if i == selected:
                    r = pieces["nw"].size[0]
                    box = Image.new("RGBA", (width, ih))
                    box.paste(pieces["c"].resize((width - 2 * r, ih - 2 * r)), (r, r))
                    box.paste(pieces["n"].resize((width - 2 * r, r)), (r, 0))
                    box.paste(pieces["s"].resize((width - 2 * r, r)), (r, ih - r))
                    box.paste(pieces["w"].resize((r, ih - 2 * r)), (0, r))
                    box.paste(pieces["e"].resize((r, ih - 2 * r)), (width - r, r))
                    for k, pos in (("nw", (0, 0)), ("ne", (width - r, 0)), ("sw", (0, ih - r)),
                                   ("se", (width - r, ih - r))):
                        box.paste(pieces[k], pos)
                    canvas.alpha_composite(box, (left, y))
                f = font(p["selected_item_font"] if i == selected else p["item_font"])
                color = p["selected_item_color"] if i == selected else p["item_color"]
                asc, desc_ = f.getmetrics()
                d.text((left + pad, y + (ih - asc - desc_) / 2), item, font=f, fill=color)
    return canvas.convert("RGB")


class Previews(unittest.TestCase):
    def test_render(self):
        os.makedirs(SCREENS, exist_ok=True)
        with tempfile.TemporaryDirectory() as ply, tempfile.TemporaryDirectory() as grub:
            assets.make_plymouth(ply)
            assets.make_grub(grub, fonts=False)
            shots = {
                "splash-boot.png": splash_preview("boot", asset_dir=ply),
                "splash-updates.png": splash_preview("updates", asset_dir=ply),
                "splash-restarting.png": splash_preview("reboot", asset_dir=ply),
                "splash-password.png": splash_preview("password", bullets=7, asset_dir=ply),
                "grub-menu.png": grub_preview(grub, [
                    "Portals GNU/Linux", "Advanced options for Portals GNU/Linux",
                    "Advanced startup", "UEFI Firmware Settings"], timeout=30),
                "grub-advanced.png": grub_preview(grub, [
                    "Snapshot 12: before apt (2026-12-08 10:21 UTC)",
                    "Snapshot 11: after apt (2026-12-01 09:02 UTC)",
                    "Snapshot 10: before apt (2026-12-01 09:01 UTC)",
                    "How to keep a snapshot"], selected=1),
            }
            for name, img in shots.items():
                img.save(os.path.join(SCREENS, name))
                self.assertEqual(img.size, (1920, 1080))
            # The spinner moves.
            a = assets.spinner_positions(0, 0, 0, 10)
            b = assets.spinner_positions(10, 0, 0, 10)
            self.assertNotEqual(a, b)


# ---------------------------------------------------------------- lint

class Lint(unittest.TestCase):
    def test_shellcheck(self):
        if not shutil.which("shellcheck"):
            self.skipTest("shellcheck not installed")
        r = subprocess.run(["shellcheck", "-s", "sh", *SHELL_SCRIPTS], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_executable(self):
        for p in SHELL_SCRIPTS[:4]:
            self.assertTrue(os.access(p, os.X_OK), p)

    def test_py_compile(self):
        files = glob.glob(os.path.join(LIB, "portals", "boot", "*.py")) + [__file__]
        with tempfile.TemporaryDirectory() as d:
            for i, f in enumerate(files):
                py_compile.compile(f, cfile=os.path.join(d, f"{i}.pyc"), doraise=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)
