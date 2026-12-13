#!/usr/bin/python3
"""Quick Settings Backend.qml on portals-netd (offscreen), with the mock
modules of tests/quicksettings/render.py and an "executable" DataSource
that answers `portals net ...` commands. Skipped until Backend.qml has the
portals-netd switch (see the integration notes), or without PySide6.

    python3 portals/tests/net/test_quicksettings_netd.py
"""
import importlib.util
import json
import os
import shutil
import tempfile
import unittest

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
os.environ.setdefault("QT_QUICK_CONTROLS_STYLE", "Basic")
HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))
QS_TESTS = os.path.join(TOP, "tests", "quicksettings")
UI = os.path.join(TOP, "share", "plasma", "plasmoids", "org.portals.quicksettings", "contents",
                  "ui")

try:
    with open(os.path.join(UI, "Backend.qml")) as _f:
        HAS_SWITCH = "portals net status" in _f.read()
except OSError:
    HAS_SWITCH = False
try:
    from PySide6.QtCore import QMetaObject, QObject, QUrl, Slot
    from PySide6.QtGui import QGuiApplication
    from PySide6.QtQml import QQmlComponent, QQmlContext, QQmlEngine
    HAVE_QT = True
except ImportError:   # pragma: no cover
    HAVE_QT = False

DATASOURCE = """import QtQuick
QtObject {
    id: source
    property string engine: ""
    property var connectedSources: []
    property int interval: 0
    readonly property var data: ({})
    signal newData(string sourceName, var data)
    function connectSource(name) {
        if (connectedSources.indexOf(name) >= 0) return;
        connectedSources = connectedSources.concat([name]);
        const out = mockExec.answer(engine, name);
        if (out !== "__PENDING__")
            Qt.callLater(function () { source.newData(name, {"exit code": 0, "stdout": out}); });
    }
    function disconnectSource(name) {
        connectedSources = connectedSources.filter(s => s !== name);
    }
}
"""

HOST = """import QtQuick
import "file://%s"
Item {
    property QtObject b: be
    property bool needsResult: true
    Backend { id: be }
    function airplaneOn() { be.setAirplaneMode(true) }
    function wifiOff() { be.setWifiEnabled(false) }
    function connectCafe() { be.connectNetwork({ConnectionPath: "Cafe's", Uuid: ""}, "secret") }
    function checkNeeds() { needsResult = be.needsPassword({Type: 1, SecurityType: 1, Uuid: ""}) }
}
"""

STATUS = {"running": True, "managing": True, "state": "connected", "wifi_on": True,
          "wifi_hw": True, "airplane": False, "digest": "d1",
          "links": [{"name": "wlan0", "type": "wifi", "state": "connected",
                     "wifi": {"ssid": "Home", "signal": 80, "connecting": ""}}]}
NETS = [{"ssid": "Home", "signal": 80, "security": "WPA2", "in_use": True, "saved": True},
        {"ssid": "Corp", "signal": 70, "security": "WPA2 802.1X", "in_use": False},
        {"ssid": "Cafe's", "signal": 30, "security": "", "in_use": False, "saved": False}]


KEEP = []

if HAVE_QT:
    class MockExec(QObject):
        def __init__(self, running=True):
            super().__init__()
            self.commands = []
            self.running = running
            self.waits = [dict(STATUS, airplane=True, wifi_on=False, digest="d2",
                               links=[dict(STATUS["links"][0], state="unavailable")])]

        @Slot(str, str, result=str)
        def answer(self, engine, name):
            self.commands.append(name)
            if not self.running:
                return json.dumps({"running": False, "error": "not running"})
            if name.startswith("portals net status --json --wait-change"):
                return json.dumps(self.waits.pop(0)) if self.waits else "__PENDING__"
            if name.startswith("portals net status --json"):
                return json.dumps(STATUS)
            if name.startswith("portals net wifi list --json"):
                return json.dumps(NETS)
            return ""


