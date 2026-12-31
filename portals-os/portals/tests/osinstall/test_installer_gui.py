"""Offscreen tests for the Install Portals window (QML + the Installer bridge),
with fake disks and a fake install; screenshots of every screen.

Run:  QT_QPA_PLATFORM=offscreen python3 -m pytest tests/osinstall/test_installer_gui.py
Screenshots (1280x800, plus 1024x700 and 3840x2160) go to tests/osinstall/screens/.
"""
import os
import sys
import threading
import time
import unittest

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
os.environ.setdefault("QT_QUICK_BACKEND", "software")
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))
SCREENS = os.path.join(HERE, "screens")
os.makedirs(SCREENS, exist_ok=True)

from PySide6.QtCore import QCoreApplication, QEvent, QObject, QPointF, Qt  # noqa: E402
from PySide6.QtGui import QGuiApplication, QKeyEvent  # noqa: E402
from PySide6.QtTest import QTest  # noqa: E402
import shiboken6  # noqa: E402

from portals.osinstall import gui as G  # noqa: E402
from portals.osinstall.disks import Disk  # noqa: E402
from portals.osinstall.runner import InstallError  # noqa: E402

app = QGuiApplication.instance() or QGuiApplication(["test"])

DISKS = [Disk("sda", "/dev/sda", 512110190592, "Samsung SSD 870 EVO", "sata", rotational=False,
              parts=3, used=210 * 10 ** 9, systems=["Windows"]),
         Disk("nvme0n1", "/dev/nvme0n1", 1000204886016, "WD Blue SN580", "nvme",
              rotational=False, parts=2, used=120 * 10 ** 9),
         Disk("sdc", "/dev/sdc", 8000000000, "USB stick", "usb", True, False,
              "too small (needs at least 16 GB)")]
ZONES = ["America/New_York", "Asia/Tokyo", "Europe/Amsterdam", "Europe/Berlin",
         "Europe/London", "Europe/Paris", "Etc/UTC"]
LANGS = [("en_US.UTF-8", "English (United States)", "us"),
         ("de_DE.UTF-8", "Deutsch (Deutschland)", "de"),
         ("fr_FR.UTF-8", "Français (France)", "fr")]
KEYBOARDS = [("us", "English (US)"), ("de", "German"), ("fr", "French"), ("gb", "English (UK)")]
SECRET = "s3cret-Pass"
_keep = []


def pump(seconds=0.05):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        QCoreApplication.processEvents()
        time.sleep(0.005)


def type_text(win, text):
    """QTest.keyClicks only takes widgets: send the key events to the window."""
    for ch in text:
        key = ord(ch.upper()) if ch.isascii() and ch.isalnum() else (
            int(Qt.Key.Key_Space) if ch == " " else 0)
        mods = Qt.KeyboardModifier.ShiftModifier if ch.isupper() else Qt.KeyboardModifier.NoModifier
        for kind in (QEvent.Type.KeyPress, QEvent.Type.KeyRelease):
            QGuiApplication.sendEvent(win, QKeyEvent(kind, key, mods, ch))
    pump(0.03)


def fake_run_ok(plan, on_progress=None, on_log=None):
    fake_run_ok.plans.append(plan)
    for i, title in enumerate(["Preparing the disk", "Copying files", "Finishing up"]):
        on_log(f"=== Step {i + 1}/3: {title}")
        on_progress(i / 3, title)
    on_progress(1.0, "Done")


fake_run_ok.plans = []


def fake_run_fail(plan, on_progress=None, on_log=None):
    on_log("=== Step 11/13: Installing the boot loader")
    on_log("$ chroot /run/portals-install/target grub-install --target=x86_64-efi ...")
    on_log("  grub-install: error: efibootmgr failed to register the boot entry.")
    on_progress(0.81, "Installing the boot loader")
    raise InstallError(11, "Installing the boot loader",
                       "grub-install exited with code 1: grub-install: error: efibootmgr "
                       "failed to register the boot entry.")


class Gate:
    """A fake install that stops half way until released."""

    def __init__(self):
        self.go = threading.Event()
        self.reached = threading.Event()
        self.plans = []

    def __call__(self, plan, on_progress=None, on_log=None):
        self.plans.append(plan)
        on_log("Install Portals: started")
        on_log(f"Plan: {plan!r}")
        for i in range(30):
            on_log(f"$ rsync -aHAX ... ({i * 3}%)")
        on_log("=== Step 6/13: Copying files")
        on_progress(0.42, "Copying files")
        self.reached.set()
        self.go.wait(10)
        on_progress(0.97, "Finishing up")
        on_progress(1.0, "Done")


