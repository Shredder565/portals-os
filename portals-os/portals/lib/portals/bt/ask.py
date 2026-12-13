"""Pairing questions as windows (Qt): "Does the device show 123456?",
"Type the code shown on the device", a PIN, or "Type 123456 on the keyboard".

dialog_ask(event) asks in the calling (GUI) thread; GuiAsker makes the same
question callable from a worker thread (Settings pairs in one), blocking it
until the window is answered. Answers have the shape api.pair() expects."""
import threading


def _text(msg):
    name = msg.get("name") or msg.get("address", "")
    pk = f"{msg.get('passkey', 0):06d}"
    kind = msg.get("kind")
    if kind == "display":
        return f"Type {pk} on {name}, then press Enter on it."
    if kind == "confirm" and msg.get("just_works"):
        return f"Pair with {name}?"
    if kind == "confirm":
        return f"Make sure this code is shown on {name}:\n\n{pk}\n\nDoes it match?"
    if kind == "passkey":
        return f"Type the 6-digit code shown on {name}."
    return f"Type the PIN for {name}. (Many devices use 0000.)"


def dialog_ask(msg, parent=None):
    from PySide6.QtWidgets import QApplication, QInputDialog, QLineEdit, QMessageBox
    QApplication.instance() or QApplication(["portals-bt"])
    title, text, kind = "Add a device", _text(msg), msg.get("kind")
    if kind == "display":
        QMessageBox.information(parent, title, text)
        return None
    if kind == "confirm":
        yes = QMessageBox.StandardButton.Yes
        return QMessageBox.question(parent, title, text, yes | QMessageBox.StandardButton.No,
                                    QMessageBox.StandardButton.No) == yes
    value, ok = QInputDialog.getText(parent, title, text, QLineEdit.EchoMode.Normal)
    value = value.strip() if ok else ""
    if kind == "passkey":
        return {"passkey": int(value)} if value.isdigit() and len(value) <= 6 else None
    return {"pin": value} if value else None


def GuiAsker(parent=None):
    """A callable for api.pair()/frontend.pair() from worker threads; create
    it in the GUI thread."""
    from PySide6.QtCore import QObject, Qt, Signal

    class _Asker(QObject):
        asked = Signal(object)

        def __init__(self):
            super().__init__(parent)
            self.asked.connect(self._show, Qt.ConnectionType.QueuedConnection)

        def _show(self, box):
            try:
                box["answer"] = dialog_ask(box["msg"], parent)
            finally:
                box["done"].set()

        def __call__(self, msg):
            if threading.current_thread() is threading.main_thread():
                return dialog_ask(msg, parent)
            box = {"msg": msg, "answer": None, "done": threading.Event()}
            self.asked.emit(box)
            box["done"].wait(msg.get("timeout", 30) + 5)
            return box["answer"]
    return _Asker()
