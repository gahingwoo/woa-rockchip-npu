#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Every New-SelfSignedCertificate in the workflows and scripts must carry -NotBefore.

A board without a clock battery starts at the firmware build date. A
certificate that begins at the driver build time is then "not yet valid"
and Windows refuses the driver. A fixed early -NotBefore avoids that.
"""
import glob
import os
import sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")
paths = glob.glob(os.path.join(root, ".github", "workflows", "*.yml"))
# Scripts that sign on their own.
for d in ("tools", "scripts", "drivers", "win"):
    paths += glob.glob(os.path.join(root, d, "**", "*.ps1"), recursive=True)
bad = 0
seen = 0
for path in sorted(paths):
    with open(path, encoding="utf-8", errors="replace") as f:
        lines = f.read().split("\n")
    i = 0
    while i < len(lines):
        if "New-SelfSignedCertificate" in lines[i]:
            start = i
            stmt = lines[i]
            # A PowerShell statement goes on while the line ends in a backtick.
            while stmt.rstrip().endswith("`") and i + 1 < len(lines):
                i += 1
                stmt += " " + lines[i]
            seen += 1
            if "-NotBefore" not in stmt:
                bad += 1
                print("%s:%d: New-SelfSignedCertificate without -NotBefore"
                      % (path, start + 1))
        i += 1
if seen == 0:
    print("no New-SelfSignedCertificate found under %s" % root)
    sys.exit(1)
if bad:
    sys.exit(1)
print("ok: %d certificates, all with -NotBefore" % seen)
