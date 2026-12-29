#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Test of "lsw-net capture": what the callouts of a driver would do with packets.

Runs in network namespaces of its own, so it neither sees nor touches the traffic of the machine,
but making those takes root (or a user namespace: unshare -Urn).

usage: capture.py [path of lsw-net]
"""
import ctypes, os, socket, struct, subprocess, sys, threading, time

IN, FORWARD, OUT = range(3)
PACKET, CONFIGURED, CONFIGURE, VERDICT, INJECT = range(5)
LOOPBACK = 0x40
ACCEPT, DROP, HOLD = range(3)
HEADER = struct.Struct("=6I")
libc = ctypes.CDLL(None, use_errno=True)
PAIRS = [("10.213.0.1", "10.213.0.2")]
if os.path.exists("/proc/sys/net/ipv6"):
    PAIRS.append(("fd00:213::1", "fd00:213::2"))
failures = checks = 0


def check(cond, text):
    global failures, checks
    checks += 1
    if not cond:
        failures += 1
        print("FAILED:", text)


def unshare():
    if libc.unshare(0x40000000):  # CLONE_NEWNET
        raise OSError(ctypes.get_errno(), "unshare")


def attr(t, v):
    """a netlink attribute, with others in it if the value is a list"""
    if isinstance(v, list):
        v = b"".join(attr(*x) for x in v)
    return struct.pack("=HH", len(v) + 4, t) + v + bytes(-len(v) % 4)


def attrs(data):
    ret = {}
    while len(data) >= 4:
        size, t = struct.unpack_from("=HH", data)
        ret[t & 0x3fff] = data[4:size]
        data = data[(size + 3) & ~3:]
    return ret


def netlink(kind, flags, body, attributes):
    """a request to rtnetlink"""
    data = body + b"".join(attr(*a) for a in attributes)
    s = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, 0)
    s.send(struct.pack("=IHHII", len(data) + 16, kind, 5 | flags, 1, 0) + data)
    reply = s.recv(8192)
    s.close()
    error = -struct.unpack_from("=i", reply, 16)[0]
    if error:
        raise OSError(error, os.strerror(error))


def link_up(name, up=True):
    netlink(16, 0, struct.pack("=BxHiII", 0, 0, socket.if_nametoindex(name), int(up), 1), [])


def add_address(name, address, prefix):
    family = socket.AF_INET6 if ":" in address else socket.AF_INET
    data = socket.inet_pton(family, address)
    netlink(20, 0x600, struct.pack("=BBBBi", family, prefix, 2, 0, socket.if_nametoindex(name)), [(1, data), (2, data)])


def setup():
    """Two network namespaces with a cable between them.  Returns a function that runs another one there."""
    unshare()
    here = os.open("/proc/self/ns/net", os.O_RDONLY)
    unshare()
    there = os.open("/proc/self/ns/net", os.O_RDONLY)
    libc.setns(here, 0)
    make_veth(there)

    def run(func):
        result = []

        def thread():
            libc.setns(there, 0)
            result.append(func())

        t = threading.Thread(target=thread)
        t.start()
        t.join()
        return result[0]

    def far():
        link_up("lo")
        link_up("far")
        for _, address in PAIRS:
            add_address("far", address, 64 if ":" in address else 24)

    run(far)
    link_up("lo")
    link_up("near")
    for address, _ in PAIRS:
        add_address("near", address, 64 if ":" in address else 24)
    return run


def make_veth(there, near="near", far="far"):
    peer = bytes(16) + attr(3, far.encode() + b"\0") + attr(28, struct.pack("=I", there))  # IFLA_NET_NS_FD
    info = attr(1, b"veth\0") + attr(2, attr(1, peer))
    netlink(16, 0x600, bytes(16), [(3, near.encode() + b"\0"), (18, info)])


class Packet:
    def __init__(self, message):
        self.type, self.id, self.hook, _, self.in_index, self.out_index = HEADER.unpack_from(message)
        self.data = data = message[HEADER.size:]
        self.time = time.time()
        if not data:
            return
        if data[0] >> 4 == 6:
            self.version, self.proto, self.pos, self.src, self.dst = 6, data[6], 40, data[8:24], data[24:40]
        else:
            self.version, self.proto, self.pos, self.src, self.dst = 4, data[9], (data[0] & 15) * 4, data[12:16], data[16:20]
        self.sport, self.dport = struct.unpack_from("!HH", data, self.pos) if self.proto in (6, 17) else (0, 0)
        self.payload = data[self.pos + (8 if self.proto == 17 else (data[self.pos + 12] >> 4) * 4 if self.proto == 6 else 0):]


def checksum(data):
    if len(data) & 1:
        data += b"\0"
    total = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while total >> 16:
        total = (total & 0xffff) + (total >> 16)
    return ~total & 0xffff


def udp(src, dst, sport, dport, payload, ident=0, flags=0):
    family = socket.AF_INET6 if ":" in src else socket.AF_INET
    src, dst = socket.inet_pton(family, src), socket.inet_pton(family, dst)
    size = len(payload) + 8
    head = struct.pack("!HHHH", sport, dport, size, 0)
    if family == socket.AF_INET6:
        pseudo = src + dst + struct.pack("!II", size, 17)
        header = struct.pack("!IHBB", 6 << 28, size, 17, 64) + src + dst
    else:
        pseudo = src + dst + struct.pack("!HH", 17, size)
        header = struct.pack("!BBHHHBBH", 0x45, 0, size + 20, ident, flags, 64, 17, 0) + src + dst
        header = header[:10] + struct.pack("!H", checksum(header)) + header[12:]
    return header + head[:6] + struct.pack("!H", checksum(pseudo + head + payload) or 0xffff) + payload


class Capture:
    """The other side of lsw-net: answers with what the function returns for a packet."""

    def __init__(self, helper, layers, func):
        self.sock, other = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        os.set_inheritable(other.fileno(), True)
        fd = other.fileno()
        ret = subprocess.run([helper, "capture", "2"], close_fds=False, preexec_fn=lambda: os.dup2(fd, 3)).returncode
        other.close()
        if ret:
            raise OSError(ret, os.strerror(ret))
        self.func, self.packets, self.configured = func, [], threading.Event()
        self.error, self.closed = -1, False
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()
        self.configure(layers)

    def configure(self, layers):
        self.configured.clear()
        self.sock.send(HEADER.pack(CONFIGURE, layers, 0, 0, 0, 0))
        check(self.configured.wait(5) and not self.error, "configuration: %s" % os.strerror(self.error))

    def send(self, data):
        try:
            self.sock.send(data)
        except OSError:
            check(self.closed, "lsw-net is gone")

    def inject(self, hook, data, interface=0):
        self.send(HEADER.pack(INJECT, 0, hook, 0, interface, 0) + data)

    def verdict(self, packet, verdict):
        self.send(HEADER.pack(VERDICT, packet.id, 0, verdict, 0, 0))

    def run(self):
        while True:
            try:
                message = self.sock.recv(70000)
            except OSError:
                return
            if not message:
                return
            packet = Packet(message)
            if packet.type == CONFIGURED:
                self.error = packet.id
                self.configured.set()
                continue
            self.packets.append(packet)
            verdict = self.func(self, packet)
            if verdict is not None:
                self.verdict(packet, verdict)

    def find(self, **values):
        return [p for p in self.packets if all(getattr(p, k) == v for k, v in values.items())]

    def close(self):
        self.closed = True
        self.sock.shutdown(socket.SHUT_RDWR)
        self.sock.close()
        time.sleep(0.1)


def bound(address, port=0, kind=socket.SOCK_DGRAM):
    s = socket.socket(socket.AF_INET6 if ":" in address else socket.AF_INET, kind)
    s.settimeout(3)
    s.bind((address, port))
    return s


def receive(s, timeout=0.5):
    s.settimeout(timeout)
    try:
        return s.recvfrom(70000)
    except socket.timeout:
        return None, None


def test_accept(helper, run):
    """everything is seen once in each direction, and goes on"""
    near = socket.if_nametoindex("near")
    capture = Capture(helper, 0x3f, lambda c, p: ACCEPT)
    for here, there in PAIRS:
        capture.packets.clear()
        a, b = bound(here), run(lambda: bound(there))
        a.sendto(b"hello", b.getsockname()[:2])
        check(receive(b)[0] == b"hello", "sent to %s" % there)
        b.sendto(b"world", a.getsockname()[:2])
        check(receive(a)[0] == b"world", "received from %s" % there)
        out, inn = capture.find(hook=OUT, proto=17), capture.find(hook=IN, proto=17)
        check(len(out) == 1 and out[0].payload == b"hello" and out[0].out_index == near, "outbound %s" % len(out))
        check(len(inn) == 1 and inn[0].payload == b"world" and inn[0].in_index == near, "inbound %s" % len(inn))

        # loopback is only seen when it is sent
        capture.packets.clear()
        c = bound(here)
        a.sendto(b"loop", c.getsockname()[:2])
        check(receive(c)[0] == b"loop", "loopback")
        check(len(capture.find(proto=17)) == 1 and capture.find(proto=17)[0].out_index == 1, "loopback seen once")

        # a big packet comes in one piece
        capture.packets.clear()
        a.sendto(b"x" * 9000, b.getsockname()[:2])
        check(receive(b)[0] == b"x" * 9000, "big packet")
        check([len(p.payload) for p in capture.find(proto=17)] == [9000], "big packet seen")

    # only what is asked for
    capture.configure(1 << (IN * 2))
    capture.packets.clear()
    a, b = bound("10.213.0.1"), run(lambda: bound("10.213.0.2"))
    a.sendto(b"1", b.getsockname())
    check(receive(b)[0] == b"1", "not captured")
    b.sendto(b"2", a.getsockname())
    check(receive(a)[0] == b"2", "captured")
    check([(p.hook, p.version) for p in capture.packets if p.proto == 17] == [(IN, 4)], "only one direction")
    capture.close()


def test_loopback(helper, run):
    """both sides of packets that don't leave the machine, if that is asked for"""
    capture = Capture(helper, 0x3f | LOOPBACK, lambda c, p: ACCEPT)
    for address in ["127.0.0.1"] + ["::1"] * (len(PAIRS) - 1):
        capture.packets.clear()
        capture.func = lambda c, p: ACCEPT
        a, b = bound(address), bound(address)
        a.sendto(b"hello", b.getsockname()[:2])
        check(receive(b)[0] == b"hello", "over %s" % address)
        seen = [(p.hook, p.in_index, p.out_index) for p in capture.find(proto=17)]
        check(seen == [(OUT, 0, 1), (IN, 1, 0)], "%s" % seen)
        for hook in OUT, IN:
            capture.func = lambda c, p: DROP if p.hook == hook and p.proto == 17 else ACCEPT
            a.sendto(b"dropped", b.getsockname()[:2])
            check(receive(b)[0] is None, "dropped at %d" % hook)

        # one that comes from the driver isn't seen again
        capture.func = lambda c, p: ACCEPT
        capture.packets.clear()
        port, to = a.getsockname()[1], b.getsockname()[1]
        capture.inject(IN, udp(address, address, port, to, b"injected"), 1)
        check(receive(b)[0] == b"injected", "injected")
        check(receive(b, 0.2)[0] is None, "injected twice")
        check(not capture.find(proto=17), "seen %d times" % len(capture.find(proto=17)))

        # in place of another one
        def change(c, p):
            if p.hook != IN or p.proto != 17:
                return ACCEPT
            c.inject(IN, udp(address, address, p.sport, p.dport, p.payload.upper()), 1)
            return DROP

        capture.func = change
        a.sendto(b"changed", b.getsockname()[:2])
        check(receive(b)[0] == b"CHANGED", "changed")
        check(receive(b, 0.2)[0] is None, "changed twice")
    capture.close()


