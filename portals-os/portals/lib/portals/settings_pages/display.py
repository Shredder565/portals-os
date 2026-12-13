"""System > Display: resolution, refresh rate, scale, orientation (kscreen-doctor)
and Night light (KWin's NightColor settings in kwinrc). Under the Portals
compositor (PORTALS_COMPOSITOR_PID is set) the same page uses wlr-randr and
`portals-compositor config set` instead."""
import json
import os

from PySide6.QtCore import Qt, QTime, QTimer
from PySide6.QtWidgets import (QComboBox, QDialog, QDialogButtonBox, QLabel, QSlider,
                               QTimeEdit, QVBoxLayout, QWidget, QHBoxLayout)

from . import backend
from .common import Debounce, Page, ToggleSwitch

SCALES = [1.0, 1.25, 1.5, 1.75, 2.0]
# kscreen rotation flags -> (kscreen-doctor word, Windows wording)
ROTATIONS = [(1, "normal", "Landscape"), (2, "left", "Portrait"),
             (4, "inverted", "Landscape (flipped)"), (8, "right", "Portrait (flipped)")]
SCHEDULES = [("Constant", "Always on"), ("Automatic", "Sunset to sunrise"),
             ("Timings", "Set hours")]
NIGHT_MAX, NIGHT_MIN = 6500, 2000          # kelvin at strength 0 and 100


def strength_to_kelvin(s):
    k = NIGHT_MAX - (NIGHT_MAX - NIGHT_MIN) * max(0, min(100, s)) / 100
    return int(round(k / 100)) * 100


def kelvin_to_strength(k):
    return int(round((NIGHT_MAX - max(NIGHT_MIN, min(NIGHT_MAX, k))) * 100
                     / (NIGHT_MAX - NIGHT_MIN)))


def _rate(r):
    return int(round(r)) if abs(r - round(r)) < 0.05 else round(r, 2)


def parse_outputs(text):
    """kscreen-doctor -j -> list of connected outputs:
    {name, enabled, modes: [{id, w, h, rate}], current, preferred, scale, rotation}"""
    data = json.loads(text)
    outs = []
    for o in data.get("outputs") or []:
        if not o.get("connected", True):
            continue
        modes = []
        for m in o.get("modes") or []:
            size = m.get("size") or {}
            modes.append({"id": str(m.get("id")), "w": int(size.get("width", 0)),
                          "h": int(size.get("height", 0)),
                          "rate": float(m.get("refreshRate") or 0)})
        outs.append({"name": o.get("name") or str(o.get("id")),
                     "enabled": bool(o.get("enabled", True)),
                     "modes": modes,
                     "current": str(o.get("currentModeId") or ""),
                     "preferred": [str(x) for x in o.get("preferredModes") or []],
                     "scale": float(o.get("scale") or 1.0),
                     "rotation": int(o.get("rotation") or 1),
                     "priority": int(o.get("priority") or 99)})
    outs.sort(key=lambda o: (not o["enabled"], o["priority"], o["name"]))
    return outs


def mode_by_id(out, mid):
    return next((m for m in out["modes"] if m["id"] == mid), None)


def resolutions(out):
    seen = []
    for m in sorted(out["modes"], key=lambda m: (-m["w"] * m["h"], -m["w"])):
        if (m["w"], m["h"]) not in seen:
            seen.append((m["w"], m["h"]))
    return seen


def rates(out, w, h):
    return sorted({_rate(m["rate"]) for m in out["modes"] if (m["w"], m["h"]) == (w, h)},
                  reverse=True)


def pick_mode(out, w, h, rate=None):
    """The mode id for w x h at the refresh rate closest to rate (or the highest)."""
    cands = [m for m in out["modes"] if (m["w"], m["h"]) == (w, h)]
    if not cands:
        return None
    if rate is None:
        return max(cands, key=lambda m: m["rate"])["id"]
    return min(cands, key=lambda m: (abs(m["rate"] - rate), -m["rate"]))["id"]


# ---- Portals compositor (wlroots) -------------------------------------------
WLR_TRANSFORM = {"normal": 1, "90": 2, "180": 4, "270": 8}
WLR_ROTATE = {"normal": "normal", "left": "90", "inverted": "180", "right": "270"}


def under_portals_compositor():
    return bool(os.environ.get("PORTALS_COMPOSITOR_PID"))


