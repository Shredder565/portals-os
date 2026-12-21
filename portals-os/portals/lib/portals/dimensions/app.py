"""Dimensions: start-up (Program.Main on Windows): command line, graphics
safe mode, one running browser per user (a second start hands its
addresses to the first), then the first window."""
import argparse
import hashlib
import json
import os
import sys
import time

from . import logic

SAFE_FLAGS = ["--disable-gpu", "--disable-gpu-compositing"]
# Drivers without 3D acceleration: Chromium's GPU process only gets in the way there.
NO_GPU_DRIVERS = {"simple-framebuffer", "simpledrm", "efi-framebuffer", "vesa-framebuffer"}
CRASH_WINDOW = 20          # seconds: a crash this soon after start counts as a GPU start-up crash


def parse_args(argv):
    p = argparse.ArgumentParser(
        prog="dimensions",
        description="Dimensions, the Portals web browser.")
    p.add_argument("urls", nargs="*", metavar="URL", help="addresses (or search words) to open")
    p.add_argument("--private", "--incognito", action="store_true",
                   help="open a private window (nothing is kept after it closes)")
    p.add_argument("--new-window", action="store_true", help="open the addresses in a new window")
    p.add_argument("--safe", action="store_true",
                   help="graphics safe mode: no GPU acceleration (use when pages stay blank or crash)")
    p.add_argument("--gpu", action="store_true",
                   help="use the GPU again after Dimensions switched to safe mode by itself")
    return p.parse_args(argv)


# ---------------------------------------------------------------- GPU -------

def _gpu_off_marker(data):
    return os.path.join(data, "gpu-off")


def _starting_marker(data):
    return os.path.join(data, "starting")


def decide_safe(args, data, drivers=None):
    """(safe, reason). Safe mode turns GPU acceleration off: asked for with
    --safe, on machines without a 3D driver, or after a crash right at
    start (remembered until `dimensions --gpu`)."""
    if args.safe:
        return True, "asked for (--safe)"
    if args.gpu:
        for p in (_gpu_off_marker(data), _starting_marker(data)):
            try:
                os.unlink(p)
            except OSError:
                pass
        return False, ""
    if os.path.exists(_gpu_off_marker(data)):
        return True, "Dimensions crashed while starting before (start with --gpu to try the GPU again)"
    try:
        st = os.stat(_starting_marker(data))
        if time.time() - st.st_mtime < 7 * 86400 and not _marker_owner_alive(data):
            logic.write_atomic(_gpu_off_marker(data), "crashed while starting\n")
            return True, "Dimensions crashed while starting last time"
    except OSError:
        pass
    if drivers is None:
        try:
            from .. import gpuquirks
            drivers = gpuquirks.drm_drivers()
        except Exception:  # noqa: BLE001
            drivers = []
    if drivers and all(d in NO_GPU_DRIVERS for d in drivers):
        return True, "no 3D graphics driver"
    return False, ""


def _marker_owner_alive(data):
    try:
        with open(_starting_marker(data)) as f:
            pid = int(f.read().strip() or 0)
    except (OSError, ValueError):
        return False
    if pid <= 0 or pid == os.getpid():
        return False
    try:
        os.kill(pid, 0)
        return True
    except PermissionError:
        return True
    except OSError:
        return False


def chromium_flags(env, safe):
    flags = (env.get("QTWEBENGINE_CHROMIUM_FLAGS") or "").split()
    if safe:
        flags += [f for f in SAFE_FLAGS if f not in flags]
    return " ".join(flags)


# ------------------------------------------------------------ one instance ---

def server_name(data):
    h = hashlib.sha1(os.path.realpath(data).encode()).hexdigest()[:12]
    return f"dimensions-{os.getuid()}-{h}"


def send_to_running(name, message, timeout_ms=1500):
    from PySide6.QtNetwork import QLocalSocket
    s = QLocalSocket()
    s.connectToServer(name)
    if not s.waitForConnected(timeout_ms):
        return False
    s.write((json.dumps(message) + "\n").encode())
    s.flush()
    s.waitForBytesWritten(timeout_ms)
    s.disconnectFromServer()
    return True