def tcp_transfer(run, size, address="10.213.0.2"):
    server = run(lambda: bound(address, 0, socket.SOCK_STREAM))
    server.listen(1)
    data = os.urandom(65536) * (size >> 16)
    received = []

    def serve():
        s, _ = server.accept()
        s.settimeout(20)
        total = bytearray()
        try:
            while len(total) < len(data):
                part = s.recv(1 << 20)
                if not part:
                    break
                total += part
            s.sendall(b"done")
        except OSError as e:
            print("server:", e)
        s.close()
        received.append(total)

    thread = threading.Thread(target=serve)
    thread.start()
    start = time.time()
    client = socket.socket(server.family, socket.SOCK_STREAM)
    client.settimeout(20)
    client.connect(server.getsockname()[:2])
    client.sendall(data)
    answer = client.recv(10)
    client.close()
    thread.join()
    return received[0] == data and answer == b"done", time.time() - start


def test_tcp(helper, run):
    """the content of a connection survives, whether the packets go on or are sent again"""
    capture = Capture(helper, 0x3f, lambda c, p: ACCEPT)
    for _, address in PAIRS:
        ok, seconds = tcp_transfer(run, 8 << 20, address)
        check(ok, "TCP through the queue")
        print("  accept: %.0f MB/s, %d packets" % (8 / seconds, len(capture.packets)))
    capture.close()

    def resend(capture, packet):
        capture.verdict(packet, HOLD)
        capture.inject(packet.hook, packet.data)

    capture = Capture(helper, 0x3f, resend)
    for _, address in PAIRS:
        ok, seconds = tcp_transfer(run, 8 << 20, address)
        check(ok, "TCP with held packets")
        print("  hold and inject: %.0f MB/s" % (8 / seconds))
    capture.close()

    def replace(capture, packet):
        capture.verdict(packet, DROP)
        capture.inject(packet.hook, packet.data)

    capture = Capture(helper, 0x3f, replace)
    for _, address in PAIRS:
        ok, seconds = tcp_transfer(run, 1 << 20, address)
        check(ok, "TCP with new packets")
        print("  drop and inject: %.1f MB/s" % (1 / seconds))
    check(any(name.startswith("lswcap") for _, name in socket.if_nameindex()), "no interface for new packets")
    capture.close()
    check(not any(name.startswith("lswcap") for _, name in socket.if_nameindex()), "the interface is still there")


