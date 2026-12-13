"""The kernel side of portals-bluetooth: management socket, L2CAP sockets
(ATT for LE HID, PSM 1/17/19 for SDP and classic HID), HIDP and uhid.

Python's socket module can create AF_BLUETOOTH sockets but (depending on
how it was built) not always bind or connect them, so addresses are passed
to libc directly (ctypes). The daemon only uses the Kernel object, which
tests replace with a fake one.
"""
import ctypes
import errno
import fcntl
import os
import select
import socket
import struct

from . import classic, mgmt, uhid

AF_BLUETOOTH = mgmt.AF_BLUETOOTH
BTPROTO_L2CAP, BTPROTO_HIDP = 0, 6
SOL_BLUETOOTH, BT_SECURITY = 274, 4
SEC_LOW, SEC_MEDIUM = 1, 2
ATT_CID = 4
ANY = "00:00:00:00:00:00"

_libc = ctypes.CDLL(None, use_errno=True)


def sockaddr_l2(addr, atype=0, psm=0, cid=0):
    """struct sockaddr_l2 (14 bytes: family, psm, bdaddr, cid, address type, pad)."""
    return struct.pack("<HH6sHBx", AF_BLUETOOTH, psm, mgmt.addr_bytes(addr), cid, atype)


def _sys(fn, sock, raw):
    buf = ctypes.create_string_buffer(raw, len(raw))
    if fn(sock.fileno(), buf, len(raw)) != 0:
        e = ctypes.get_errno()
        raise OSError(e, os.strerror(e))


def _peer(sock):
    buf = ctypes.create_string_buffer(16)
    n = ctypes.c_uint(16)
    if _libc.getpeername(sock.fileno(), buf, ctypes.byref(n)) != 0:
        e = ctypes.get_errno()
        raise OSError(e, os.strerror(e))
    return mgmt.addr_str(buf.raw[4:10]), buf.raw[12]


def l2cap_socket(security):
    s = socket.socket(AF_BLUETOOTH, socket.SOCK_SEQPACKET | socket.SOCK_CLOEXEC, BTPROTO_L2CAP)
    s.setsockopt(SOL_BLUETOOTH, BT_SECURITY, bytes([security, 0]))
    return s


def connect(addr, atype=0, psm=0, cid=0, security=SEC_MEDIUM, timeout=20.0):
    """A connected L2CAP socket (blocking mode); OSError on failure."""
    s = l2cap_socket(security)
    try:
        local_type = mgmt.BDADDR_LE_PUBLIC if atype else mgmt.BDADDR_BREDR
        _sys(_libc.bind, s, sockaddr_l2(ANY, local_type, 0, cid))
        os.set_blocking(s.fileno(), False)
        try:
            _sys(_libc.connect, s, sockaddr_l2(addr, atype, psm, cid))
        except OSError as e:
            if e.errno not in (errno.EINPROGRESS, errno.EAGAIN):
                raise
            _, w, _ = select.select([], [s], [], timeout)
            if not w:
                raise OSError(errno.ETIMEDOUT, "the device did not answer") from None
            err = s.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR)
            if err:
                raise OSError(err, os.strerror(err)) from None
        os.set_blocking(s.fileno(), True)
        return s
    except BaseException:
        s.close()
        raise


def listen(psm, security=SEC_MEDIUM):
    s = l2cap_socket(security)
    try:
        _sys(_libc.bind, s, sockaddr_l2(ANY, 0, psm))
        s.listen(5)
        s.setblocking(False)
        return s
    except BaseException:
        s.close()
        raise


class Kernel:
    """What the daemon needs from the kernel."""

    def __init__(self, uhid_dev="/dev/uhid"):
        self.uhid_dev = uhid_dev

    def open_mgmt(self):
        return mgmt.open_control()

    def att_connect(self, addr, atype, timeout=30.0):
        s = connect(addr, atype, cid=ATT_CID, timeout=timeout)
        s.settimeout(None)
        return s

    def l2cap_connect(self, addr, psm, timeout=20.0):
        sec = SEC_LOW if psm == classic.PSM_SDP else SEC_MEDIUM
        return connect(addr, 0, psm=psm, security=sec, timeout=timeout)

    def l2cap_listen(self, psm):
        return listen(psm)

    def accept(self, lsock):
        """(socket, peer address) of a waiting incoming connection."""
        s, _ = lsock.accept()
        s.setblocking(True)
        try:
            return s, _peer(s)[0]
        except OSError:
            s.close()
            raise

    def hidp_add(self, ctrl, intr, info, name):
        req, buf = classic.connadd_request(ctrl.fileno(), intr.fileno(), info, name)
        h = socket.socket(AF_BLUETOOTH, socket.SOCK_RAW | socket.SOCK_CLOEXEC, BTPROTO_HIDP)
        try:
            fcntl.ioctl(h.fileno(), classic.HIDPCONNADD, req)
        finally:
            h.close()
            del buf

    def open_uhid(self):
        try:
            return uhid.Device.open(self.uhid_dev)
        except FileNotFoundError:
            raise OSError(errno.ENOENT,
                          f"the kernel's uhid driver is missing ({self.uhid_dev})") from None