class Clock:
    def __init__(self):
        self.t = 1000.0

    def __call__(self):
        return self.t


class InstallerGui(unittest.TestCase):
    def make(self, run_fn=fake_run_ok, disks=DISKS, size=(1280, 800), motion=False, **kw):
        self.reboots, self.quits = [], []
        self.clock = Clock()
        inst = G.Installer(disk_provider=lambda: list(disks), run_fn=run_fn, firmware="uefi",
                           reboot_fn=lambda: self.reboots.append(1),
                           quit_fn=lambda: self.quits.append(1), zones=ZONES, languages=LANGS,
                           keyboards=KEYBOARDS, source="/nonexistent/squashfs", motion=motion,
                           clock=self.clock, **kw)
        inst.locale, inst.keyboard, inst.timezone = "en_US.UTF-8", "us", "America/New_York"
        engine, win = G.load(inst)
        win.resize(*size)
        win.show()
        pump(0.1)
        self.inst, self.engine, self.win = inst, engine, win
        _keep.append(inst)
        return inst, win

    def tearDown(self):
        inst = getattr(self, "inst", None)
        if inst is None:
            return
        if inst.thread is not None:
            inst.thread.wait(5000)
        inst.installing = False
        self.win.hide()
        pump(0.05)
        # the QML goes first, while the installer it binds to still exists
        shiboken6.delete(self.engine)
        pump(0.02)

    # ------------------------------------------------------------ helpers --
    def item(self, name):
        found = self.win.findChild(QObject, name)
        if found is None:   # Repeater delegates are only in the visual tree
            todo = [self.win.contentItem()]
            while todo and found is None:
                it = todo.pop()
                if it.objectName() == name:
                    found = it
                todo += it.childItems()
        self.assertIsNotNone(found, f"no QML item named {name}")
        return found

    def centre(self, it):
        return it.mapToScene(QPointF(it.width() / 2, it.height() / 2)).toPoint()

    def click(self, name):
        it = self.item(name) if isinstance(name, str) else name
        QTest.mouseClick(self.win, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier,
                         self.centre(it))
        pump(0.05)

    def shot(self, name):
        pump(0.15)
        img = self.win.grabWindow()
        self.assertFalse(img.isNull())
        img.save(os.path.join(SCREENS, f"{name}.png"))
        return img

    def type_into(self, field_name, text):
        self.item(field_name + "Input").forceActiveFocus()
        pump(0.02)
        type_text(self.win, text)
        pump(0.05)

    def to_disk(self, inst):
        self.assertTrue(inst.goNext())       # welcome -> region
        self.assertTrue(inst.goNext())       # region -> disk
        self.assertEqual(inst.screen, G.DISK)

    def hold(self, seconds):
        btn = self.item("holdButton")
        pos = self.centre(btn)
        QTest.mousePress(self.win, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier, pos)
        pump(seconds)
        QTest.mouseRelease(self.win, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier,
                           pos)
        pump(0.3)
        return btn

    def fill_account(self, inst):
        self.type_into("nameField", "Zoe Example")
        self.type_into("passwordField", SECRET)
        self.type_into("password2Field", SECRET)
        self.assertEqual(inst.full_name, "Zoe Example")
        self.assertEqual(inst.username, "zoe")

    # -------------------------------------------------------------- tests --
    def test_all_screens_and_install(self):
        gate = Gate()
        inst, win = self.make(run_fn=gate)
        self.assertEqual(inst.screen, G.WELCOME)
        self.assertFalse(self.item("stepBar").isVisible())
        self.shot("01-welcome")
        self.click("installButton")
        self.assertEqual(inst.screen, G.REGION)
        self.assertTrue(self.item("stepBar").isVisible())
        self.assertEqual(self.item("value_timezone").property("text"),
                         inst.timezoneName)
        self.assertIn("New York", inst.timezoneName)
        self.shot("02-region")

        # the pickers are real lists; the keyboard follows the language until changed
        self.click("change_language")
        self.assertTrue(self.item("picker").property("shown"))
        type_text(win, "deut")
        pump(0.05)
        self.shot("02b-picker")
        QTest.keyClick(win, Qt.Key.Key_Return)
        pump(0.1)
        self.assertFalse(self.item("picker").property("shown"))
        self.assertEqual((inst.locale, inst.keyboard), ("de_DE.UTF-8", "de"))
        self.click("change_keyboard")
        type_text(win, "uk")
        QTest.keyClick(win, Qt.Key.Key_Return)
        pump(0.1)
        self.assertEqual(inst.keyboard, "gb")
        inst.choose("language", "fr_FR.UTF-8")
        self.assertEqual(inst.keyboard, "gb")        # chosen by hand: kept
        self.click("change_timezone")
        type_text(win, "berl")
        QTest.keyClick(win, Qt.Key.Key_Return)
        pump(0.1)
        self.assertEqual(inst.timezone, "Europe/Berlin")
        self.assertIn("Berlin", self.item("value_timezone").property("text"))

        self.click("regionNext")
        self.assertEqual(inst.screen, G.DISK)
        self.assertEqual(inst.disk_path, "")         # two usable disks: nothing preselected
        self.assertFalse(self.item("holdButton").isEnabled())
        self.click("disk_/dev/sdc")                  # too small: cannot be picked
        self.assertEqual(inst.disk_path, "")
        self.click("disk_/dev/sda")
        self.assertEqual(inst.disk_path, "/dev/sda")
        self.assertIn("Samsung SSD 870 EVO (512 GB)", self.item("eraseNotice").property("text"))
        self.shot("03-disk")
        self.hold(1.3)
        self.assertEqual(inst.screen, G.ACCOUNT)

        self.fill_account(inst)
        self.shot("04-account")
        self.click("accountNext")
        self.assertEqual(inst.screen, G.REVIEW)
        rows = {r["k"]: r["v"] for r in inst.reviewRows}
        self.assertEqual(rows["Install on"], "Samsung SSD 870 EVO (512 GB) · erased")
        self.assertEqual(rows["Account"], "Zoe Example (zoe)")
        self.assertIn("Berlin", rows["Language and region"])
        self.shot("05-review")

        self.click("startInstall")
        self.assertTrue(gate.reached.wait(5))
        pump(0.3)
        self.assertEqual(inst.screen, G.INSTALLING)
        self.assertTrue(inst.busy)
        self.assertEqual(self.item("percent").property("text"), "42%")
        self.assertEqual(self.item("stage").property("text"), "Copying files")
        self.clock.t += 180                          # 3 minutes for 42 %
        inst._update_eta()
        pump(0.05)
        self.assertEqual(inst.eta, "About 4 minutes left")
        self.assertIn("About 4 minutes left", self.item("eta").property("text"))
        self.shot("06-installing")
        self.click("showDetails")
        self.assertTrue(self.item("logPanel").property("shown"))
        self.assertGreater(inst.logModel.rowCount(), 30)
        self.shot("06b-installing-details")
        QTest.keyClick(win, Qt.Key.Key_Escape)
        pump(0.1)
        self.assertFalse(self.item("logPanel").property("shown"))

        # closing is refused while installing
        win.close()
        pump(0.1)
        self.assertTrue(win.isVisible())
        self.assertIn("Please wait", self.item("toast").property("text"))

        gate.go.set()
        inst.thread.wait(5000)
        pump(0.3)
        self.assertEqual(inst.screen, G.DONE)
        self.assertFalse(inst.busy)
        self.assertEqual(self.item("doneTitle").property("text"), "You're all set, Zoe")
        self.shot("07-done")
        self.click("restartButton")
        self.assertEqual(self.reboots, [1])

        plan = gate.plans[-1]
        self.assertEqual((plan.disk, plan.locale, plan.keyboard, plan.timezone, plan.username,
                          plan.full_name, plan.hostname, plan.firmware),
                         ("/dev/sda", "fr_FR.UTF-8", "gb", "Europe/Berlin", "zoe",
                          "Zoe Example", "zoe-portals", "uefi"))
        self.assertEqual(plan.password, SECRET)
        self.assertTrue(plan.picture.startswith(b"\x89PNG"))
        # the password never reaches the log (nor the plan's repr)
        self.assertNotIn(SECRET, repr(plan))
        self.assertFalse([ln for ln in inst.log_lines if SECRET in ln])

    def test_next_to_windows(self):
        """A Windows disk with unused space: picked by itself, nothing is erased, and the plan says so."""
        gate = Gate()
        win = Disk("nvme0n1", "/dev/nvme0n1", 1000204886016, "WD Blue SN580", "nvme", rotational=False, parts=4,
                   used=880 * 10 ** 9, systems=["Windows"], pttype="gpt", free_start=500 * 1024 ** 3,
                   free_size=120 * 10 ** 9 // 1024 ** 2 * 1024 ** 2, next_part=5)
        inst, _ = self.make(run_fn=gate, disks=[win, DISKS[2]])
        self.to_disk(inst)
        self.assertEqual(inst.diskPath, "/dev/nvme0n1#free")
        self.assertEqual(inst.holdText, "Hold to continue")
        self.assertIn("stay", self.item("eraseNotice").property("text"))
        self.shot("03c-disk-next-to-windows")
        inst.selectDisk("/dev/nvme0n1")
        self.assertEqual(inst.holdText, "Hold to erase and continue")
        self.assertIn("Windows</b>, all its programs", self.item("eraseNotice").property("text"))
        inst.selectDisk("/dev/nvme0n1#free")
        pump(0.05)
        self.hold(1.3)
        self.assertEqual(inst.screen, G.ACCOUNT)
        self.fill_account(inst)
        self.assertTrue(inst.goNext())
        rows = {r["k"]: r["v"] for r in inst.reviewRows}
        self.assertEqual((rows["Install on"], rows["Stays"]), ("120 GB free space of WD Blue SN580", "Windows, with all files"))
        self.shot("05b-review-next-to-windows")
        self.assertTrue(inst.goNext())
        gate.reached.wait(5)
        plan = gate.plans[0]
        self.assertEqual((plan.disk, plan.mode, plan.first_part, plan.free_start, plan.windows),
                         ("/dev/nvme0n1", "alongside", 5, win.free_start, True))
        gate.go.set()

    def test_windows_without_room(self):
        """No unused space: the screen says how to make some; a second, empty disk keeps Windows as well."""
        full = Disk("sda", "/dev/sda", 512110190592, "Samsung SSD 870 EVO", "sata", rotational=False, parts=4,
                    used=511 * 10 ** 9, systems=["Windows"], pttype="gpt")
        empty = Disk("sdb", "/dev/sdb", 256060514304, "Crucial MX500", "sata", rotational=False)
        inst, _ = self.make(disks=[full, empty])
        self.to_disk(inst)
        self.assertEqual(inst.diskPath, "")
        self.assertIn("Shrink Volume", self.item("eraseNotice").property("text"))
        self.shot("03d-disk-windows-full")
        inst.selectDisk("/dev/sdb")
        self.assertTrue(inst.plan().windows)       # it stays on the other disk
        inst.selectDisk("/dev/sda")
        self.assertFalse(inst.plan().windows)

    def test_hold_to_erase_gating(self):
        inst, win = self.make()
        self.to_disk(inst)
        inst.selectDisk("/dev/nvme0n1")
        pump(0.05)
        self.assertTrue(self.item("holdButton").isEnabled())
        # Continue is not possible without holding
        self.assertFalse(inst.goNext())
        self.assertEqual(inst.screen, G.DISK)
        # letting go early resets the button
        btn = self.item("holdButton")
        pos = self.centre(btn)
        QTest.mousePress(win, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier, pos)
        pump(0.45)
        self.assertGreater(btn.property("progress"), 0.2)
        self.assertLess(btn.property("progress"), 1.0)
        self.shot("03b-disk-holding")
        QTest.mouseRelease(win, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier, pos)
        pump(0.3)
        self.assertEqual(btn.property("progress"), 0.0)
        self.assertFalse(inst.eraseConfirmed)
        self.assertEqual(inst.screen, G.DISK)
        # confirming from anywhere else does nothing
        inst.goTo(G.REGION)
        self.assertFalse(inst.confirmErase())
        inst.goTo(G.DISK)
        # holding Space works like the mouse
        btn.forceActiveFocus()
        pump(0.02)
        QTest.keyPress(win, Qt.Key.Key_Space)
        pump(1.3)
        QTest.keyRelease(win, Qt.Key.Key_Space)
        pump(0.3)
        self.assertEqual(inst.screen, G.ACCOUNT)
        self.assertEqual(inst.erase_confirmed, "/dev/nvme0n1")
        # going back asks again; picking another disk asks again
        inst.goBack()
        pump(0.1)
        self.assertEqual(inst.screen, G.DISK)
        self.assertFalse(inst.eraseConfirmed)
        self.assertEqual(self.item("holdButton").property("progress"), 0.0)
        self.hold(1.3)
        self.assertEqual(inst.screen, G.ACCOUNT)
        inst.goTo(G.DISK)
        inst.selectDisk("/dev/sda")
        self.assertFalse(inst.eraseConfirmed)
        self.assertFalse(inst.goNext())
        # Enter works too
        btn.forceActiveFocus()
        QTest.keyPress(win, Qt.Key.Key_Return)
        pump(1.3)
        QTest.keyRelease(win, Qt.Key.Key_Return)
        pump(0.3)
        self.assertEqual(inst.screen, G.ACCOUNT)

    def test_account_validation(self):
        inst, win = self.make()
        self.to_disk(inst)
        inst.selectDisk("/dev/sda")
        self.assertTrue(inst.confirmErase())
        self.assertTrue(inst.goNext())
        pump(0.1)
        self.assertEqual(inst.screen, G.ACCOUNT)
        # nothing shown before the first try
        self.assertEqual(self.item("nameField").property("error"), "")
        self.click("accountNext")                    # empty name and password
        self.assertEqual(inst.screen, G.ACCOUNT)
        self.assertEqual(self.item("nameField").property("error"), "Enter your name.")
        self.assertEqual(self.item("passwordField").property("error"), "Enter a password.")
        self.shot("04b-account-errors")
        self.type_into("nameField", "Zoe Example")
        self.assertEqual(self.item("nameField").property("error"), "")    # live re-check
        self.type_into("passwordField", "secret")
        self.type_into("password2Field", "secreT")
        self.assertFalse(inst.goNext())
        pump(0.05)
        self.assertEqual(self.item("password2Field").property("error"),
                         "The passwords don't match.")
        self.shot("04c-account-mismatch")
        inst.setFullName("Zoë: Example")
        pump(0.05)
        self.assertIn("cannot contain", self.item("nameField").property("error"))
        inst.setFullName("Zoë Example")
        self.assertEqual(inst.username, "zoe")
        self.assertEqual(inst.initial, "Z")
        inst.setPassword2("secret")
        pump(0.05)
        self.assertEqual(inst.errors, {})
        # More options: sign-in name, computer name, no password, automatic sign-in
        self.click("moreOptions")
        self.assertTrue(self.item("optionsPanel").property("shown"))
        self.type_into("userField", "x")
        self.assertEqual(inst.username, "zoex")
        self.assertEqual(inst.hostname, "zoex-portals")
        self.click("noPasswordToggle")
        self.assertTrue(inst.no_password)
        self.assertEqual(inst.password, "")
        self.click("autoLoginToggle")
        self.assertTrue(inst.autologin)
        self.shot("04d-account-options")
        QTest.keyClick(win, Qt.Key.Key_Escape)
        pump(0.1)
        self.assertFalse(self.item("passwordField").isEnabled())
        self.assertEqual(self.item("passwordField").property("text"), "")
        inst.setAvatar(3)
        self.assertTrue(inst.goNext())
        self.assertEqual(inst.screen, G.REVIEW)
        rows = {r["k"]: r["v"] for r in inst.reviewRows}
        self.assertEqual(rows["Sign-in"], "No password (test machine) · automatic")
        plan = inst.plan()
        self.assertEqual((plan.username, plan.no_password, plan.autologin, plan.password),
                         ("zoex", True, True, ""))
        self.assertEqual(plan.problems(), [])

    def test_failure_screen(self):
        inst, win = self.make(run_fn=fake_run_fail)
        self.to_disk(inst)
        inst.selectDisk("/dev/sda")
        inst.confirmErase()
        inst.goNext()
        inst.setFullName("Zoe Example")
        inst.setPassword("pw")
        inst.setPassword2("pw")
        self.assertTrue(inst.goNext())
        self.assertTrue(inst.goNext())               # Install
        inst.thread.wait(5000)
        pump(0.3)
        self.assertEqual(inst.screen, G.FAILED)
        self.assertFalse(inst.busy)
        self.assertIn("Step 11", self.item("failTitle").property("text"))
        self.assertIn("Installing the boot loader", inst.failTitle)
        self.assertIn("efibootmgr", self.item("failMessage").property("text"))
        self.assertIn("efibootmgr", "\n".join(inst.log_lines))
        self.shot("08-failed")
        self.click("failDetails")
        self.assertTrue(self.item("logPanel").property("shown"))
        QTest.keyClick(win, Qt.Key.Key_Escape)
        pump(0.1)
        self.click("tryAgain")
        self.assertEqual(inst.screen, G.REVIEW)
        inst.goTo(G.FAILED)
        self.click("closeButton")
        self.assertEqual(self.quits, [1])

    def test_no_disks(self):
        inst, win = self.make(disks=[])
        self.to_disk(inst)
        self.assertIn("No drive", self.item("noDisks").property("text"))
        self.assertFalse(self.item("holdButton").isEnabled())
        self.assertFalse(inst.goNext())
        self.shot("03c-disk-none")

    def test_disk_error_and_single_disk(self):
        def broken():
            raise RuntimeError("lsblk failed: boom")
        inst, _win = self.make(disks=DISKS[1:])
        self.to_disk(inst)
        self.assertEqual(inst.disk_path, "/dev/nvme0n1")   # the only usable one
        inst.disk_provider = broken
        inst.refreshDisks()
        pump(0.05)
        self.assertEqual(inst.disk_path, "")
        self.assertIn("boom", self.item("noDisks").property("text"))

    def test_welcome_try_and_language_link(self):
        inst, win = self.make()
        self.click("languageLink")
        self.assertTrue(self.item("picker").property("shown"))
        self.assertEqual(self.item("picker").property("kind"), "language")
        QTest.keyClick(win, Qt.Key.Key_Escape)
        pump(0.1)
        self.click("tryButton")
        self.assertEqual(self.quits, [1])

    def test_sizes(self):
        inst, win = self.make(size=(1024, 700))
        self.shot("09-welcome-1024x700")
        self.to_disk(inst)
        inst.selectDisk("/dev/sda")
        img = self.shot("09b-disk-1024x700")
        self.assertEqual((img.width(), img.height()), (1024, 700))
        hold = self.item("holdButton")
        bottom = hold.mapToScene(QPointF(0, hold.height())).y()
        self.assertLess(bottom, 700)                 # everything fits
        win.resize(3840, 2160)
        pump(0.2)
        img = self.shot("10-disk-3840x2160")
        self.assertEqual((img.width(), img.height()), (3840, 2160))
        self.assertGreater(self.item("holdButton").width(), 300 * 2.5)

    def test_motion_and_transitions(self):
        inst, win = self.make(motion=True)
        self.assertTrue(win.findChild(QObject, "welcomeScreen").property("visible"))
        inst.goNext()
        pump(0.05)
        region = self.item("regionScreen")
        self.assertLess(region.property("opacity"), 1.0)   # fading in
        pump(0.5)
        self.assertEqual(region.property("opacity"), 1.0)
        self.assertFalse(self.item("welcomeScreen").property("visible"))

    def test_reduced_motion_setting(self):
        self.assertTrue(G.reduced_motion({"PORTALS_REDUCED_MOTION": "1"}))
        self.assertFalse(G.reduced_motion({"PORTALS_REDUCED_MOTION": "0"}))
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "kdeglobals"), "w") as f:
                f.write("[KDE]\nAnimationDurationFactor=0\n")
            self.assertTrue(G.reduced_motion({"XDG_CONFIG_HOME": d}))
            with open(os.path.join(d, "kdeglobals"), "w") as f:
                f.write("[KDE]\nAnimationDurationFactor=0.5\n")
            self.assertFalse(G.reduced_motion({"XDG_CONFIG_HOME": d}))
        inst, win = self.make(motion=False)
        inst.goNext()
        pump(0.03)
        self.assertEqual(self.item("regionScreen").property("opacity"), 1.0)  # no animation

    def test_effects_provider(self):
        from PySide6.QtCore import QSize
        p = G.EffectsProvider()
        for ident in ("glow/e8792b4d/1a", "ring", "shadow/00000059/20/40/18/cut",
                      "nonsense", "shadow/zz"):
            img = p.requestImage(ident, None, QSize(120, 90))
            self.assertEqual((img.width(), img.height()), (120, 90), ident)
        img = p.requestImage("avatar/e8792b", None, QSize(64, 64))
        self.assertEqual((img.width(), img.height()), (64, 64))
        png = G.png_bytes(G.avatar_image("#E8792B", "Z", 64))
        self.assertTrue(png.startswith(b"\x89PNG"))


if __name__ == "__main__":
    unittest.main()