def test_drop(helper, run):
    a, b = bound("10.213.0.1"), run(lambda: bound("10.213.0.2"))

    def filter(capture, packet):
        return DROP if packet.payload == b"drop" else HOLD if packet.payload == b"hold" else ACCEPT

    capture = Capture(helper, 0x3f, filter)
    for s, t in ((a, b), (b, a)):
        for text in (b"drop", b"hold", b"pass"):
            s.sendto(text, t.getsockname())
        check(receive(t)[0] == b"pass", "only this is let through")
        check(receive(t, 0.3)[0] is None, "nothing else comes later")
    capture.close()
    # and everything is as before
    a.sendto(b"drop", b.getsockname())
    check(receive(b)[0] == b"drop", "after the end")


def test_change(helper, run):
    """content and addresses change"""
    for here, there in PAIRS:
        a, b, c = bound(here), run(lambda: bound(there)), run(lambda: bound(there))
        ap, bp, cp = (s.getsockname()[1] for s in (a, b, c))

        def rewrite(capture, packet):
            if packet.proto != 17:
                return ACCEPT
            capture.verdict(packet, HOLD)
            if packet.hook == OUT:
                capture.inject(OUT, udp(here, there, ap, cp, b"changed: " + packet.payload))
            else:
                capture.inject(IN, udp(there, here, bp, ap, packet.payload.upper()))

        capture = Capture(helper, 0x3f, rewrite)
        a.sendto(b"text", (there, bp))
        data, peer = receive(c)
        check(data == b"changed: text", "redirected: %s" % data)
        c.sendto(b"answer", (here, ap))
        data, peer = receive(a)
        check(data == b"ANSWER" and peer[1] == bp, "from the original port: %s %s" % (data, peer))
        capture.close()


