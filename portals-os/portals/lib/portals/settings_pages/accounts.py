"""Accounts: your name and picture, change your password, other users.

Passwords are only ever typed into our own dialogs and handed to passwd on a
pseudo-terminal (backend.converse) or to chpasswd on stdin: never on a
command line, never logged."""
import os
import re

from PySide6.QtCore import QRectF, QSize, Qt
from PySide6.QtGui import QBrush, QColor, QImage, QPainter, QPainterPath, QPixmap
from PySide6.QtWidgets import (QCheckBox, QDialog, QDialogButtonBox, QFileDialog, QFormLayout,
                               QHBoxLayout, QLabel, QLineEdit, QMessageBox, QPushButton,
                               QVBoxLayout)

from .. import ui
from . import backend
from .common import PasswordDialog, Page, clear_layout

HOME = None                 # tests point this elsewhere
LOGIN_RE = re.compile(r"^[a-z_][a-z0-9_-]{0,31}$")
ADMIN_GROUPS = ("sudo", "wheel", "admin")
# Run as root by pkexec: create the user, set the password from stdin
# ("login:password", read by chpasswd) and optionally make them an admin.
ADD_USER_SCRIPT = ('adduser --disabled-password --comment "$1" "$2" </dev/null >&2 && '
                   'chpasswd && if [ "$3" = 1 ]; then adduser "$2" sudo </dev/null >&2; fi')


def home():
    return HOME or os.path.expanduser("~")


def face_path():
    return os.path.join(home(), ".face")


def parse_passwd(text):
    users = []
    for line in text.splitlines():
        f = line.split(":")
        if len(f) < 7:
            continue
        try:
            uid = int(f[2])
        except ValueError:
            continue
        users.append({"login": f[0], "uid": uid, "name": f[4].split(",")[0].strip(),
                      "home": f[5], "shell": f[6]})
    return users


def human_users(users):
    return [u for u in users if 1000 <= u["uid"] < 60000
            and not u["shell"].endswith(("nologin", "false"))]


def read_state():
    uid = os.getuid()
    r = backend.run(["getent", "passwd"], timeout=15)
    users = parse_passwd(r.out) if r.ok else []
    me = next((u for u in users if u["uid"] == uid), None)
    if me is None:
        import pwd
        p = pwd.getpwuid(uid)
        me = {"login": p.pw_name, "uid": uid, "name": p.pw_gecos.split(",")[0], "home": p.pw_dir,
              "shell": p.pw_shell}
    r = backend.run(["id", "-nG", me["login"]], timeout=10)
    groups = r.out.split() if r.ok else []
    me["admin"] = any(g in groups for g in ADMIN_GROUPS)
    others = [u for u in human_users(users) if u["uid"] != uid]
    return {"me": me, "others": others, "face": face_path() if os.path.isfile(face_path())
            else None}


def passwd_message(text):
    """A short reason from passwd's output."""
    lines = [ln.strip() for ln in (text or "").splitlines()
             if ln.strip() and not re.search(r"(?i)password[^\n:]*:\s*$", ln.strip())
             and not ln.lower().startswith("changing password")]
    for ln in lines:
        if "BAD PASSWORD" in ln:
            return "That password is too easy to guess: " + ln.split(":", 1)[1].strip()
    joined = " ".join(lines)
    if re.search(r"(?i)authentication token manipulation|authentication failure", joined):
        return "The current password is incorrect."
    if re.search(r"(?i)password unchanged|do not match|mismatch", joined):
        return "The password was not changed."
    return lines[-1] if lines else "The password was not changed."


def change_password(current, new):
    r = backend.converse(["passwd"], [current, new, new], timeout=60)
    if not r.ok:
        raise backend.CommandError(passwd_message(r.out))
    return True


def add_user(full_name, login, password, admin=False):
    if not LOGIN_RE.match(login):
        raise backend.CommandError("User names use lowercase letters, digits, - and _, and "
                                   "start with a letter.")
    r = backend.run(["pkexec", "sh", "-c", ADD_USER_SCRIPT, "sh", full_name, login,
                     "1" if admin else "0"], input=f"{login}:{password}\n", timeout=300)
    if r.rc in (126, 127):
        raise backend.CommandError("You weren't allowed to add an account.")
    if not r.ok:
        raise backend.CommandError(f"Couldn't add the account: {r.message()}")


def remove_user(login):
    r = backend.run(["pkexec", "deluser", "--remove-home", login], timeout=300)
    if r.rc in (126, 127):
        raise backend.CommandError("You weren't allowed to remove the account.")
    if not r.ok:
        raise backend.CommandError(f"Couldn't remove the account: {r.message()}")


