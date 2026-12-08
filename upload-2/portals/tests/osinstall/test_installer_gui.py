"""Offscreen tests for the Install Portals window; screenshots of every page.

Run:  QT_QPA_PLATFORM=offscreen python3 -m pytest tests/osinstall/test_installer_gui.py
Screenshots (1000x700) are written to tests/osinstall/screens/.
"""
import os
import sys
import time
import unittest

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))
SCREENS = os.path.join(HERE, "screens")
os.makedirs(SCREENS, exist_ok=True)

from PySide6.QtCore import QCoreApplication, QSize  # noqa: E402
from PySide6.QtWidgets import QApplication  # noqa: E402

from portals import installer_ui as IU  # noqa: E402
from portals.osinstall.disks import Disk  # noqa: E402
from portals.osinstall.runner import InstallError  # noqa: E402

app = QApplication.instance() or QApplication(["test"])
SIZE = QSize(1000, 700)

DISKS = [Disk("nvme0n1", "/dev/nvme0n1", 1000204886016, "WD Blue SN580", "nvme"),
         Disk("sda", "/dev/sda", 512110190592, "Samsung SSD 870 EVO", "sata"),
         Disk("sdc", "/dev/sdc", 8000000000, "Tiny Stick", "usb", True, False,
              "too small (needs at least 16 GB)")]
ZONES = ["America/New_York", "Asia/Tokyo", "Europe/Amsterdam", "Europe/Berlin",
         "Europe/London", "Europe/Paris", "Etc/UTC"]


def pump(seconds=0.05):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        QCoreApplication.processEvents()
        time.sleep(0.005)


def shot(win, name):
    pump()
    win.grab().save(os.path.join(SCREENS, f"{name}.png"))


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


class InstallerGui(unittest.TestCase):
    def make(self, run_fn=fake_run_ok, disks=DISKS):
        self.reboots = []
        win = IU.InstallerWindow(disk_provider=lambda: list(disks), run_fn=run_fn,
                                 firmware="uefi", reboot_fn=lambda: self.reboots.append(1),
                                 zones=ZONES, source="/nonexistent/squashfs")
        win.resize(SIZE)
        win.show()
        pump()
        return win

    def fill(self, win):
        win.next()                                   # -> language
        win.language.lang.setCurrentIndex(
            [x[0] for x in IU.LANGUAGES].index("de_DE.UTF-8"))
        self.assertEqual(win.language.keyboard(), "de")   # follows the language
        win.next()                                   # -> time zone
        win.timezone.search.setText("berl")
        self.assertEqual(win.timezone.timezone(), "Europe/Berlin")
        win.next()                                   # -> disk
        self.assertFalse(win.next_btn.isEnabled())
        win.disk.list.setCurrentRow(1)
        self.assertFalse(win.next_btn.isEnabled())   # needs the confirmation
        win.disk.confirm.setChecked(True)
        self.assertTrue(win.next_btn.isEnabled())
        win.next()                                   # -> account
        a = win.account
        a.name.setText("Zoë Example")
        a._name_edited("Zoë Example")
        self.assertEqual(a.user.text(), "zoe")
        self.assertEqual(a.host.text(), "zoe-portals")
        a.pw.setText("secret")
        a._any_edit()
        self.assertFalse(win.next_btn.isEnabled())   # confirmation missing
        self.assertIn("do not match", a.error.text())
        a.pw2.setText("secret")
        a._any_edit()
        self.assertTrue(win.next_btn.isEnabled())
        a.autologin.setChecked(True)

    def test_pages_and_install(self):
        win = self.make()
        shot(win, "01-welcome")
        self.assertFalse(win.back_btn.isVisible())
        self.fill(win)
        win.go(1)
        shot(win, "02-language")
        win.go(2)
        shot(win, "03-timezone")
        win.go(3)
        shot(win, "04-disk")
        win.go(4)
        shot(win, "05-account")
        win.account.no_pw.setChecked(True)
        self.assertTrue(win.next_btn.isEnabled())
        self.assertFalse(win.account.pw.isEnabled())
        shot(win, "05b-account-nopassword")
        win.account.no_pw.setChecked(False)
        win.account.pw.setText("secret")
        win.account.pw2.setText("secret")
        win.account._any_edit()
        win.next()
        self.assertIs(win.stack.currentWidget(), win.summary)
        self.assertEqual(win.next_btn.text(), "Install")
        shot(win, "06-summary")

        plan = win.plan()
        self.assertEqual((plan.disk, plan.locale, plan.keyboard, plan.timezone, plan.username,
                          plan.password, plan.autologin, plan.firmware),
                         ("/dev/sda", "de_DE.UTF-8", "de", "Europe/Berlin", "zoe", "secret",
                          True, "uefi"))
        self.assertEqual(plan.problems(), [])

        # the installing page with progress and details, before the worker runs
        page = win.installing_page
        win.go(win.pages.index(page))
        page.set_progress(0.42, "Copying files")
        for i in range(12):
            page.add_log(f"$ rsync ... ({i * 8}%)")
        shot(win, "07-installing")
        page.show_details(True)
        shot(win, "07b-installing-details")
        page.show_details(False)

        win.go(win.pages.index(win.summary))
        win.next()                                    # starts the worker thread
        win.thread.wait(5000)
        pump(0.3)
        self.assertIs(win.stack.currentWidget(), win.done)
        self.assertEqual(fake_run_ok.plans[-1].username, "zoe")
        shot(win, "08-done")
        win.done.restart_btn.click()
        self.assertEqual(self.reboots, [1])
        win.close()

    def test_failure_shows_step_and_log(self):
        win = self.make(run_fn=fake_run_fail)
        self.fill(win)
        win.next()
        win.next()
        win.thread.wait(5000)
        pump(0.3)
        page = win.installing_page
        self.assertTrue(page.fail.isVisible())
        self.assertIn("Step 11", page.fail.label.text())
        self.assertIn("Installing the boot loader", page.fail.label.text())
        self.assertTrue(page.log.isVisible())
        self.assertIn("efibootmgr", page.log.toPlainText())
        self.assertFalse(win.installing)
        shot(win, "09-failed")
        win.close()

    def test_no_disks(self):
        win = self.make(disks=[])
        win.go(3)
        self.assertIn("No disk", win.disk.empty.text())
        self.assertFalse(win.next_btn.isEnabled())
        shot(win, "04b-disk-none")
        win.close()

    def test_close_blocked_while_installing(self):
        win = self.make()
        win.installing = True
        from PySide6.QtWidgets import QMessageBox
        orig = QMessageBox.information
        QMessageBox.information = staticmethod(lambda *a, **k: None)
        try:
            self.assertFalse(win.close())
        finally:
            QMessageBox.information = orig
        win.installing = False
        self.assertTrue(win.close())


if __name__ == "__main__":
    unittest.main()
