#!/usr/bin/python3
"""Fake desktop session for the end-to-end tests: records its environment
and arguments, stays a moment (like a short session), then "signs out"."""
import json
import os
import sys
import time

out = sys.argv[1]
with open(out, "a", encoding="utf-8") as f:
    f.write(json.dumps({"argv": sys.argv, "env": dict(os.environ), "uid": os.getuid(),
                        "cwd": os.getcwd(), "sid": os.getsid(0) == os.getpid()}) + "\n")
time.sleep(float(os.environ.get("FAKE_SESSION_SECONDS", "0.5")))