def test_inject(helper, run):
    """packets out of nowhere"""
    for here, there in PAIRS:
        a, b = bound(here), run(lambda: bound(there))
        ap, bp = a.getsockname()[1], b.getsockname()[1]
        capture = Capture(helper, 0x3f, lambda c, p: ACCEPT)
        capture.inject(OUT, udp(here, there, 1234, bp, b"out"))
        data, peer = receive(b)
        check(data == b"out" and peer[1] == 1234, "%s %s" % (data, peer))
        capture.inject(IN, udp(there, here, 1234, ap, b"in"))
        data, peer = receive(a)
        check(data == b"in" and peer[0] == there and peer[1] == 1234, "%s %s" % (data, peer))
        if here[0] == "1":
            capture.inject(OUT, udp(here, there, 1234, bp, b"y" * 5000))
            check(receive(b)[0] == b"y" * 5000, "fragments")
        # one for the interface that a socket is bound to
        near = socket.if_nametoindex("near")
        a.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, b"near\0")
        for i in range(20):
            capture.inject(IN, udp(there, here, 1234, ap, b"interface %d" % i), near)
            data, peer = receive(a, 0.5 if i else 10)  # the kernel may have to load modules
            check(data == b"interface %d" % i, "%s" % data)
        capture.inject(IN, udp(there, here, 1234, ap, b"other"))
        check(receive(a, 0.3)[0] is None, "the interface of a packet without one")
        capture.inject(IN, b"nonsense")
        check(not capture.find(sport=1234), "our own packets aren't captured")
        capture.close()


