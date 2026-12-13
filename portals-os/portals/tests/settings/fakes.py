"""Fake command runner for the Settings page tests.

FakeRunner answers commands from a table of argv prefixes (the longest
matching prefix wins); an answer is a string (stdout, rc 0), a (rc, out[, err])
tuple, a Result, or a callable(argv, input) returning one of those. Every
command is recorded in .calls (with its stdin in .inputs).

KConfig is simulated: kwriteconfig6 stores into .kconfig, kreadconfig6 reads
from it (or returns the --default)."""
import json
import os
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))

from portals.settings_pages import backend  # noqa: E402


def _kc_parse(argv):
    file = argv[argv.index("--file") + 1]
    groups, key, i = [], None, 1
    rest = []
    while i < len(argv):
        a = argv[i]
        if a == "--file":
            i += 2
            continue
        if a == "--group":
            groups.append(argv[i + 1])
            i += 2
            continue
        if a == "--key":
            key = argv[i + 1]
            i += 2
            continue
        if a == "--default":
            rest.append(("default", argv[i + 1]))
            i += 2
            continue
        if a == "--type":
            i += 2
            continue
        if a == "--notify":
            i += 1
            continue
        rest.append(("value", a))
        i += 1
    return (file, tuple(groups), key), dict(rest)


class FakeRunner:
    def __init__(self, have=(), answers=None, kconfig=None):
        self.have = set(have)
        self.answers = dict(answers or {})
        self.kconfig = dict(kconfig or {})
        self.calls, self.inputs, self.conversations = [], [], []
        self.converse_answer = backend.Result(0, "passwd: password updated successfully\n")
        self.lock = threading.Lock()
        self.delay = 0.0

    # -- runner interface
    def which(self, name):
        return f"/fake/bin/{name}" if name in self.have else None

    def run(self, argv, input=None, timeout=30):
        argv = [str(a) for a in argv]
        if argv[0] not in self.have:
            raise backend.Missing(argv[0])
        with self.lock:
            self.calls.append(argv)
            self.inputs.append(input)
        if self.delay:
            time.sleep(self.delay)
        if argv[0] == "kwriteconfig6":
            k, rest = _kc_parse(argv)
            self.kconfig[k] = rest.get("value", "")
            return backend.Result(0, "")
        if argv[0] == "kreadconfig6":
            k, rest = _kc_parse(argv)
            return backend.Result(0, str(self.kconfig.get(k, rest.get("default", ""))) + "\n")
        best = None
        for prefix in self.answers:
            p = tuple(prefix) if isinstance(prefix, (tuple, list)) else tuple(prefix.split())
            if tuple(argv[:len(p)]) == p and (best is None or len(p) > len(best[0])):
                best = (p, self.answers[prefix])
        if best is None:
            return backend.Result(0, "")
        ans = best[1]
        if callable(ans):
            ans = ans(argv, input)
        return self._result(ans)

    def converse(self, argv, answers, timeout=60):
        if argv[0] not in self.have:
            raise backend.Missing(argv[0])
        with self.lock:
            self.calls.append(list(argv))
            self.inputs.append(None)
            self.conversations.append((list(argv), list(answers)))
        ans = self.converse_answer
        return self._result(ans(argv, answers) if callable(ans) else ans)

    @staticmethod
    def _result(ans):
        if isinstance(ans, backend.Result):
            return ans
        if ans is None:
            return backend.Result(0, "")
        if isinstance(ans, tuple):
            return backend.Result(*ans)
        return backend.Result(0, ans)

    # -- helpers for assertions
    def find(self, *prefix):
        with self.lock:
            return [c for c in self.calls if tuple(c[:len(prefix)]) == prefix]

    def has(self, *argv):
        return list(argv) in self.calls

    def all_args(self):
        with self.lock:
            return " ".join(" ".join(c) for c in self.calls)


def busctl_json(sig, data):
    return json.dumps({"type": sig, "data": data}) + "\n"
