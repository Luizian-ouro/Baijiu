#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Test drivers that bind to network adapters, with tests/win/protocol.c, or filter their frames, with netfilter.c,
and the configuration that says which ones there are, with netconfig.c.  Drivers of adapters are tested with
miniport.c, and those that are both with netmux.c.

    tests/net/protocol.py lsw protocol64.exe|netfilter64.exe|netconfig64.exe [driver bits [test]]

This makes a network with two ends that is separate from the one of the system, and runs the program
at one end, and once more after a restart of Windows if it wants that.  The program says what should happen at the
other one through a connection to port 99:

    addresses                       the hardware addresses of both ends
    send TYPE TO SIZE TAG [VLAN]    send a frame
    received TYPE                   the frames that have arrived since the last time
    link up|down                    what happens when a cable is pulled
    add|remove NAME                 another adapter
    echo ADDRESS INTERFACE          an address that answers on UDP port 7
"""
import fcntl
import os
import socket
import struct
import subprocess
import sys
import threading
import time

import callout
import capture

RUN_AGAIN = 126  # an exit code

FAR_SOCKET = None
frames = []
arrived = threading.Condition()
echoes = set()


def hardware_address(name):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        return fcntl.ioctl(s, 0x8927, struct.pack("256s", name.encode()))[18:24]  # SIOCGIFHWADDR


def open_far():
    s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))
    s.bind(("far", 0))
    s.setsockopt(263, 8, 1)  # PACKET_AUXDATA, which has the VLAN
    return s


def receive_far():
    while True:
        try:
            data, control, _, sender = FAR_SOCKET.recvmsg(70000, 100)
        except OSError:  # the link went down
            continue
        if sender[2] == 4:  # sent from here
            continue
        for _, kind, aux in control:
            status, *_, tag, tag_type = struct.unpack("=IIIHHHH", aux[:20])
            if kind == 8 and status & 0x10:
                data = data[:12] + struct.pack("!HH", tag_type or 0x8100, tag) + data[12:]
        with arrived:
            frames.append(data)
            del frames[:-2000]
            arrived.notify_all()


def pattern(size, tag):
    return bytes([tag]) + bytes((i * 3 + tag) & 0xff for i in range(1, size))


def handle(run, there, line):
    command, *args = line.split()
    if command == "addresses":
        return "%s %s" % (hardware_address(capture.NEAR).hex(), run(lambda: hardware_address("far")).hex())
    if command == "send":
        kind, to, size, tag = int(args[0], 16), bytes.fromhex(args[1]), int(args[2]), int(args[3])
        header = to + FAR_SOCKET.getsockname()[4]
        if len(args) > 4:
            header += struct.pack("!HH", 0x8100, int(args[4]))
        FAR_SOCKET.send(header + struct.pack("!H", kind) + pattern(size - 14, tag))
        return "ok"
    if command == "received":
        kind = bytes.fromhex(args[0])
        time.sleep(0.2)
        with arrived:
            ret = [f.hex() for f in frames if f[12:14] == kind]
            frames.clear()
        return "%d %s" % (len(ret), " ".join(ret))
    if command == "link":
        run(lambda: capture.link_up("far", args[0] == "up"))
        return "ok"
    if command == "add":
        capture.make_veth(there, args[0], args[0] + "x")
        run(lambda: capture.link_up(args[0] + "x"))
        capture.link_up(args[0])
        if len(args) > 1:
            capture.netlink(16, 0, struct.pack("=BxHiII", 0, 0, socket.if_nametoindex(args[0]), 0, 0),
                            [(20, args[1].encode() + b"\0")])  # IFLA_IFALIAS
        return "%d" % socket.if_nametoindex(args[0])
    if command == "echo":
        run(lambda: capture.add_address(args[1], args[0], 24))
        if args[0] not in echoes:  # the sockets survive the interface
            callout.echo(run, args[0])
            echoes.add(args[0])
        return "ok"
    if command == "remove":
        capture.netlink(17, 0, struct.pack("=BxHiII", 0, 0, socket.if_nametoindex(args[0]), 0, 0), [])
        return "ok"
    return "unknown"


def serve(run, there):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", 99))
    s.listen(5)

    def connections():
        while True:
            c = s.accept()[0]
            for line in c.makefile("r"):
                try:
                    reply = handle(run, there, line)
                except Exception as e:
                    reply = "error %s" % e
                    print("protocol.py: %s: %s" % (line.strip(), e), flush=True)
                c.sendall(reply.encode() + b"\n")
            c.close()

    threading.Thread(target=connections, daemon=True).start()


def main():
    global FAR_SOCKET

    lsw, program = sys.argv[1:3]
    bits = sys.argv[3:4] or ["32" if "32" in os.path.basename(program) else "64"]
    run = capture.setup()
    there = run(lambda: os.open("/proc/thread-self/ns/net", os.O_RDONLY))
    FAR_SOCKET = run(open_far)
    threading.Thread(target=receive_far, daemon=True).start()
    callout.echo(run, capture.PAIRS[0][1])
    serve(run, there)
    # Wine's server and services have to be in this network too
    subprocess.run([lsw, "kill"], stderr=subprocess.DEVNULL)
    command = [lsw, program] + bits + list(capture.PAIRS[0])
    status = subprocess.run(command + sys.argv[4:5]).returncode
    subprocess.run([lsw, "kill"], stderr=subprocess.DEVNULL)
    if status == RUN_AGAIN:
        status = subprocess.run(command + ["again"]).returncode
        subprocess.run([lsw, "kill"], stderr=subprocess.DEVNULL)
    sys.exit(status)


if __name__ == "__main__":
    main()