def test_two(helper, run):
    """Two drivers see the packets one after the other."""
    a, b = bound("10.213.0.1"), run(lambda: bound("10.213.0.2"))

    def add(char):
        def func(capture, packet):
            if packet.proto != 17:
                return ACCEPT
            capture.verdict(packet, HOLD)
            capture.inject(packet.hook, udp("10.213.0.1", "10.213.0.2", packet.sport, packet.dport, packet.payload + char))
        return func

    first, second = Capture(helper, 1 << (OUT * 2), add(b"1")), Capture(helper, 1 << (OUT * 2), add(b"2"))
    a.sendto(b"0", b.getsockname())
    data = receive(b)[0]
    check(data and sorted(data) == sorted(b"012"), "%s" % data)
    first.close()
    a.sendto(b"0", b.getsockname())
    data = receive(b)[0]
    check(data == b"02", "after the end of the first: %s" % data)
    second.close()


def test_hang(helper, run):
    """A driver that doesn't answer delays the network, but doesn't stop it."""
    a, b = bound("10.213.0.1"), run(lambda: bound("10.213.0.2"))
    capture = Capture(helper, 0x3f, lambda c, p: None)
    start = time.time()
    a.sendto(b"late", b.getsockname())
    data = receive(b, 5)[0]
    check(data == b"late" and time.time() - start > 1, "%s after %.1f s" % (data, time.time() - start))
    a.sendto(b"waiting", b.getsockname())
    start = time.time()
    capture.close()
    data = receive(b, 5)[0]
    check(data == b"waiting" and time.time() - start < 1, "%s after the end" % data)
    start = time.time()
    a.sendto(b"fast", b.getsockname())
    check(receive(b, 5)[0] == b"fast" and time.time() - start < 1, "after the end")


def main():
    helper = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "../../build/tools/lsw-net")
    run = setup()
    time.sleep(2)  # for IPv6 addresses to be usable
    for name, func in list(globals().items()):
        if name.startswith("test_"):
            print(name)
            func(os.path.abspath(helper), run)
    if len(PAIRS) == 1:
        print("without IPv6, which this machine doesn't have")
    print("capture: %d checks, %d failures" % (checks, failures), flush=True)
    os._exit(1 if failures else 0)


if __name__ == "__main__":
    main()