def save_picture(src, dest=None, size=256):
    """Crop src to a centred square, scale it and save it as ~/.face (PNG);
    ~/.face.icon (read by the sign-in screen) points to it."""
    img = QImage(src)
    if img.isNull():
        raise backend.CommandError("That file isn't a picture Portals can read.")
    side = min(img.width(), img.height())
    img = img.copy((img.width() - side) // 2, (img.height() - side) // 2, side, side)
    img = img.scaled(size, size, Qt.AspectRatioMode.IgnoreAspectRatio,
                     Qt.TransformationMode.SmoothTransformation)
    dest = dest or face_path()
    tmp = dest + ".new"
    if not img.save(tmp, "PNG"):
        raise backend.CommandError("Couldn't save the picture.")
    os.replace(tmp, dest)
    icon = dest + ".icon"
    try:
        if os.path.islink(icon) or not os.path.exists(icon):
            if os.path.lexists(icon):
                os.remove(icon)
            os.symlink(os.path.basename(dest), icon)
    except OSError:
        pass
    return dest


def tell_accounts_service(uid, path):
    """Best effort: also give the picture to AccountsService (sign-in screen)."""
    try:
        backend.dbus_call("org.freedesktop.Accounts", f"/org/freedesktop/Accounts/User{uid}",
                          "org.freedesktop.Accounts.User", "SetIconFile", "s", path,
                          bus="system")
    except backend.CommandError:
        pass


def avatar(path, name, size=88):
    """A round picture: the image, or the initials on a coloured disc."""
    pm = QPixmap(size, size)
    pm.fill(Qt.GlobalColor.transparent)
    p = QPainter(pm)
    p.setRenderHint(QPainter.RenderHint.Antialiasing)
    clip = QPainterPath()
    clip.addEllipse(QRectF(0, 0, size, size))
    p.setClipPath(clip)
    img = QImage(path) if path else QImage()
    if not img.isNull():
        p.drawImage(QRectF(0, 0, size, size), img)
    else:
        p.fillRect(0, 0, size, size, QBrush(QColor("#5b7fa6")))
        initials = "".join(w[0] for w in (name or "?").split()[:2]).upper() or "?"
        f = p.font()
        f.setPixelSize(int(size * 0.38))
        p.setFont(f)
        p.setPen(QColor("white"))
        p.drawText(QRectF(0, 0, size, size), int(Qt.AlignmentFlag.AlignCenter), initials)
    p.end()
    return pm


class AddUserDialog(QDialog):
    def __init__(self, parent):
        super().__init__(parent)
        self.setWindowTitle("Add an account")
        v = QVBoxLayout(self)
        v.addWidget(QLabel("Create an account for someone who uses this computer.", self))
        form = QFormLayout()
        self.full = QLineEdit(self)
        self.login = QLineEdit(self)
        self.pw = QLineEdit(self)
        self.pw2 = QLineEdit(self)
        for e in (self.pw, self.pw2):
            e.setEchoMode(QLineEdit.EchoMode.Password)
        self.admin = QCheckBox("Make this person an administrator", self)
        form.addRow("Full name", self.full)
        form.addRow("User name", self.login)
        form.addRow("Password", self.pw)
        form.addRow("Re-enter password", self.pw2)
        v.addLayout(form)
        v.addWidget(self.admin)
        self.error = ui.muted_label("", self)
        v.addWidget(self.error)
        self.bb = QDialogButtonBox(QDialogButtonBox.StandardButton.Ok |
                                   QDialogButtonBox.StandardButton.Cancel, self)
        self.bb.button(QDialogButtonBox.StandardButton.Ok).setText("Add account")
        self.bb.accepted.connect(self.accept)
        self.bb.rejected.connect(self.reject)
        v.addWidget(self.bb)
        self._auto = True
        self.full.textChanged.connect(self._suggest)
        self.login.textEdited.connect(lambda _t: setattr(self, "_auto", False))
        for e in (self.full, self.login, self.pw, self.pw2):
            e.textChanged.connect(self._check)
        self._check()

    def _suggest(self, text):
        if self._auto:
            s = re.sub(r"[^a-z0-9_-]", "", text.split(" ")[0].lower()) if text else ""
            self.login.setText(s if s[:1].isalpha() else "")

    def _check(self, *_):
        msg = ""
        if self.login.text() and not LOGIN_RE.match(self.login.text()):
            msg = "User names use lowercase letters, digits, - and _, and start with a letter."
        elif self.pw.text() and self.pw2.text() and self.pw.text() != self.pw2.text():
            msg = "The passwords don't match."
        self.error.setText(msg)
        ok = not msg and all(e.text() for e in (self.full, self.login, self.pw, self.pw2))
        self.bb.button(QDialogButtonBox.StandardButton.Ok).setEnabled(ok)

    def ask(self):
        if self.exec() != QDialog.DialogCode.Accepted:
            return None
        return {"name": self.full.text().strip(), "login": self.login.text(),
                "password": self.pw.text(), "admin": self.admin.isChecked()}


class AccountsPage(Page):
    def __init__(self):
        super().__init__("Accounts")
        self.notice_bar()
        self.state = None
        self.ask_change = lambda: PasswordDialog(
            self, "Change your password", "Enter your current password, then the new one.",
            [("Current password", "current"), ("New password", "new"),
             ("Confirm password", "again")], confirm=("new", "again"), ok_text="Change").ask()
        self.ask_new_user = lambda: AddUserDialog(self).ask()
        self.pick_file = lambda: QFileDialog.getOpenFileName(
            self, "Choose a picture", home(), "Pictures (*.png *.jpg *.jpeg *.bmp *.webp)")[0]
        self.confirm_remove = lambda u: QMessageBox.question(
            self, "Delete account and data?",
            f"Deleting {u['name'] or u['login']}'s account removes all of their data from this "
            "computer, including documents, pictures and settings.",
            QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.Cancel,
            QMessageBox.StandardButton.Cancel) == QMessageBox.StandardButton.Yes

        card, v = self.card()
        h = QHBoxLayout()
        h.setSpacing(18)
        self.picture = QLabel(card)
        self.picture.setFixedSize(QSize(88, 88))
        h.addWidget(self.picture)
        col = QVBoxLayout()
        col.setSpacing(2)
        col.addStretch(1)
        self.name = ui.heading("", 1.35, parent=card)
        col.addWidget(self.name)
        self.login = ui.muted_label("", card)
        col.addWidget(self.login)
        self.kind = ui.muted_label("", card)
        col.addWidget(self.kind)
        col.addStretch(1)
        h.addLayout(col, 1)
        v.addLayout(h)

        self.section("Account settings")
        g = self.group()
        self.pic_btn = QPushButton("Browse files")
        self.pic_btn.clicked.connect(self.choose_picture)
        self.row(g, "Your picture", "Shown on the sign-in screen and the Start menu",
                 self.pic_btn, icon=("camera-photo", "user-identity"))
        self.section("Sign-in options")
        g = self.group()
        self.pw_btn = QPushButton("Change")
        self.pw_btn.clicked.connect(self.change_password)
        self.row(g, "Password", "Sign in with your account's password", self.pw_btn,
                 icon=("dialog-password", "lock"))
        self.section("Other users")
        g = self.group()
        self.add_btn = QPushButton("Add account")
        self.add_btn.clicked.connect(self.add_user)
        self.row(g, "Add other user", "Let other people sign in to this computer with their own "
                 "account", self.add_btn, icon=("list-add-user", "list-add"))
        self.others = self.group(g)
        self.finish()
        self.user_rows = {}
        self.loaded = False

    def refresh(self):
        self.background(read_state, done=self.fill)

    def fill(self, st):
        self.state = st
        me = st["me"]
        self.name.setText(me["name"] or me["login"])
        self.login.setText(me["login"])
        self.kind.setText("Administrator" if me.get("admin") else "Standard user")
        self.picture.setPixmap(avatar(st.get("face"), me["name"] or me["login"]))
        clear_layout(self.others)
        self.user_rows = {}
        for u in st["others"]:
            r = self.row(self.others, u["name"] or u["login"], u["login"],
                         icon=("user-identity", "system-users"))
            b = QPushButton("Remove", r)
            b.clicked.connect(lambda _=False, u=u: self.remove_user(u))
            r.add(b)
            r.remove_btn = b
            self.user_rows[u["login"]] = r
        self.others.parentWidget().setVisible(bool(self.user_rows))
        self.loaded = True

    def choose_picture(self):
        path = self.pick_file()
        if not path:
            return False
        try:
            dest = save_picture(path)
        except backend.CommandError as e:
            self.say(str(e), error=True)
            return False
        self.say("Your picture was changed.")
        if self.state:
            self.picture.setPixmap(avatar(dest, ""))
            self.background(tell_accounts_service, self.state["me"]["uid"], dest,
                            done=lambda _v: None)
        return True

    def change_password(self):
        vals = self.ask_change()
        if not vals:
            return False
        self.pw_btn.setEnabled(False)
        self.say("Changing your password…")

        def done(_v):
            self.pw_btn.setEnabled(True)
            self.say("Your password was changed. Use it the next time you sign in.")

        def failed(m):
            self.pw_btn.setEnabled(True)
            self.say(m, error=True)
        self.background(change_password, vals["current"], vals["new"], done=done, failed=failed)
        return True

    def add_user(self):
        vals = self.ask_new_user()
        if not vals:
            return False
        self.say(f"Adding {vals['name']}… You'll be asked for your password.")
        self.act(add_user, vals["name"], vals["login"], vals["password"], vals["admin"],
                 ok=f"{vals['name']} can now sign in to this computer.")
        return True

    def remove_user(self, u):
        if not self.confirm_remove(u):
            return False
        self.act(remove_user, u["login"], busy="Removing the account… You'll be asked for "
                 "your password.", ok=f"{u['name'] or u['login']}'s account was removed.")
        return True
