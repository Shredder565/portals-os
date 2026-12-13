"""Test driver loaded into the real greeter process (PORTALS_LOGIN_TEST_DRIVER,
test mode only). Plays a person at the keyboard and logs what the screen
shows to $GREETER_DRIVER_LOG (JSON lines).

Run 1: unlock, wrong password -> wait for the error, screenshot; right
password -> wait for success. Run 2 (after sign-out): log "ready".
"""
import json
import os

from PySide6.QtCore import Qt, QTimer
from PySide6.QtTest import QTest

LOG = os.environ["GREETER_DRIVER_LOG"]
SHOTS = os.environ.get("GREETER_DRIVER_SHOTS", "")
WRONG = os.environ.get("GREETER_DRIVER_WRONG", "wrong-pw")
RIGHT = os.environ.get("GREETER_DRIVER_RIGHT", "secret")


def log(**ev):
    with open(LOG, "a", encoding="utf-8") as f:
        f.write(json.dumps(ev) + "\n")


def install(g):
    count_file = LOG + ".runs"
    try:
        with open(count_file) as f:
            run = int(f.read()) + 1
    except (OSError, ValueError):
        run = 1
    with open(count_file, "w") as f:
        f.write(str(run))
    root, view, backend = g.root, g.view, g.backend
    state = {"step": "wait-hello", "ticks": 0}

    def child(name):
        from PySide6.QtCore import QObject
        return root.findChild(QObject, name)

    def type_text(text):
        for ch in text:
            QTest.keyClick(view, ch)

    def tick():
        state["ticks"] += 1
        if state["ticks"] > 400:  # 40 s
            log(run=run, event="timeout", step=state["step"])
            timer.stop()
            return
        step = state["step"]
        if step == "wait-hello":
            if "hello" in backend.events:
                log(run=run, event="ready", users=backend.users.rowCount(),
                    current=root.property("currentUserName"))
                if run >= 2:
                    timer.stop()
                    return
                QTest.keyClick(view, Qt.Key_Space)
                state["step"] = "unlocking"
                state["wait"] = state["ticks"] + 8
        elif step == "unlocking" and state["ticks"] >= state["wait"]:
            type_text(WRONG)
            QTest.keyClick(view, Qt.Key_Return)
            state["step"] = "wait-failed"
        elif step == "wait-failed":
            if "failed" in backend.events:
                state["step"] = "after-failed"
                state["wait"] = state["ticks"] + 6
        elif step == "after-failed" and state["ticks"] >= state["wait"]:
            log(run=run, event="error-shown", text=child("errorText").property("text"),
                field=child("passwordField").property("text"))
            if SHOTS:
                view.grabWindow().save(os.path.join(SHOTS, "e2e-wrong-password.png"))
            type_text(RIGHT)
            QTest.keyClick(view, Qt.Key_Return)
            state["step"] = "wait-success"
        elif step == "wait-success":
            if backend.succeeded:
                log(run=run, event="success", welcome=root.property("welcome"))
                timer.stop()

    timer = QTimer(view)
    timer.setInterval(100)
    timer.timeout.connect(tick)
    timer.start()
