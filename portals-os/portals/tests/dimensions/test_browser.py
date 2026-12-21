"""Offscreen end-to-end tests of Dimensions with real QtWebEngine.

Run:  python3 -m pytest portals/tests/dimensions/test_browser.py
Each mode of browser_check.py runs in its own process (QtWebEngine reads its
Chromium flags once per process, and the private-window check needs a fresh
home folder). Local servers only; nothing is fetched from the internet.
Needs QtWebEngine for PySide6 and openssl; skipped without them.
For CI (root, no GPU) the Chromium flags default to --no-sandbox --disable-gpu.
Screenshots go to portals/tests/dimensions/screens/.
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))

try:
    import PySide6.QtWebEngineWidgets  # noqa: F401
    HAVE_WEBENGINE = True
except ImportError:
    HAVE_WEBENGINE = False

pytestmark = [
    pytest.mark.skipif(not HAVE_WEBENGINE, reason="QtWebEngine for PySide6 is not installed"),
    pytest.mark.skipif(not shutil.which("openssl"), reason="openssl is needed for the local HTTPS server"),
]


def run_check(mode):
    out = tempfile.mktemp(prefix=f"dimensions-{mode}-", suffix=".json")
    env = dict(os.environ)
    env.setdefault("QT_QPA_PLATFORM", "offscreen")
    env.setdefault("QTWEBENGINE_CHROMIUM_FLAGS", "--no-sandbox --disable-gpu")
    r = subprocess.run([sys.executable, os.path.join(HERE, "browser_check.py"), mode, out],
                       env=env, capture_output=True, text=True, timeout=600)
    try:
        with open(out) as f:
            results = json.load(f)
    except (OSError, ValueError):
        pytest.fail(f"browser_check.py {mode} gave no results (exit {r.returncode}):\n"
                    f"{r.stdout[-3000:]}\n{r.stderr[-3000:]}")
    finally:
        if os.path.exists(out):
            os.unlink(out)
    return results, r.stdout


def assert_all(results, out, expected):
    failed = {k: v["detail"] for k, v in results.items() if not v["ok"]}
    assert not failed, f"{failed}\n--- output:\n{out[-4000:]}"
    missing = [k for k in expected if k not in results]
    assert not missing, f"checks that did not run: {missing}\n--- output:\n{out[-4000:]}"


def test_browser_main():
    results, out = run_check("main")
    print("\n".join(f"{'PASS' if v['ok'] else 'FAIL'} {k}: {v['detail'][:160]}" for k, v in results.items()))
    assert_all(results, out, [
        "page loads", "blocked requests counted", "blocked requests never reach the server",
        "Sec-GPC and DNT on every request", "navigator.globalPrivacyControl",
        "first-party cookie accepted", "third-party cookie refused",
        "third-party cookie not stored for a later visit", "shields off lets requests through",
        "shields-off.txt saved", "sponsor skipper asks the API (through the fetch bridge)",
        "sponsor segment skipped", "Super Chat hidden (css, document_start)",
        "Super Chat hidden in the chat frame (all_frames)", "content scripts only on matching sites",
        "pop-up without a click dropped", "pop-up from a click opens a tab", "middle-click closes a tab",
        "http upgraded to https", "https failure asks, then loads http",
        "insecure choice remembered for this run", "download saved to ~/Downloads", "downloads list",
        "Ctrl+T / Ctrl+W / Ctrl+Tab / Ctrl+L", "hidden tab frozen or discarded",
        "second start opens a tab in the running window",
        "control: engine would store the third-party cookie"])


def test_private_window_leaves_nothing():
    results, out = run_check("private")
    print("\n".join(f"{'PASS' if v['ok'] else 'FAIL'} {k}: {v['detail'][:200]}" for k, v in results.items()))
    assert_all(results, out, ["private: page loads", "private: off-the-record profile",
                              "private: windows don't share cookies", "private: no files written"])
