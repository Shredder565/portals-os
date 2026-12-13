"""A fake libpam written in Python, for tests (never real PAM).

It has the same functions as libpam.so.0 and talks to the application's
conversation function through real ctypes callbacks, so the marshalling in
portals.login.pam (message arrays, malloc'ed answers, env lists) is
exercised for real.

Accounts (dict or the JSON file in $PORTALS_LOGIN_TEST_PAM_USERS):
  {"alice": {"password": "secret"},
   "bob":   {"password": "old", "expired": true},     # must change password
   "carol": {"password": "pw", "locked": true},       # acct_mgmt: denied
   "dave":  {"password": "pw", "acct_expired": true}}
Events go to $PORTALS_LOGIN_TEST_PAM_LOG (one JSON object per line).
"""
import ctypes
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.normpath(os.path.join(HERE, "..", "..", "lib")))

from portals.login import pam as P  # noqa: E402


class FakeLibPam:
    def __init__(self, users, log_path=None):
        self.users = users
        self.log_path = log_path
        self.libc = P.load_libc()
        self.handles = {}
        self.next = 1
        self.events = []
        self.passwords_changed = {}

    # ------------------------------------------------------------ helpers
    def _log(self, **ev):
        self.events.append(ev)
        if self.log_path:
            with open(self.log_path, "a", encoding="utf-8") as f:
                f.write(json.dumps(ev) + "\n")

    def _st(self, h):
        return self.handles[getattr(h, "value", h)]

    def _converse(self, st, msgs):
        n = len(msgs)
        objs = [P.PamMessage(style, text.encode()) for style, text in msgs]
        arr = (ctypes.POINTER(P.PamMessage) * n)(*[ctypes.pointer(o) for o in objs])
        resp = ctypes.POINTER(P.PamResponse)()
        rc = st["conv"].conv(n, ctypes.cast(arr, ctypes.POINTER(ctypes.POINTER(P.PamMessage))),
                             ctypes.pointer(resp), None)
        if rc != P.PAM_SUCCESS:
            return rc, None
        answers = []
        for i in range(n):
            p = resp[i].resp
            if p:
                s = ctypes.string_at(p)
                answers.append(s.decode())
                ctypes.memset(p, 0, len(s))
                self.libc.free(p)
            else:
                answers.append(None)
        self.libc.free(ctypes.cast(resp, ctypes.c_void_p))
        return P.PAM_SUCCESS, answers

    def _ask(self, st, style, text):
        rc, ans = self._converse(st, [(style, text)])
        return rc, (ans[0] if ans else None)

    # ------------------------------------------------------------ libpam
    def pam_start(self, service, user, conv_ptr, handle_ptr):
        h = self.next
        self.next += 1
        self.handles[h] = {"service": service.decode(), "user": user.decode() if user else "",
                           "conv": conv_ptr.contents, "items": {}, "env": {}, "keep": []}
        handle_ptr[0] = h
        self._log(call="start", service=service.decode(), user=user.decode() if user else "")
        return P.PAM_SUCCESS

    def pam_end(self, h, status):
        self.handles.pop(getattr(h, "value", h), None)
        self._log(call="end", status=status)
        return P.PAM_SUCCESS

    def pam_set_item(self, h, item, value):
        st = self._st(h)
        st["items"][item] = ctypes.string_at(value).decode() if value else ""
        return P.PAM_SUCCESS

    def pam_get_item(self, h, item, out):
        st = self._st(h)
        val = st["user"] if item == P.PAM_USER else st["items"].get(item)
        if val is None:
            out[0] = None
            return P.PAM_SUCCESS
        buf = ctypes.create_string_buffer(val.encode())
        st["keep"].append(buf)
        out[0] = ctypes.cast(buf, ctypes.c_void_p).value
        return P.PAM_SUCCESS

    def pam_strerror(self, h, rc):
        return f"fake PAM error {rc}".encode()

    def pam_authenticate(self, h, flags):
        st = self._st(h)
        acct = self.users.get(st["user"])
        if st["service"].endswith("-autologin") or st["service"].endswith("-greeter"):
            self._log(call="authenticate", user=st["user"], result="permit")
            return P.PAM_SUCCESS if acct is not None or st["service"].endswith("-greeter") else P.PAM_USER_UNKNOWN
        rc, answer = self._ask(st, P.PAM_PROMPT_ECHO_OFF, "Password: ")
        if rc != P.PAM_SUCCESS:
            return rc
        current = self.passwords_changed.get(st["user"], (acct or {}).get("password"))
        ok = acct is not None and answer == current
        self._log(call="authenticate", user=st["user"], result="ok" if ok else "fail")
        return P.PAM_SUCCESS if ok else P.PAM_AUTH_ERR

    def pam_acct_mgmt(self, h, flags):
        st = self._st(h)
        acct = self.users.get(st["user"], {})
        if acct.get("locked"):
            return P.PAM_PERM_DENIED
        if acct.get("acct_expired"):
            return P.PAM_ACCT_EXPIRED
        if acct.get("expired") and st["user"] not in self.passwords_changed:
            return P.PAM_NEW_AUTHTOK_REQD
        return P.PAM_SUCCESS

    def pam_chauthtok(self, h, flags):
        st = self._st(h)
        acct = self.users.get(st["user"], {})
        rc, _ = self._converse(st, [(P.PAM_TEXT_INFO, "You are required to change your password immediately")])
        if rc:
            return rc
        rc, old = self._ask(st, P.PAM_PROMPT_ECHO_OFF, "Current password: ")
        if rc:
            return rc
        if old != acct.get("password"):
            return P.PAM_AUTHTOK_ERR
        rc, new1 = self._ask(st, P.PAM_PROMPT_ECHO_OFF, "New password: ")
        if rc:
            return rc
        rc, new2 = self._ask(st, P.PAM_PROMPT_ECHO_OFF, "Retype new password: ")
        if rc:
            return rc
        if not new1 or new1 != new2:
            self._converse(st, [(P.PAM_ERROR_MSG, "Sorry, passwords do not match.")])
            return P.PAM_AUTHTOK_ERR
        self.passwords_changed[st["user"]] = new1
        self._log(call="chauthtok", user=st["user"], result="changed")
        return P.PAM_SUCCESS

    def pam_setcred(self, h, flags):
        self._log(call="setcred", flags=flags)
        return P.PAM_SUCCESS

    def pam_open_session(self, h, flags):
        st = self._st(h)
        st["env"]["XDG_SESSION_ID"] = f"fake{getattr(h, 'value', h)}"
        st["env"]["FAKE_PAM_SERVICE"] = st["service"]
        self._log(call="open_session", user=st["user"], service=st["service"],
                  tty=st["items"].get(P.PAM_TTY, ""), env=dict(st["env"]))
        return P.PAM_SUCCESS

    def pam_close_session(self, h, flags):
        self._log(call="close_session", user=self._st(h)["user"])
        return P.PAM_SUCCESS

    def pam_putenv(self, h, entry):
        k, _, v = entry.decode().partition("=")
        self._st(h)["env"][k] = v
        return P.PAM_SUCCESS

    def pam_getenvlist(self, h):
        env = self._st(h)["env"]
        n = len(env)
        arr = self.libc.calloc(n + 1, ctypes.sizeof(ctypes.c_void_p))
        out = ctypes.cast(arr, ctypes.POINTER(ctypes.c_void_p))
        for i, (k, v) in enumerate(env.items()):
            b = f"{k}={v}".encode()
            buf = self.libc.malloc(len(b) + 1)
            ctypes.memmove(buf, b, len(b))
            ctypes.memset(buf + len(b), 0, 1)
            out[i] = buf
        return out


def make_lib():
    path = os.environ.get("PORTALS_LOGIN_TEST_PAM_USERS", "")
    users = {}
    if path:
        with open(path, encoding="utf-8") as f:
            users = json.load(f)
    return FakeLibPam(users, os.environ.get("PORTALS_LOGIN_TEST_PAM_LOG") or None)
