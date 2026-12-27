#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Test drivers that look at packets, with tests/win/callout.c.

    tests/net/callout.py lsw callout64.exe [driver bits]

This makes a network with two ends that is separate from the one of the system, runs the program at
one end, and sends back what arrives at the other one.
"""
import os
import socket
import subprocess
import sys
import threading
import time

import capture


def echo(run, address):
    s = run(lambda: capture.bound(address, 7))
    s.settimeout(None)

    def serve():
        while True:
            data, peer = s.recvfrom(70000)
            s.sendto(data.upper(), peer)

    threading.Thread(target=serve, daemon=True).start()


def main():
    lsw, program = sys.argv[1:3]
    bits = sys.argv[3:4] or ["32" if "32" in os.path.basename(program) else "64"]
    run = capture.setup()
    addresses = []
    for near, far in capture.PAIRS:
        echo(run, far)
        addresses += [near, far]
    time.sleep(2)  # for IPv6 addresses to be usable
    # Wine's server and services have to be in this network too
    subprocess.run([lsw, "kill"], stderr=subprocess.DEVNULL)
    status = subprocess.run([lsw, program] + bits + addresses).returncode
    subprocess.run([lsw, "kill"], stderr=subprocess.DEVNULL)
    sys.exit(status)


if __name__ == "__main__":
    main()
