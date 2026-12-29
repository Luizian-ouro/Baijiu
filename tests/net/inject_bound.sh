#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# A driver names interfaces by number when it injects a packet.  Only the ones that belong to LSW
# are its business: anything else must be refused before a raw socket or a TUN is touched.
#
# usage: inject_bound.sh [path of lsw-net]
set -e
top=$(cd "$(dirname "$0")/../.." && pwd)
helper=$(readlink -f "${1:-$top/build/tools/lsw-net}")
[ -x "$helper" ] || { echo "no $helper, run make tools"; exit 2; }
# a network namespace of our own, so that neither the rules nor the counters are the machine's
[ -n "$LSW_NETNS" ] || exec env LSW_NETNS=1 unshare -Urn "$0" "$helper"

log=$(mktemp)
[ -n "$LSW_NETNS_KEEP_LOG" ] || trap 'rm -f "$log"' EXIT

python3 - "$helper" "$log" <<'PY'
import os, socket, struct, subprocess, sys, time

helper, log = sys.argv[1:3]
IN, FORWARD, OUT = range(3)
PACKET, CONFIGURED, CONFIGURE, VERDICT, INJECT = range(5)
HEADER = struct.Struct("=6I")
failures = checks = 0


def check(cond, text):
    global failures, checks

    checks += 1
    if not cond:
        failures += 1
        print("FAILED:", text, flush=True)


def counters(name):
    """the bytes that an interface has received and sent"""
    out = subprocess.run(["ip", "-s", "link", "show", name], capture_output=True, text=True, check=True).stdout
    numbers = []
    for line in out.splitlines():
        line = line.strip()
        if line.startswith(("RX:", "TX:")):
            numbers.append(line.split()[-5:])  # bytes packets errors dropped missed
    return numbers


def udp(src, dst, sport, dport, payload):
    size = len(payload) + 8
    head = struct.pack("!HHHH", sport, dport, size, 0)
    pseudo = socket.inet_aton(src) + socket.inet_aton(dst) + struct.pack("!BBH", 0, 17, size)
    header = struct.pack("!BBHHHBBH", 0x45, 0, size + 20, 0, 0, 64, 17, 0) + socket.inet_aton(src) + socket.inet_aton(dst)
    header = header[:10] + struct.pack("!H", checksum(header)) + header[12:]
    body = head[:6] + struct.pack("!H", checksum(pseudo + head + payload) or 0xffff) + payload
    return header + body


def checksum(data):
    if len(data) & 1:
        data += b"\0"
    total = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while total >> 16:
        total = (total & 0xffff) + (total >> 16)
    return ~total & 0xffff


class Helper:
    def __init__(self, path, log):
        self.sock, other = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        os.set_inheritable(other.fileno(), True)
        fd = other.fileno()
        self.err = open(log, "w")
        self.process = subprocess.Popen([path, "capture", "2"], stderr=self.err, close_fds=False,
                                        preexec_fn=lambda: os.dup2(fd, 3))
        other.close()

    def send(self, data):
        self.sock.send(data)

    def configure(self, layers):
        self.send(HEADER.pack(CONFIGURE, layers, 0, 0, 0, 0))
        self.sock.settimeout(10)
        try:
            while True:
                message = self.sock.recv(70000)
                if not message:
                    return -1
                if HEADER.unpack_from(message)[0] == CONFIGURED:
                    return struct.unpack_from("=i", message, 4)[0]
        except OSError:  # the helper is gone; its exit status says why
            return self.process.wait(10)

    def inject(self, hook, data, in_index=0, out_index=0):
        self.send(HEADER.pack(INJECT, 0, hook, 0, in_index, out_index) + data)

    def close(self):
        self.sock.close()
        self.process.wait(10)
        self.err.close()


loopback = socket.if_nametoindex("lo")
helper = Helper(helper, log)
configured = helper.configure(1 << (IN * 2))
if configured:
    helper.close()
    print("inject_bound: lsw-net can't capture here (is nfnetlink_queue loaded?): %s" %
          os.strerror(configured), flush=True)
    sys.exit(2)
before = counters("lo")

# what a driver sends for the loopback interface: it is not one of ours
helper.inject(IN, udp("127.0.0.1", "127.0.0.1", 1234, 5678, b"bound"), loopback)
helper.inject(OUT, udp("127.0.0.1", "127.0.0.1", 1234, 5678, b"bound"), 0, loopback)
time.sleep(0.5)

with open(log) as f:
    lines = f.read().splitlines()
check(lines.count("lsw-net: refusing to inject into lo") == 2, "the refusal is reported: %s" % lines)
check(counters("lo") == before, "the counters of lo did not move: %s %s" % (before, counters("lo")))

# an interface that doesn't exist any more is refused as well, by its number
missing = 0x4c5357
helper.inject(IN, udp("127.0.0.1", "127.0.0.1", 1234, 5678, b"gone"), missing)
time.sleep(0.3)
with open(log) as f:
    lines = f.read().splitlines()
check(lines.count("lsw-net: refusing to inject into %d" % missing) == 1, "a number without a name: %s" % lines)

helper.close()
with open(log) as f:
    if failures:
        print(f.read(), end="", flush=True)
print("inject_bound: %d checks, %d failures" % (checks, failures), flush=True)
sys.exit(1 if failures else 0)
PY
