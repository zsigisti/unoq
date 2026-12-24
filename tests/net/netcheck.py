#!/usr/bin/env python3
"""Verdict on tests/net/qemu-net-test.sh: PASS/FAIL lines, exit status 1 if
anything is missing.  usage: netcheck.py <workdir>"""
import os
import re
import sys

work = sys.argv[1]
guest = open(os.path.join(work, "guest.log"), errors="replace").read()
host = open(os.path.join(work, "host.log"), errors="replace").read()
sums = dict(re.findall(r"SHA256 \(/tmp/(\w+)\) = ([0-9a-f]{64})", guest))
sent = re.search(r"^host: \d+ MiB file sha256 ([0-9a-f]{64})", host, re.M)
received = re.findall(r"^host: tcp from guest: .* sha256 ([0-9a-f]{64})", host,
                      re.M)
checks = [
    ("guest finished", re.search(r"^NETTEST-DONE", guest, re.M)),
    ("ping", len(re.findall(r"3 packets transmitted, 3 packets received",
                            guest)) >= 2),
    ("udp to the guest", re.search(r"^guest got udp: \S", guest, re.M)),
    ("big file, guest to host", sums.get("big") in received),
    ("big file, host to guest", sent and sums.get("in") == sent[1]),
    ("no panic", not re.search(r"panic|KASSERT", guest)),
]
for name, good in checks:
    print("PASS" if good else "FAIL", name)
sys.exit(0 if all(good for _, good in checks) else 1)
