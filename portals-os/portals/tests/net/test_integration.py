#!/usr/bin/python3
"""Integration test: the real portals-netd against a DHCP server over a veth
pair, in throw-away network namespaces (nothing on the host is touched).

Needs `unshare -n` (root) or `unshare -rn` (unprivileged user namespaces);
skipped when neither is allowed. CI runs it with sudo:

    sudo python3 portals/tests/net/test_integration.py
"""
import json
import os
import shutil
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "netns_dhcp.py")


def unshare_argv():
    if not shutil.which("unshare"):
        return None
    for argv in (["unshare", "-n"], ["unshare", "-rn"]):
        try:
            if subprocess.run(argv + ["true"], capture_output=True, timeout=10).returncode == 0:
                return argv
        except (OSError, subprocess.TimeoutExpired):
            pass
    return None


class NetnsDhcpTest(unittest.TestCase):
    def test_dhcp_in_network_namespace(self):
        argv = unshare_argv()
        if argv is None:
            self.skipTest("network namespaces are not allowed here")
        r = subprocess.run(argv + [sys.executable, SCRIPT], capture_output=True, text=True,
                           timeout=180)
        sys.stderr.write(r.stderr)
        lines = [ln for ln in r.stdout.splitlines() if ln.startswith("{")]
        self.assertTrue(lines, r.stdout + r.stderr)
        res = json.loads(lines[-1])
        failed = {k: v for k, v in res["checks"].items() if not v["ok"]}
        self.assertEqual(failed, {}, "\n".join(res.get("daemon_log", [])))
        self.assertEqual(r.returncode, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