def message_for(args):
    urls = []
    for u in args.urls:
        if os.path.exists(u):
            u = "file://" + os.path.abspath(u)
        urls.append(logic.address_to_url(u) or u)
    return {"urls": urls, "private": bool(args.private), "new_window": bool(args.new_window)}


def handle_message(browser, msg):
    from . import window
    urls = msg.get("urls") or []
    if msg.get("private"):
        return window.open_window(browser, urls, private=True)
    normal = [w for w in window.windows if not w.private]
    if msg.get("new_window") or not normal or not urls:
        return window.open_window(browser, urls)
    win = normal[-1]
    for u in urls:
        win.new_tab(u)
    win.show()
    win.raise_()
    win.activateWindow()
    return win


def listen(browser, name):
    from PySide6.QtNetwork import QLocalServer
    server = QLocalServer(browser)
    server.setSocketOptions(QLocalServer.SocketOption.UserAccessOption)
    if not server.listen(name):
        QLocalServer.removeServer(name)        # a stale socket of a crashed run
        server.listen(name)

    def on_conn():
        sock = server.nextPendingConnection()
        buf = bytearray()

        def read():
            buf.extend(bytes(sock.readAll()))
            if b"\n" in buf:
                line = bytes(buf).split(b"\n", 1)[0]
                try:
                    handle_message(browser, json.loads(line.decode()))
                except (ValueError, TypeError):
                    pass
                sock.disconnectFromServer()
        sock.readyRead.connect(read)
        sock.disconnected.connect(sock.deleteLater)
    server.newConnection.connect(on_conn)
    return server


# -------------------------------------------------------------------- main ---

def main(argv=None):
    args = parse_args(list(sys.argv[1:] if argv is None else argv))
    data = logic.data_dir()
    os.makedirs(data, exist_ok=True)
    msg = message_for(args)
    name = server_name(data)
    if send_to_running(name, msg):          # Dimensions already runs: it opens them
        return 0
    safe, reason = decide_safe(args, data)
    os.environ["QTWEBENGINE_CHROMIUM_FLAGS"] = chromium_flags(os.environ, safe)
    if safe:
        os.environ.setdefault("QT_QUICK_BACKEND", "software")
        print(f"dimensions: graphics safe mode ({reason})", file=sys.stderr)

    from PySide6.QtCore import QCoreApplication, Qt, QTimer
    QCoreApplication.setAttribute(Qt.ApplicationAttribute.AA_ShareOpenGLContexts)
    from PySide6 import QtWebEngineWidgets  # noqa: F401 - must load before QApplication
    from .. import ui

    app = ui.make_app(sys.argv[:1], logic.APP_NAME, logic.DESKTOP_ID, "portals-dimensions", "web-browser")

    from . import engine, icons, window
    if not icons.app_icon().isNull():
        app.setWindowIcon(icons.app_icon())
    engine_marker = _starting_marker(data)
    try:
        logic.write_atomic(engine_marker, str(os.getpid()) + "\n")
    except OSError:
        engine_marker = None

    def started():
        if engine_marker:
            try:
                os.unlink(engine_marker)
            except OSError:
                pass
    QTimer.singleShot(CRASH_WINDOW * 1000, started)
    app.aboutToQuit.connect(started)
    # A logout or `kill` is no crash: quit normally (which also clears the marker).
    import signal
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(sig, lambda *_a: app.quit())
    tick = QTimer(app)              # lets Python run its signal handlers
    tick.timeout.connect(lambda: None)
    tick.start(500)

    browser = engine.Browser(data)
    server = listen(browser, name)
    handle_message(browser, msg)
    rc = app.exec()
    server.close()
    # Pages before their profile: close what is left and run the pending deletions.
    from PySide6.QtCore import QEvent
    for w in list(window.windows):
        w.close()
    for _ in range(3):
        app.sendPostedEvents(None, QEvent.Type.DeferredDelete)
    return rc
