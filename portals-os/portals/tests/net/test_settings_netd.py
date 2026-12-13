#!/usr/bin/python3
"""The Settings network page on portals-netd (offscreen; a fake daemon on a
temporary socket). Skipped until settings_pages/network.py has the
portals-netd switch (see the integration notes), or without PySide6.

    QT_QPA_PLATFORM=offscreen python3 portals/tests/net/test_settings_netd.py
"""
import os
import sys
import tempfile
import shutil
import time
import unittest

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(TOP, "lib"))
sys.path.insert(0, os.path.join(TOP, "tests", "settings"))
sys.path.insert(0, HERE)

try:
    from PySide6.QtCore import QCoreApplication, QSize
    from PySide6.QtWidgets import QApplication
    from portals import settings
    from portals.settings_pages import backend, network
    HAVE_QT = True
except ImportError:   # pragma: no cover
    HAVE_QT = False


def wait_until(cond, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        QCoreApplication.processEvents()
        if cond():
            return True
        time.sleep(0.01)
    QCoreApplication.processEvents()
    return cond()


@unittest.skipUnless(HAVE_QT and hasattr(network, "netd"),
                     "Settings network page without the portals-netd switch")
class SettingsOnNetdTest(unittest.TestCase):
    def test_page(self):
        from fakes import FakeRunner
        from test_net import FakeNetd
        self.app = QApplication.instance() or QApplication(["test"])
        tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmp)
        fake = FakeNetd(tmp)
        self.addCleanup(fake.close)
        os.environ["PORTALS_NETD_SOCKET"] = fake.path
        self.addCleanup(os.environ.pop, "PORTALS_NETD_SOCKET", None)
        old = backend.RUNNER
        backend.RUNNER = FakeRunner()    # no nmcli at all: everything goes to portals-netd
        self.addCleanup(setattr, backend, "RUNNER", old)
        w = settings.SettingsWindow("network")
        w.resize(QSize(1000, 720))
        w.show()
        p = w.pages[settings.page_key("network")]
        try:
            self.assertTrue(wait_until(lambda: p.loaded))
            self.assertEqual((p.headline.text(), p.status_text.text()),
                             ("Home", "Connected, secured"))
            self.assertEqual(list(p.net_rows), ["Home", "Cafe"])
            self.assertEqual(p.ethernet_row.desc.text(), "Network cable unplugged")
            props = " ".join(p.props.itemAt(i).widget().text() for i in range(p.props.count()))
            self.assertIn("192.168.1.10/24", props)
            p.net_rows["Cafe"].button.click()
            self.assertTrue(wait_until(lambda: "Connected to Cafe." in p.notice.text()))
            self.assertIn({"cmd": "wifi.connect", "ssid": "Cafe", "iface": "wlan0"},
                          fake.requests)
            p.airplane.click()
            self.assertTrue(wait_until(lambda: {"cmd": "airplane", "on": True}
                                       in fake.requests))
            p.ask_password = lambda ssid: "wrongpass1"
            p.connect({"ssid": "Home2", "security": "WPA2", "signal": 50, "in_use": False})
            self.assertTrue(wait_until(lambda: "Check the password" in p.notice.text()))
            self.assertFalse([c for c in backend.RUNNER.calls if "nmcli" in str(c)])
        finally:
            w.close()
            w.deleteLater()


if __name__ == "__main__":
    unittest.main(verbosity=2)
