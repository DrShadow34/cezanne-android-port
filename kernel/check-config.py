#!/usr/bin/env python3
"""Report fragment options that did not survive olddefconfig.
usage: check-config.py <fragment> <resolved .config>"""
import re
import sys


def parse(path):
    vals = {}
    for line in open(path):
        line = line.strip()
        m = re.match(r"# (CONFIG_\w+) is not set", line)
        if m:
            vals[m.group(1)] = "n"
        elif line.startswith("CONFIG_"):
            k, v = line.split("=", 1)
            vals[k] = v
    return vals


want, have = parse(sys.argv[1]), parse(sys.argv[2])
bad = 0
for k, v in want.items():
    h = have.get(k, "n")
    if h != v:
        print(f"{k}: want {v}, got {h}")
        bad += 1
print(f"{len(want) - bad}/{len(want)} options as requested")
sys.exit(1 if bad else 0)
