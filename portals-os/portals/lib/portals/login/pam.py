"""Linux-PAM through ctypes (libpam.so.0), no compiled extension needed.

    pam = Pam("portals-login", "maria", conv)   # conv(style, text) -> answer
    pam.authenticate(); pam.acct_mgmt(); ...; pam.end()

Test seam: pass ``lib=`` (and ``libc=``) to use an object with the same
functions as libpam (tests use a fake written in Python that calls the
conversation function through real ctypes callbacks). The daemon only
allows that seam when not running as root (see worker.load_pam_lib).

Secrets: answers are copied into malloc()ed C buffers that PAM frees; the
Python-side bytearray copies are zeroed right after. Python ``str``
objects cannot be wiped, so callers should hand over bytearrays.
"""
import ctypes
import ctypes.util
from ctypes import (CFUNCTYPE, POINTER, Structure, c_char_p, c_int, c_size_t, c_void_p,
                    cast, pointer, sizeof)

# return codes (security/_pam_types.h)
PAM_SUCCESS = 0
PAM_OPEN_ERR = 1
PAM_SYMBOL_ERR = 2
PAM_SERVICE_ERR = 3
PAM_SYSTEM_ERR = 4
PAM_BUF_ERR = 5
PAM_PERM_DENIED = 6
PAM_AUTH_ERR = 7
PAM_CRED_INSUFFICIENT = 8
PAM_AUTHINFO_UNAVAIL = 9
PAM_USER_UNKNOWN = 10
PAM_MAXTRIES = 11
PAM_NEW_AUTHTOK_REQD = 12
PAM_ACCT_EXPIRED = 13
PAM_SESSION_ERR = 14
PAM_CRED_UNAVAIL = 15
PAM_CRED_EXPIRED = 16
PAM_CRED_ERR = 17
PAM_CONV_ERR = 19
PAM_AUTHTOK_ERR = 20
PAM_AUTHTOK_RECOVERY_ERR = 21
PAM_AUTHTOK_LOCK_BUSY = 22
PAM_AUTHTOK_DISABLE_AGING = 23
PAM_TRY_AGAIN = 24
PAM_IGNORE = 25
PAM_ABORT = 26
PAM_AUTHTOK_EXPIRED = 27

# flags
PAM_SILENT = 0x8000
PAM_DISALLOW_NULL_AUTHTOK = 0x1
PAM_ESTABLISH_CRED = 0x2
PAM_DELETE_CRED = 0x4
PAM_REINITIALIZE_CRED = 0x8
PAM_REFRESH_CRED = 0x10
PAM_CHANGE_EXPIRED_AUTHTOK = 0x20

# items
PAM_SERVICE = 1
PAM_USER = 2
PAM_TTY = 3
PAM_RHOST = 4
PAM_CONV = 5
PAM_AUTHTOK = 6
PAM_OLDAUTHTOK = 7
PAM_RUSER = 8
PAM_USER_PROMPT = 9
PAM_XDISPLAY = 11

# conversation message styles
PAM_PROMPT_ECHO_OFF = 1
PAM_PROMPT_ECHO_ON = 2
PAM_ERROR_MSG = 3
PAM_TEXT_INFO = 4

PAM_MAX_NUM_MSG = 32
PAM_MAX_RESP_SIZE = 512


class PamMessage(Structure):
    _fields_ = [("msg_style", c_int), ("msg", c_char_p)]


class PamResponse(Structure):
    _fields_ = [("resp", c_void_p), ("resp_retcode", c_int)]


CONV_FUNC = CFUNCTYPE(c_int, c_int, POINTER(POINTER(PamMessage)),
                      POINTER(POINTER(PamResponse)), c_void_p)


class PamConv(Structure):
    _fields_ = [("conv", CONV_FUNC), ("appdata_ptr", c_void_p)]


class PamError(Exception):
    def __init__(self, code, text=""):
        super().__init__(text or f"PAM error {code}")
        self.code = code
        self.text = text


