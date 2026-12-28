#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Check what the audio driver Scream sends over the network.

scream.py <Hz> <seconds> <program that plays this tone> [argument...]

The driver has to be set to send to 127.0.0.1.  Its packets have five bytes for
the format, and 1152 bytes of sound.
"""
import math
import socket
import subprocess
import sys

hz, seconds, command = float(sys.argv[1]), float(sys.argv[2]), sys.argv[3:]
sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.bind(("127.0.0.1", 4010))
sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
sock.settimeout(0.5)

player = subprocess.Popen(command, stdin=subprocess.DEVNULL)
formats, data = set(), bytearray()
while True:
    ended = player.poll() is not None
    try:
        packet = sock.recv(4096)
    except socket.timeout:
        if ended:
            break
        continue
    formats.add(packet[:3])
    data += packet[5:]

failures = 0


def check(what, right):
    global failures
    print("ok  " if right else "FAIL", what)
    failures += not right


check("the program ended with %d" % player.returncode, player.returncode == 0)
check("%d bytes of sound" % len(data), len(data) > 0)
check("format " + ", ".join(f.hex() for f in formats), formats == {bytes((1, 16, 2))})
left = [int.from_bytes(data[i:i + 2], "little", signed=True) / 32768 for i in range(0, len(data) & ~3, 4)]
right = [int.from_bytes(data[i:i + 2], "little", signed=True) / 32768 for i in range(2, len(data) & ~3, 4)]
check("both channels are the same", left == right)

# Each period must fit to the tone.  A machine that is too slow can leave out something between them.
length = round(48000 / hz * 4)
good = bad = 0
levels = []
for start in range(0, len(left) - length, length):
    part = left[start:start + length]
    if max(map(abs, part)) < 0.01:
        continue
    w = 2 * math.pi * hz / 48000
    s = 2 / length * sum(v * math.sin(w * i) for i, v in enumerate(part))
    c = 2 / length * sum(v * math.cos(w * i) for i, v in enumerate(part))
    rest = max(abs(v - s * math.sin(w * i) - c * math.cos(w * i)) for i, v in enumerate(part))
    if rest < 0.01:
        good += 1
        levels.append(math.hypot(s, c))
    else:
        bad += 1
played = good * length / 48000
check("%.2f s of the tone, %d parts of something else" % (played, bad), played > 0.7 * seconds)
check("level %.3f" % (sum(levels) / max(len(levels), 1)), levels and all(abs(v - 0.5) < 0.01 for v in levels))
print("scream: %d failures" % failures)
sys.exit(failures != 0)