def parse_wlr_outputs(text):
    """wlr-randr --json -> the same output dicts parse_outputs gives."""
    outs = []
    for i, o in enumerate(json.loads(text) or []):
        modes, current, preferred = [], "", []
        for m in o.get("modes") or []:
            w, h, r = int(m.get("width", 0)), int(m.get("height", 0)), float(m.get("refresh") or 0)
            mid = f"{w}x{h}@{r:.3f}"
            modes.append({"id": mid, "w": w, "h": h, "rate": r})
            if m.get("current"):
                current = mid
            if m.get("preferred"):
                preferred.append(mid)
        outs.append({"name": o.get("name") or f"output-{i}",
                     "enabled": bool(o.get("enabled", True)),
                     "modes": modes, "current": current, "preferred": preferred,
                     "scale": float(o.get("scale") or 1.0),
                     "rotation": WLR_TRANSFORM.get(str(o.get("transform") or "normal"), 1),
                     "priority": i + 1})
    outs.sort(key=lambda o: (not o["enabled"], o["priority"], o["name"]))
    return outs


def compositor_conf_path():
    base = os.environ.get("XDG_CONFIG_HOME") or os.path.join(os.path.expanduser("~"), ".config")
    return os.path.join(base, "portals", "compositor.conf")


def read_compositor_conf(path=None):
    vals = {}
    try:
        with open(path or compositor_conf_path(), encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line and not line.startswith("#") and "=" in line:
                    k, v = line.split("=", 1)
                    vals[k.strip()] = v.strip()
    except OSError:
        pass
    return vals


def _hm_to_hhmm(text, fallback):
    try:
        h, m = (text or "").split(":")
        return f"{int(h):02d}{int(m):02d}"
    except ValueError:
        return fallback


def wlr_night_state(conf):
    mode = conf.get("night_light", "off")
    try:
        temp = int(conf.get("night_light_temperature", "4500"))
    except ValueError:
        temp = 4500
    return {"active": mode in ("on", "schedule"),
            "mode": "Timings" if mode == "schedule" else "Constant",
            "temp": temp,
            "evening": _hm_to_hhmm(conf.get("night_light_from"), "2100"),
            "morning": _hm_to_hhmm(conf.get("night_light_to"), "0700"),
            "running": None}


def wlr_night_commands(keys, conf):
    """Settings' night-light keys -> `portals-compositor config set` commands.
    "Sunset to sunrise" needs a location the compositor doesn't have: set hours are used."""
    cur = wlr_night_state(conf)
    cur.update(keys)
    cmds = []
    if {"active", "mode"} & set(keys):
        mode = "off" if not cur["active"] else ("on" if cur["mode"] == "Constant" else "schedule")
        cmds.append(["night_light", mode])
    if "temp" in keys:
        cmds.append(["night_light_temperature", str(int(keys["temp"]))])
    for k, name in (("evening", "night_light_from"), ("morning", "night_light_to")):
        if k in keys:
            v = str(keys[k]).zfill(4)
            cmds.append([name, f"{v[:2]}:{v[2:]}"])
    return [["portals-compositor", "config", "set", *c] for c in cmds]


def wlr_output_command(name, what, value):
    cmd = ["wlr-randr", "--output", name]
    if what == "mode":
        return cmd + ["--mode", f"{value}Hz"]
    if what == "rotation":
        return cmd + ["--transform", WLR_ROTATE.get(str(value), "normal")]
    if what == "scale":
        return cmd + ["--scale", str(value)]
    if what == "enable":
        return cmd + ["--on" if value in (True, "true", "1", 1) else "--off"]
    raise ValueError(f"unknown display setting {what}")


def read_state():
    if under_portals_compositor():
        st = {"outputs": None, "error": "", "night": None}
        if backend.which("wlr-randr"):
            try:
                st["outputs"] = parse_wlr_outputs(backend.out(["wlr-randr", "--json"], timeout=15))
            except (backend.CommandError, ValueError) as e:
                st["error"] = f"Could not read the display settings: {e}"
        else:
            st["error"] = "Display settings aren't available: wlr-randr is not installed."
        if backend.which("portals-compositor"):
            st["night"] = wlr_night_state(read_compositor_conf())
        return st
    st = {"outputs": None, "error": "", "night": None}
    if backend.which("kscreen-doctor"):
        try:
            st["outputs"] = parse_outputs(backend.out(["kscreen-doctor", "-j"], timeout=15))
        except (backend.CommandError, ValueError) as e:
            st["error"] = f"Could not read the display settings: {e}"
    else:
        st["error"] = "Display settings aren't available: kscreen-doctor is not installed."
    if backend.which("kwriteconfig6"):
        g = "NightColor"
        st["night"] = {
            "active": backend.kread_bool("kwinrc", g, "Active", False),
            "mode": backend.kread("kwinrc", g, "Mode", "Automatic") or "Automatic",
            "temp": backend.kread_int("kwinrc", g, "NightTemperature", 4500),
            "evening": backend.kread("kwinrc", g, "EveningBeginFixed", "1800") or "1800",
            "morning": backend.kread("kwinrc", g, "MorningBeginFixed", "0600") or "0600",
            "running": None,
        }
        try:
            st["night"]["running"] = bool(backend.dbus_get(
                "org.kde.KWin", "/org/kde/KWin/NightLight", "org.kde.KWin.NightLight",
                "running"))
        except backend.CommandError:
            pass
    return st


def apply_output(name, what, value):
    if under_portals_compositor():
        backend.out(wlr_output_command(name, what, value), timeout=20)
        return
    backend.out(["kscreen-doctor", f"output.{name}.{what}.{value}"], timeout=20)


def write_night(**keys):
    if under_portals_compositor():
        for cmd in wlr_night_commands(keys, read_compositor_conf()):
            backend.out(cmd, timeout=10)
        return
    names = {"active": "Active", "mode": "Mode", "temp": "NightTemperature",
             "evening": "EveningBeginFixed", "morning": "MorningBeginFixed"}
    for k, v in keys.items():
        backend.kwrite("kwinrc", "NightColor", names[k], v)
    backend.kwin_reconfigure()


def _hhmm(text, fallback):
    t = QTime.fromString((text or "").zfill(4), "HHmm")
    return t if t.isValid() else QTime.fromString(fallback, "HHmm")


class KeepDialog(QDialog):
    """'Keep these display settings?' - reverts by itself after 15 seconds."""

    def __init__(self, parent, seconds=15):
        super().__init__(parent)
        self.setWindowTitle("Display settings")
        self.left = seconds
        v = QVBoxLayout(self)
        v.addWidget(QLabel("<b>Keep these display settings?</b>", self))
        self.label = QLabel(self)
        v.addWidget(self.label)
        bb = QDialogButtonBox(self)
        bb.addButton("Keep changes", QDialogButtonBox.ButtonRole.AcceptRole)
        bb.addButton("Revert", QDialogButtonBox.ButtonRole.RejectRole)
        bb.accepted.connect(self.accept)
        bb.rejected.connect(self.reject)
        v.addWidget(bb)
        self.timer = QTimer(self)
        self.timer.timeout.connect(self._tick)
        self.timer.start(1000)
        self._show()

    def _show(self):
        self.label.setText(f"Reverting to previous display settings in {self.left} seconds.")

    def _tick(self):
        self.left -= 1
        if self.left <= 0:
            self.reject()
        self._show()


class DisplayPage(Page):
    def __init__(self):
        super().__init__("Display")
        self._filling = False
        self.notice_bar()
        self.state = None
        self.confirm_keep = lambda: KeepDialog(self).exec() == QDialog.DialogCode.Accepted

        self.pick_group = self.group()
        self.output_combo = QComboBox()
        self.output_combo.setMinimumWidth(220)
        self.output_combo.activated.connect(lambda _i: self.show_output())
        self.pick_row = self.row(self.pick_group, "Select a display to change its settings", "",
                                 self.output_combo, icon=("video-display", "computer"))

        # Brightness & color
        self.night_title = self.section("Brightness & color")
        g = self.night_group = self.group()
        self.night_toggle = ToggleSwitch(name="Night light")
        self.night_toggle.clicked.connect(lambda on: self.set_night(active=on))
        self.night_row = self.row(g, "Night light", "Use warmer colors to help block blue light",
                                  self.night_toggle, icon=("redshift-status-on", "weather-clear-night"))
        self.strength = QSlider(Qt.Orientation.Horizontal)
        self.strength.setRange(0, 100)
        self.strength.setMinimumWidth(220)
        self.strength.setAccessibleName("Night light strength")
        self._strength_later = Debounce(self, lambda v: self.set_night(
            temp=strength_to_kelvin(v)), 400)
        self.strength.valueChanged.connect(lambda v: self._strength_later(v)
                                           if not self._filling else None)
        self.row(g, "Strength", "", self.strength)
        self.schedule = QComboBox()
        for key, label in SCHEDULES:
            self.schedule.addItem(label, key)
        self.schedule.activated.connect(lambda _i: self.set_schedule())
        self.times = QWidget()
        th = QHBoxLayout(self.times)
        th.setContentsMargins(0, 0, 0, 0)
        self.turn_on = QTimeEdit()
        self.turn_off = QTimeEdit()
        for lbl, te in (("Turn on", self.turn_on), ("Turn off", self.turn_off)):
            te.setDisplayFormat("HH:mm")
            te.editingFinished.connect(self.set_schedule)
            th.addWidget(QLabel(lbl, self.times))
            th.addWidget(te)
        self.schedule_row = self.row(g, "Schedule night light", "", self.times, self.schedule)

        # Scale & layout
        self.layout_title = self.section("Scale & layout")
        g = self.layout_group = self.group()
        self.scale = QComboBox()
        for s in SCALES:
            self.scale.addItem(f"{int(round(s * 100))}%",
                               s)
        self.scale.activated.connect(lambda _i: self.set_scale())
        self.row(g, "Scale", "Change the size of text, apps and other items", self.scale,
                 icon=("zoom-in", "zoom-original"))
        self.resolution = QComboBox()
        self.resolution.setMinimumWidth(200)
        self.resolution.activated.connect(lambda _i: self.set_resolution())
        self.row(g, "Display resolution", "Adjust the resolution to fit your connected display",
                 self.resolution, icon=("view-fullscreen", "video-display"))
        self.rotation = QComboBox()
        for flag, _word, label in ROTATIONS:
            self.rotation.addItem(label, flag)
        self.rotation.activated.connect(lambda _i: self.set_rotation())
        self.row(g, "Display orientation", "", self.rotation,
                 icon=("object-rotate-right", "transform-rotate"))
        self.rate_title = self.section("Advanced display")
        g = self.rate_group = self.group()
        self.rate = QComboBox()
        self.rate.activated.connect(lambda _i: self.set_rate())
        self.row(g, "Choose a refresh rate",
                 "A higher rate gives smoother motion, but also uses more power", self.rate,
                 icon=("video-display", "computer"))
        self.finish()
        self._filling = False
        self.loaded = False

    # ------------------------------------------------------------ reading ---
    def refresh(self):
        self.background(read_state, done=self.fill)

    def fill(self, st):
        self.state = st
        self._filling = True
        try:
            outs = st.get("outputs")
            have = bool(outs)
            for w in (self.layout_title, self.rate_title):
                w.setVisible(have)
            for g in (self.layout_group, self.rate_group, self.pick_group):
                g.parentWidget().setVisible(have)
            if st.get("error"):
                self.status(st["error"], error=outs is None and not st.get("night"))
            elif outs == []:
                self.status("No display was found.")
            else:
                self.status("")
            if have:
                cur = self.output_combo.currentData()
                self.output_combo.clear()
                for i, o in enumerate(outs, 1):
                    self.output_combo.addItem(f"{i}: {o['name']}" +
                                              ("" if o["enabled"] else " (off)"), o["name"])
                idx = self.output_combo.findData(cur)
                self.output_combo.setCurrentIndex(max(idx, 0))
                self.pick_group.parentWidget().setVisible(len(outs) > 1)
                self.show_output()
            n = st.get("night")
            self.night_title.setVisible(n is not None)
            self.night_group.parentWidget().setVisible(n is not None)
            if n is not None:
                self.night_toggle.setChecked(n["active"])
                desc = "Use warmer colors to help block blue light"
                if n["active"] and n.get("running") is not None:
                    desc += " — " + ("on now" if n["running"] else "off right now (scheduled)")
                self.night_row.set_desc(desc)
                self.strength.setValue(kelvin_to_strength(n["temp"]))
                idx = self.schedule.findData(n["mode"])
                self.schedule.setCurrentIndex(idx if idx >= 0 else 1)
                self.turn_on.setTime(_hhmm(n["evening"], "1800"))
                self.turn_off.setTime(_hhmm(n["morning"], "0600"))
                self.times.setVisible(self.schedule.currentData() == "Timings")
                for w in (self.strength, self.schedule, self.times):
                    w.setEnabled(n["active"])
        finally:
            self._filling = False
        self.loaded = True

    def output(self):
        name = self.output_combo.currentData()
        for o in (self.state or {}).get("outputs") or []:
            if o["name"] == name:
                return o
        return None

    def show_output(self):
        o = self.output()
        if not o:
            return
        was, self._filling = self._filling, True
        try:
            cur = mode_by_id(o, o["current"]) or (o["modes"][0] if o["modes"] else None)
            pref = mode_by_id(o, o["preferred"][0]) if o["preferred"] else None
            self.resolution.clear()
            for w, h in resolutions(o):
                rec = " (Recommended)" if pref and (pref["w"], pref["h"]) == (w, h) else ""
                self.resolution.addItem(f"{w} × {h}{rec}", (w, h))
            self.rate.clear()
            if cur:
                self.resolution.setCurrentIndex(max(0, self.resolution.findData((cur["w"],
                                                                                 cur["h"]))))
                for r in rates(o, cur["w"], cur["h"]):
                    self.rate.addItem(f"{r} Hz", r)
                self.rate.setCurrentIndex(max(0, self.rate.findData(_rate(cur["rate"]))))
            while self.scale.count() > len(SCALES):
                self.scale.removeItem(self.scale.count() - 1)
            best = min(range(len(SCALES)), key=lambda i: abs(SCALES[i] - o["scale"]))
            if abs(SCALES[best] - o["scale"]) > 0.01:
                self.scale.addItem(f"{int(round(o['scale'] * 100))}% (Custom)", o["scale"])
                best = self.scale.count() - 1
            self.scale.setCurrentIndex(best)
            self.rotation.setCurrentIndex(max(0, self.rotation.findData(o["rotation"])))
            for w in (self.resolution, self.rate, self.scale, self.rotation):
                w.setEnabled(o["enabled"])
        finally:
            self._filling = was

    # ------------------------------------------------------------ changes ---
    def _apply_confirmed(self, name, what, new, old):
        """Apply, then ask to keep it; revert when not kept (or no answer)."""
        def done(_v):
            if not self.alive():
                return
            if self.confirm_keep():
                self.say("")
                self.refresh()
            else:
                self.act(apply_output, name, what, old, ok="Reverted to your previous settings.")

        def failed(m):
            self.say(f"Couldn't change the display: {m}", error=True)
            self.refresh()
        self.background(apply_output, name, what, new, done=done, failed=failed)

    def set_resolution(self):
        o = self.output()
        if not o or self._filling:
            return
        w, h = self.resolution.currentData()
        cur = mode_by_id(o, o["current"])
        mid = pick_mode(o, w, h, cur["rate"] if cur else None)
        if mid and mid != o["current"]:
            self._apply_confirmed(o["name"], "mode", mid, o["current"])

    def set_rate(self):
        o = self.output()
        if not o or self._filling:
            return
        cur = mode_by_id(o, o["current"])
        if not cur:
            return
        mid = pick_mode(o, cur["w"], cur["h"], self.rate.currentData())
        if mid and mid != o["current"]:
            self._apply_confirmed(o["name"], "mode", mid, o["current"])

    def set_rotation(self):
        o = self.output()
        if not o or self._filling:
            return
        words = {f: w for f, w, _l in ROTATIONS}
        new = words[self.rotation.currentData()]
        old = words.get(o["rotation"], "normal")
        if new != old:
            self._apply_confirmed(o["name"], "rotation", new, old)

    def set_scale(self):
        o = self.output()
        if not o or self._filling:
            return
        s = self.scale.currentData()
        if abs(s - o["scale"]) > 0.001:
            self.act(apply_output, o["name"], "scale", f"{s:g}")

    def set_night(self, **keys):
        if self._filling:
            return
        self.act(write_night, **keys)

    def set_schedule(self):
        if self._filling:
            return
        mode = self.schedule.currentData()
        self.times.setVisible(mode == "Timings")
        keys = {"mode": mode}
        if mode == "Timings":
            keys["evening"] = self.turn_on.time().toString("HHmm")
            keys["morning"] = self.turn_off.time().toString("HHmm")
        self.act(write_night, **keys)