@unittest.skipUnless(HAVE_QT and HAS_SWITCH, "Backend.qml without the portals-netd switch")
class QuickSettingsNetdTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.app = QGuiApplication.instance() or QGuiApplication(["test"])
        spec = importlib.util.spec_from_file_location("qs_render", os.path.join(QS_TESTS,
                                                                                "render.py"))
        cls.render = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.render)
        cls.render.register_mocks()
        cls.tmp = tempfile.mkdtemp()
        mocks = os.path.join(cls.tmp, "mocks")
        shutil.copytree(os.path.join(QS_TESTS, "mocks"), mocks)
        with open(os.path.join(mocks, "org", "kde", "plasma", "plasma5support",
                               "DataSource.qml"), "w") as f:
            f.write(DATASOURCE)
        cls.mocks = mocks
        cls.engine = QQmlEngine()   # one engine: the mock singletons allow only one
        cls.engine.addImportPath(mocks)
        cls.i18n = cls.render.I18n()
        cls.engine.rootContext().setContextObject(cls.i18n)
        cls.engine.rootContext().setContextProperty("mockLog", cls.render.MockLog())

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp)

    def load(self, mock):
        engine = self.engine
        ctx = QQmlContext(engine.rootContext())
        ctx.setContextProperty("mockExec", mock)
        comp = QQmlComponent(engine)
        comp.setData((HOST % UI).encode(), QUrl.fromLocalFile(os.path.join(self.tmp, "h.qml")))
        root = comp.create(ctx)
        self.assertIsNotNone(root, [e.toString() for e in comp.errors()])
        KEEP.append((ctx, comp, root, mock))   # destroyed at exit, not mid-test
        self.render.process(300)
        return root

    def test_netd_mode(self):
        mock = MockExec()
        root = self.load(mock)
        b = root.property("b")
        self.assertTrue(b.property("netd"))
        # the first change (from the long poll) arrived: Airplane mode on, Wi-Fi off
        self.assertTrue(b.property("airplaneMode"))
        self.assertFalse(b.property("wifiEnabled"))
        self.assertEqual(b.property("networkIcon"), "network-flightmode-on-symbolic")
        polls = [c for c in mock.commands if "--wait-change" in c]
        self.assertTrue(polls[0].startswith("portals net status --json --wait-change 25 "
                                            "--known d1"))
        self.assertTrue(polls[-1].startswith("portals net status --json --wait-change 25 "
                                             "--known d2"))
        QMetaObject.invokeMethod(root, "airplaneOn")
        QMetaObject.invokeMethod(root, "wifiOff")
        QMetaObject.invokeMethod(root, "connectCafe")
        QMetaObject.invokeMethod(root, "checkNeeds")
        self.render.process(100)
        self.assertFalse(root.property("needsResult"))
        cmds = [c.split(" #")[0] for c in mock.commands]
        self.assertIn("portals net airplane on", cmds)
        self.assertIn("portals net wifi off", cmds)
        self.assertIn("portals net wifi connect 'Cafe'\\''s' --ask-password", cmds)
        self.assertFalse(any("secret" in c for c in mock.commands))
        model = b.property("networkModel")
        self.assertEqual(model.property("count"), 2)    # enterprise network left out

    def test_initial_state_and_list(self):
        mock = MockExec()
        mock.waits = []          # nothing changes
        root = self.load(mock)
        b = root.property("b")
        self.assertEqual((b.property("netd"), b.property("wifiEnabled"),
                          b.property("airplaneMode"), b.property("activeWifiName")),
                         (True, True, False, "Home"))
        self.assertEqual(b.property("networkIcon"), "network-wireless-100-symbolic")
        self.assertEqual(b.property("networkStatusText"), "Home: Connected")
        self.assertTrue(any(c.startswith("portals net wifi list --json") for c in mock.commands))

    def test_not_running_falls_back(self):
        mock = MockExec(running=False)
        root = self.load(mock)
        b = root.property("b")
        self.assertFalse(b.property("netd"))
        self.assertEqual(len(mock.commands), 1)   # asks again only after 30 s


if __name__ == "__main__":
    unittest.main(verbosity=2)