def load_libc():
    libc = ctypes.CDLL(ctypes.util.find_library("c") or "libc.so.6", use_errno=True)
    libc.calloc.argtypes = [c_size_t, c_size_t]
    libc.calloc.restype = c_void_p
    libc.malloc.argtypes = [c_size_t]
    libc.malloc.restype = c_void_p
    libc.free.argtypes = [c_void_p]
    libc.free.restype = None
    return libc


def bind(lib):
    """Declare the libpam prototypes on a CDLL (returns lib)."""
    H = c_void_p
    sig = {
        "pam_start": ([c_char_p, c_char_p, POINTER(PamConv), POINTER(c_void_p)], c_int),
        "pam_end": ([H, c_int], c_int),
        "pam_authenticate": ([H, c_int], c_int),
        "pam_acct_mgmt": ([H, c_int], c_int),
        "pam_chauthtok": ([H, c_int], c_int),
        "pam_setcred": ([H, c_int], c_int),
        "pam_open_session": ([H, c_int], c_int),
        "pam_close_session": ([H, c_int], c_int),
        "pam_set_item": ([H, c_int, c_void_p], c_int),
        "pam_get_item": ([H, c_int, POINTER(c_void_p)], c_int),
        "pam_putenv": ([H, c_char_p], c_int),
        "pam_getenvlist": ([H], POINTER(c_void_p)),
        "pam_strerror": ([H, c_int], c_char_p),
    }
    for name, (args, res) in sig.items():
        fn = getattr(lib, name)
        fn.argtypes = args
        fn.restype = res
    return lib


def load_libpam():
    return bind(ctypes.CDLL("libpam.so.0", use_errno=True))


def _wipe(buf):
    if isinstance(buf, bytearray):
        buf[:] = b"\0" * len(buf)


