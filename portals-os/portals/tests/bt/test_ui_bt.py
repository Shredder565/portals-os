#!/usr/bin/python3
"""The Settings Bluetooth page and Quick Settings on portals-bluetooth
(offscreen; the real daemon on the fake kernel of btfakes.py). The page and
Quick Settings tests are skipped until they have the portals-bluetooth
switch (see the integration notes); everything is skipped without PySide6.

    QT_QPA_PLATFORM=offscreen python3 portals/tests/bt/test_ui_bt.py
"""
import io
import os
import shutil
import sys
import tempfile
import threading
import time
import unittest

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(TOP, "lib"))
sys.path.insert(0, os.path.join(TOP, "tests", "settings"))
sys.path.insert(0, os.path.join(TOP, "tests", "shell"))
sys.path.insert(0, HERE)

try:
    from PySide6.QtCore import QCoreApplication, QSize
    from PySide6.QtWidgets import QApplication
    HAVE_QT = True
except ImportError:   # pragma: no cover
    HAVE_QT = False

from test_bt import KEYB, MOUSE, Running  # noqa: E402

if HAVE_QT:
    from portals import settings  # noqa: E402
    from portals.bt import ask, cli as btcli  # noqa: E402
    from portals.settings_pages import backend, bluetooth  # noqa: E402
    from portals.shell import quicksettings as Q  # noqa: E402
    PAGE_SWITCH = hasattr(bluetooth, "btd")
    QS_SWITCH = hasattr(Q, "bt_quick_status")
else:
    PAGE_SWITCH = QS_SWITCH = False


def wait_until(cond, timeout=8.0):
    end = time.time() + timeout
    while time.time() < end:
        QCoreApplication.processEvents()
        if cond():
            return True
        time.sleep(0.01)
    QCoreApplication.processEvents()
    return cond()


@unittest.skipUnless(HAVE_QT, "no PySide6")
class GuiAskerTest(unittest.TestCase):
    def test_question_from_a_worker_thread(self):
        app = QApplication.instance() or QApplication(["test"])
        self.assertIsNotNone(app)
        seen = []
        orig = ask.dialog_ask
        ask.dialog_ask = lambda msg, parent=None: (seen.append(
            threading.current_thread() is threading.main_thread()), msg["passkey"] == 7)[1]
        self.addCleanup(setattr, ask, "dialog_ask", orig)
        asker = ask.GuiAsker()
        answers = []
        t = threading.Thread(target=lambda: answers.append(
            asker({"kind": "confirm", "passkey": 7, "name": "Keyboard", "timeout": 5})))
        t.start()
        self.assertTrue(wait_until(lambda: answers))
        t.join()
        self.assertEqual((answers, seen), ([True], [True]))     # asked in the GUI thread
        self.assertIn("000007", ask._text({"kind": "confirm", "passkey": 7, "name": "K"}))


@unittest.skipUnless(PAGE_SWITCH, "Settings Bluetooth page without the portals-bluetooth switch")
class SettingsPageTest(unittest.TestCase):
    def test_page(self):
        from fakes import FakeRunner
        self.app = QApplication.instance() or QApplication(["test"])
        r = Running(self)
        old = backend.RUNNER
        backend.RUNNER = FakeRunner()     # no bluetoothctl: everything goes to portals-bluetooth
        self.addCleanup(setattr, backend, "RUNNER", old)
        scan = bluetooth.scan
        bluetooth.scan = lambda seconds=10: scan(1)
        self.addCleanup(setattr, bluetooth, "scan", scan)
        w = settings.SettingsWindow("bluetooth")
        w.resize(QSize(1000, 720))
        w.show()
        p = w.pages[settings.page_key("bluetooth")]
        try:
            self.assertTrue(wait_until(lambda: p.loaded))
            self.assertTrue(p.toggle.isChecked())
            self.assertIn("Portals Test", p.bt_row.desc.text())
            p.add_btn.click()
            self.assertTrue(wait_until(lambda: p.found_rows))
            self.assertIn(KEYB, p.found_rows)
            p.asker = lambda msg: msg.get("passkey") == 654321     # "Yes, it matches"
            p.found_rows[KEYB].pair_btn.click()
            self.assertTrue(wait_until(lambda: "Apple Keyboard is paired." in p.notice.text()))
            self.assertTrue(wait_until(lambda: KEYB in p.device_rows))
            self.assertTrue(wait_until(
                lambda: p.device_rows[KEYB].desc.text() == "Keyboard · Connected"))
            p.found_rows[MOUSE].pair_btn.click()
            self.assertTrue(wait_until(lambda: MOUSE in p.device_rows))
            p.device_rows[KEYB].remove_btn.click()
            self.assertTrue(wait_until(lambda: KEYB not in p.device_rows))
            p.toggle.click()
            self.assertTrue(wait_until(lambda: p.bt_row.desc.text() == "Off"))
            self.assertFalse(r.status()["powered"])
        finally:
            w.close()
            w.deleteLater()


class CliRunner:
    """Quick Settings' Runner, answering `portals bt ...` in-process."""

    def __init__(self):
        self.calls = []

    def have(self, tool):
        return tool == "portals"

    def run(self, argv, callback=None, key=None, stdin=None):
        self.calls.append(list(argv))
        if argv[:2] != ["portals", "bt"]:
            if callback:
                callback(127, "")
            return
        out = io.StringIO()
        rc = btcli.main(argv[2:], out=out)
        if callback:
            callback(rc, out.getvalue())


@unittest.skipUnless(QS_SWITCH, "Quick Settings without the portals-bluetooth switch")
class QuickSettingsTest(unittest.TestCase):
    def test_tile(self):
        import fixtures
        self.app = QApplication.instance() or QApplication(["test"])
        r = Running(self)
        tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmp)
        runner = CliRunner()
        q = Q.QuickSettings(runner=runner, sysfs=fixtures.make_sysfs(tmp))
        q._refresh_bluetooth()
        self.assertTrue(q.bluetoothAvailable and q.bluetoothOn)
        self.assertEqual(q.bluetoothStatusText, "")
        r.call({"cmd": "scan", "seconds": 1})
        from portals.bt import api
        self.assertTrue(api.pair(MOUSE, path=r.path)["ok"])
        self.assertTrue(wait_until(lambda: r.device(MOUSE)["connected"]))
        q._refresh_bluetooth()
        self.assertEqual(q.bluetoothStatusText, "MX Anywhere 3")
        q.setBluetoothEnabled(False)
        self.assertIn(["portals", "bt", "off"], runner.calls)
        self.assertFalse(q.bluetoothOn)
        self.assertFalse(r.status()["powered"])
        self.assertFalse(any(c[0] in ("bluetoothctl", "rfkill") for c in runner.calls))


if __name__ == "__main__":
    unittest.main(verbosity=2)
