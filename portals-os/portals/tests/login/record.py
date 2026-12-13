#!/usr/bin/python3
"""Appends its arguments to a file (stands in for systemctl / agetty)."""
import sys
import time
with open(sys.argv[1], "a", encoding="utf-8") as f:
    f.write(" ".join(sys.argv[2:]) + "\n")
if "--stay" in sys.argv:
    time.sleep(30)