class Pam:
    """One PAM transaction. ``conv(style, text)`` is called for every
    message; for prompts it returns the answer (str or bytearray, which is
    wiped after use) or None to abort the conversation."""

    def __init__(self, service, user, conv, lib=None, libc=None):
        self.lib = lib if lib is not None else load_libpam()
        self.libc = libc if libc is not None else load_libc()
        self._handler = conv
        self._cb = CONV_FUNC(self._conv)  # keep a reference: called from C
        self._conv_struct = PamConv(self._cb, None)
        self._handle = c_void_p()
        self.last = PAM_SUCCESS
        rc = self.lib.pam_start(service.encode(), user.encode() if user else None,
                                pointer(self._conv_struct), pointer(self._handle))
        if rc != PAM_SUCCESS:
            raise PamError(rc, f"pam_start failed ({rc})")

    # -------------------------------------------------------- conversation
    def _conv(self, n, msgs, resp_out, _appdata):
        if n <= 0 or n > PAM_MAX_NUM_MSG:
            return PAM_CONV_ERR
        arr = self.libc.calloc(n, sizeof(PamResponse))
        if not arr:
            return PAM_BUF_ERR
        responses = cast(arr, POINTER(PamResponse))
        try:
            for i in range(n):
                m = msgs[i].contents
                style = int(m.msg_style)
                text = m.msg.decode("utf-8", "replace") if m.msg else ""
                answer = self._handler(style, text)
                if style not in (PAM_PROMPT_ECHO_OFF, PAM_PROMPT_ECHO_ON):
                    continue
                if answer is None:
                    raise PamError(PAM_CONV_ERR, "conversation aborted")
                data = answer if isinstance(answer, bytearray) else bytearray(str(answer).encode("utf-8"))
                try:
                    if b"\0" in data or len(data) >= PAM_MAX_RESP_SIZE:
                        raise PamError(PAM_CONV_ERR, "bad answer")
                    buf = self.libc.malloc(len(data) + 1)
                    if not buf:
                        raise PamError(PAM_BUF_ERR, "out of memory")
                    ctypes.memset(buf, 0, len(data) + 1)
                    if data:
                        src = (ctypes.c_char * len(data)).from_buffer(data)
                        ctypes.memmove(buf, src, len(data))
                        del src
                    responses[i].resp = buf
                finally:
                    _wipe(data)
                    _wipe(answer)
        except Exception as e:  # noqa: BLE001 - nothing may escape into C
            self._free_responses(responses, n)
            return e.code if isinstance(e, PamError) else PAM_CONV_ERR
        resp_out[0] = responses
        return PAM_SUCCESS

    def _free_responses(self, responses, n):
        for i in range(n):
            p = responses[i].resp
            if p:
                ctypes.memset(p, 0, len(ctypes.string_at(p)))
                self.libc.free(p)
                responses[i].resp = None
        self.libc.free(cast(responses, c_void_p))

    # ---------------------------------------------------------------- calls
    def _check(self, rc, what):
        self.last = rc
        if rc != PAM_SUCCESS:
            raise PamError(rc, f"{what}: {self.strerror(rc)}")
        return rc

    def strerror(self, rc):
        try:
            s = self.lib.pam_strerror(self._handle, rc)
        except Exception:  # noqa: BLE001
            s = None
        return s.decode("utf-8", "replace") if s else f"error {rc}"

    def authenticate(self, flags=0):
        return self._check(self.lib.pam_authenticate(self._handle, flags), "authenticate")

    def acct_mgmt(self, flags=0):
        return self._check(self.lib.pam_acct_mgmt(self._handle, flags), "acct_mgmt")

    def chauthtok(self, flags=PAM_CHANGE_EXPIRED_AUTHTOK):
        return self._check(self.lib.pam_chauthtok(self._handle, flags), "chauthtok")

    def setcred(self, flags=PAM_ESTABLISH_CRED):
        return self._check(self.lib.pam_setcred(self._handle, flags), "setcred")

    def open_session(self, flags=0):
        return self._check(self.lib.pam_open_session(self._handle, flags), "open_session")

    def close_session(self, flags=0):
        return self._check(self.lib.pam_close_session(self._handle, flags), "close_session")

    def set_item(self, item, value):
        raw = value.encode("utf-8") if isinstance(value, str) else value
        return self._check(self.lib.pam_set_item(self._handle, item, cast(c_char_p(raw), c_void_p)),
                           "set_item")

    def get_item(self, item):
        out = c_void_p()
        self._check(self.lib.pam_get_item(self._handle, item, pointer(out)), "get_item")
        if not out.value:
            return ""
        return ctypes.string_at(out.value).decode("utf-8", "replace")

    def putenv(self, name, value):
        if "=" in name or "\0" in name + value:
            raise ValueError("bad environment entry")
        return self._check(self.lib.pam_putenv(self._handle, f"{name}={value}".encode()), "putenv")

    def getenvlist(self):
        arr = self.lib.pam_getenvlist(self._handle)
        env = {}
        if not arr:
            return env
        i = 0
        while arr[i]:
            p = arr[i]
            entry = ctypes.string_at(p).decode("utf-8", "replace")
            ctypes.memset(p, 0, len(entry.encode("utf-8", "replace")))
            self.libc.free(p)
            k, sep, v = entry.partition("=")
            if sep and k:
                env[k] = v
            i += 1
        self.libc.free(cast(arr, c_void_p))
        return env

    def end(self, status=None):
        if self._handle.value is None:
            return
        rc = self.lib.pam_end(self._handle, self.last if status is None else status)
        self._handle = c_void_p()
        return rc


def friendly_error(code):
    """What the sign-in screen says for a PAM failure."""
    if code in (PAM_AUTH_ERR, PAM_USER_UNKNOWN, PAM_CRED_INSUFFICIENT):
        return "That password is incorrect. Try again."
    if code == PAM_MAXTRIES:
        return "Too many wrong attempts. Wait a moment and try again."
    if code == PAM_ACCT_EXPIRED:
        return "This account has expired. Ask the administrator of this PC."
    if code == PAM_PERM_DENIED:
        return "This account is locked or not allowed to sign in here."
    if code in (PAM_NEW_AUTHTOK_REQD, PAM_AUTHTOK_EXPIRED):
        return "The password has expired and must be changed."
    if code == PAM_AUTHTOK_ERR:
        return "The new password was not accepted."
    if code == PAM_AUTHINFO_UNAVAIL:
        return "The sign-in service is not available right now."
    if code == PAM_CONV_ERR:
        return "Signing in was cancelled."
    return "Couldn't sign in. Try again."
