#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Test WireGuard's driver for Windows, with tests/win/wireguard.c.

    tests/net/wireguard.py [--kernel] lsw wireguard64.exe path/of/wireguard.dll [arguments]

This makes a network with two ends that is separate from the one of the system.  The program runs at one end.
At the other one is a peer, with servers behind it that one can only reach through the tunnel.  That is a peer
of our own, written after the description of the protocol (https://www.wireguard.com/protocol/) and independent
of the driver, or with --kernel the WireGuard of Linux.
"""
import ctypes
import fcntl
import hashlib
import os
import select
import socket
import struct
import subprocess
import sys
import threading
import time

import capture

try:
    from cryptography.exceptions import InvalidTag
    from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
    from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
    from cryptography.hazmat.primitives.serialization import Encoding, NoEncryption, PrivateFormat, PublicFormat
except ImportError:
    print("this test needs Python's cryptography module")
    sys.exit(77)

CONSTRUCTION = b"Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s"
IDENTIFIER = b"WireGuard v1 zx2c4 Jason@zx2c4.com"
LABEL_MAC1 = b"mac1----"
OUTER_PORT = 51820
INNER = [("10.77.0.1", "10.77.0.2", 24), ("fd00:77::1", "fd00:77::2", 64)]
MTU = 1420


def digest(data):
    return hashlib.blake2s(data).digest()


def hmac(key, data):
    key = key.ljust(64, b"\0")
    inner = digest(bytes(b ^ 0x36 for b in key) + data)
    return digest(bytes(b ^ 0x5c for b in key) + inner)


def kdf(count, key, data):
    secret, ret, last = hmac(key, data), [], b""
    for i in range(count):
        last = hmac(secret, last + bytes([i + 1]))
        ret.append(last)
    return ret


def raw(key):
    if isinstance(key, X25519PrivateKey):
        return key.private_bytes(Encoding.Raw, PrivateFormat.Raw, NoEncryption())
    return key.public_bytes(Encoding.Raw, PublicFormat.Raw)


def nonce(counter):
    return struct.pack("<IQ", 0, counter)


def seal(key, counter, data, extra=b""):
    return ChaCha20Poly1305(key).encrypt(nonce(counter), data, extra)


def unseal(key, counter, data, extra=b""):
    return ChaCha20Poly1305(key).decrypt(nonce(counter), data, extra)


class Session:
    def __init__(self, index, remote, send, receive):
        self.index, self.remote, self.counter = index, remote, 0
        self.send, self.receive = ChaCha20Poly1305(send), ChaCha20Poly1305(receive)


class Peer:
    def __init__(self, sock, tun):
        self.sock, self.tun = sock, tun
        self.key, self.other = X25519PrivateKey.generate(), X25519PrivateKey.generate()
        self.public, self.other_public = self.key.public_key(), self.other.public_key()
        self.psk = os.urandom(32)
        self.sessions, self.current, self.endpoint = {}, None, None
        self.index = 0x1000
        self.handshakes = self.packets_in = self.packets_out = self.bad = self.initiated = 0
        self.pending = None

    def mac1(self, data, public):
        return hashlib.blake2s(data, key=digest(LABEL_MAC1 + raw(public)), digest_size=16).digest()

    def answer(self, data, address):
        """the other side wants to talk"""
        if len(data) != 148 or self.mac1(data[:116], self.public) != data[116:132]:
            raise ValueError("bad initiation")
        remote, = struct.unpack_from("<I", data, 4)
        ephemeral = data[8:40]
        chain = digest(CONSTRUCTION)
        h = digest(digest(chain + IDENTIFIER) + raw(self.public))
        h = digest(h + ephemeral)
        chain, = kdf(1, chain, ephemeral)
        chain, key = kdf(2, chain, self.key.exchange(X25519PublicKey.from_public_bytes(ephemeral)))
        static = unseal(key, 0, data[40:88], h)
        if static != raw(self.other_public):
            raise ValueError("a stranger")
        h = digest(h + data[40:88])
        chain, key = kdf(2, chain, self.key.exchange(self.other_public))
        unseal(key, 0, data[88:116], h)
        h = digest(h + data[88:116])

        own = X25519PrivateKey.generate()
        own_public = raw(own.public_key())
        self.index += 1
        reply = struct.pack("<III", 2, self.index, remote) + own_public
        chain, = kdf(1, chain, own_public)
        h = digest(h + own_public)
        chain, = kdf(1, chain, own.exchange(X25519PublicKey.from_public_bytes(ephemeral)))
        chain, = kdf(1, chain, own.exchange(self.other_public))
        chain, tau, key = kdf(3, chain, self.psk)
        h = digest(h + tau)
        reply += seal(key, 0, b"", h)
        receive, send = kdf(2, chain, b"")
        self.sessions[self.index] = self.current = Session(self.index, remote, send, receive)
        self.sock.sendto(reply + self.mac1(reply, self.other_public) + bytes(16), address)
        self.endpoint = address
        self.handshakes += 1

    def initiate(self):
        own = X25519PrivateKey.generate()
        own_public = raw(own.public_key())
        chain = digest(CONSTRUCTION)
        h = digest(digest(chain + IDENTIFIER) + raw(self.other_public))
        h = digest(h + own_public)
        chain, = kdf(1, chain, own_public)
        chain, key = kdf(2, chain, own.exchange(self.other_public))
        static = seal(key, 0, raw(self.public), h)
        h = digest(h + static)
        chain, key = kdf(2, chain, self.key.exchange(self.other_public))
        now = time.time()
        stamp = seal(key, 0, struct.pack(">QI", 0x400000000000000a + int(now), int(now % 1 * 1e9)), h)
        h = digest(h + stamp)
        self.index += 1
        data = struct.pack("<II", 1, self.index) + own_public + static + stamp
        self.pending = (self.index, own, chain, h)
        self.sock.sendto(data + self.mac1(data, self.other_public) + bytes(16), self.endpoint)

    def finish(self, data, address):
        """the answer to initiate()"""
        remote, index = struct.unpack_from("<II", data, 4)
        if not self.pending or index != self.pending[0] or self.mac1(data[:60], self.public) != data[60:76]:
            raise ValueError("bad answer")
        _, own, chain, h = self.pending
        ephemeral = data[12:44]
        chain, = kdf(1, chain, ephemeral)
        h = digest(h + ephemeral)
        chain, = kdf(1, chain, own.exchange(X25519PublicKey.from_public_bytes(ephemeral)))
        chain, = kdf(1, chain, self.key.exchange(X25519PublicKey.from_public_bytes(ephemeral)))
        chain, tau, key = kdf(3, chain, self.psk)
        h = digest(h + tau)
        unseal(key, 0, data[44:60], h)
        send, receive = kdf(2, chain, b"")
        self.sessions[index] = self.current = Session(index, remote, send, receive)
        self.pending = None
        self.endpoint = address
        self.initiated += 1
        self.send(b"")

    def send(self, packet):
        session = self.current
        if not session:
            return
        packet += bytes(-len(packet) % 16)
        header = struct.pack("<IIQ", 4, session.remote, session.counter)
        self.sock.sendto(header + session.send.encrypt(nonce(session.counter), packet, b""), self.endpoint)
        session.counter += 1
        self.packets_out += 1

    def receive(self, data, address):
        kind = data[0] if data else 0
        if kind == 1:
            self.answer(data, address)
        elif kind == 2:
            self.finish(data, address)
        elif kind == 4:
            index, counter = struct.unpack_from("<IQ", data, 4)
            packet = self.sessions[index].receive.decrypt(nonce(counter), data[16:], b"")
            self.endpoint = address
            self.packets_in += 1
            if packet:
                size = 40 + struct.unpack_from(">H", packet, 4)[0] if packet[0] >> 4 == 6 else \
                    struct.unpack_from(">H", packet, 2)[0]
                os.write(self.tun, packet[:size])
        else:
            raise ValueError("unknown message %d" % kind)

    def serve(self):
        self.sock.setblocking(False)
        while True:
            ready = select.select([self.sock, self.tun], [], [])[0]
            for source in ready:
                for _ in range(64):
                    try:
                        if source is self.sock:
                            data, address = self.sock.recvfrom(65536)
                            self.receive(data, address)
                        else:
                            self.send(os.read(self.tun, 65536))
                    except BlockingIOError:
                        break
                    except (ValueError, KeyError, InvalidTag, OSError) as e:
                        self.bad += 1
                        print("peer: %s %s" % (type(e).__name__, e), flush=True)


class KernelPeer:
    """the same with the WireGuard of Linux, for commands of the program"""

    def __init__(self, run):
        self.run = run
        self.key, self.other = X25519PrivateKey.generate(), X25519PrivateKey.generate()
        self.public, self.other_public = self.key.public_key(), self.other.public_key()
        self.psk = os.urandom(32)
        self.handshakes = self.initiated = self.packets_in = self.packets_out = self.bad = 0
        self.last = bytes(16)
        self.forced = False
        run(self.create)

    def create(self):
        info = capture.attr(1, b"wireguard\0")
        capture.netlink(16, 0x600, bytes(16), [(3, b"inner\0"), (4, struct.pack("=I", MTU)), (18, info)])
        self.sock = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, 16)               # NETLINK_GENERIC
        self.sock.bind((0, 0))
        family = self.call(16, 3, [(2, b"wireguard\0")])                                # CTRL_CMD_GETFAMILY
        self.family = struct.unpack("=H", capture.attrs(family[0][4:])[1])[0]
        self.configure([(3, raw(self.key)), (6, struct.pack("=H", OUTER_PORT))])
        self.add_peer()
        capture.link_up("inner")
        for _, address, prefix in INNER:
            if ":" not in address or has_ipv6():
                capture.add_address("inner", address, prefix)

    def call(self, family, command, attributes, dump=False):
        data = struct.pack("=BBH", command, 1, 0) + b"".join(capture.attr(*a) for a in attributes)
        self.sock.send(struct.pack("=IHHII", len(data) + 16, family, 0x305 if dump else 5, 1, 0) + data)
        ret = []
        while True:
            reply = self.sock.recv(1 << 16)
            while reply:
                size, kind = struct.unpack_from("=IH", reply)
                if kind == 2 or kind == 3:                                              # NLMSG_ERROR, NLMSG_DONE
                    error = -struct.unpack_from("=i", reply, 16)[0]
                    if error:
                        raise OSError(error, os.strerror(error))
                    return ret
                ret.append(reply[16:size])
                reply = reply[(size + 3) & ~3:]

    def configure(self, attributes):
        self.call(self.family, 1, [(2, b"inner\0")] + attributes)                       # WG_CMD_SET_DEVICE

    def add_peer(self, endpoint=None):
        allowed = []
        for i, (address, _, _) in enumerate(INNER):
            family = socket.AF_INET6 if ":" in address else socket.AF_INET
            data = socket.inet_pton(family, address)
            allowed.append((i | 0x8000, [(1, struct.pack("=H", family)), (2, data), (3, bytes([len(data) * 8]))]))
        peer = [(1, raw(self.other_public)), (2, self.psk), (9 | 0x8000, allowed)]
        if endpoint:
            peer.append((4, endpoint))
        self.configure([(5, struct.pack("=I", 1)), (8 | 0x8000, [(0x8000, peer)])])     # WGDEVICE_F_REPLACE_PEERS

    def get_peer(self):
        reply = self.call(self.family, 0, [(2, b"inner\0")], True)                      # WG_CMD_GET_DEVICE
        return capture.attrs(next(iter(capture.attrs(capture.attrs(reply[0][4:])[8]).values())))

    def update(self):
        """Linux doesn't count handshakes, but knows when the last one was"""
        now = self.get_peer()[6]
        if now != self.last and any(now):
            self.handshakes += 1
            self.initiated += self.forced
            self.forced = False
        self.last = now

    def initiate(self):
        """a peer that has never heard of the other one has to start"""
        self.update()
        self.add_peer(self.get_peer()[4])
        self.last, self.forced = bytes(16), True
        with self.run(lambda: capture.bound(INNER[0][1])) as s:
            s.sendto(b"wake up", (INNER[0][0], 9))


def own_sysfs():
    """/sys shows the interfaces of the network in which it was mounted, and Wine looks there"""
    libc = capture.libc
    if libc.unshare(0x20000):                                               # CLONE_NEWNS
        raise OSError(ctypes.get_errno(), "unshare")
    if libc.mount(b"none", b"/", None, 0x44000, None) or libc.mount(b"sysfs", b"/sys", b"sysfs", 0, None):
        raise OSError(ctypes.get_errno(), "mount")


def has_ipv6():
    return os.path.exists("/proc/net/if_inet6")


def make_tun():
    fd = os.open("/dev/net/tun", os.O_RDWR | os.O_NONBLOCK)
    fcntl.ioctl(fd, 0x400454ca, struct.pack("16sH22x", b"inner", 0x1001))   # TUNSETIFF, IFF_TUN | IFF_NO_PI
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        fcntl.ioctl(s, 0x8922, struct.pack("16si20x", b"inner", MTU))       # SIOCSIFMTU
    capture.link_up("inner")
    for _, address, prefix in INNER:
        if ":" not in address or has_ipv6():
            capture.add_address("inner", address, prefix)
    return fd


def serve_echo(s):
    while True:
        data, peer = s.recvfrom(70000)
        s.sendto(data, peer)


def serve_streams(s):
    """counts what arrives, and sends as much back"""
    def serve(conn):
        try:
            total, check = 0, 0
            while True:
                data = conn.recv(1 << 18)
                if not data:
                    break
                total += len(data)
                check = (check + sum(data)) & 0xffffffff
            conn.sendall(struct.pack("<QI", total, check))
            block = bytes(i * 31 & 0xff for i in range(1 << 16))
            while total:
                size = min(total, len(block))
                conn.sendall(block[:size])
                total -= size
        except OSError as e:
            print("stream: %s" % e, flush=True)
        conn.close()

    while True:
        conn, _ = s.accept()
        conn.settimeout(120)
        threading.Thread(target=serve, args=(conn,), daemon=True).start()


def serve_commands(s, peer, run):
    """what the program wants us to do"""
    while True:
        data, address = s.recvfrom(2000)
        words = data.decode().split()
        answer = "ok"
        try:
            if words[0] == "stats":
                if isinstance(peer, KernelPeer):
                    peer.update()
                answer = "%d %d %d %d %d" % (peer.handshakes, peer.initiated, peer.packets_in, peer.packets_out, peer.bad)
            elif words[0] == "initiate":
                peer.initiate()
            elif words[0] == "connect":
                # to a server in the program, through the tunnel
                def connect():
                    c = socket.create_connection((words[1], int(words[2])), 20)
                    c.sendall(b"hello from behind")
                    reply = c.recv(100)
                    c.close()
                    return reply.decode()
                answer = run(connect)
        except (OSError, IndexError) as e:
            answer = "failed: %s" % e
        s.sendto(answer.encode(), address)


def main():
    kernel = sys.argv[1] == "--kernel"
    if kernel:
        del sys.argv[1]
        subprocess.run(["modprobe", "-q", "wireguard"])
    lsw, program, library = sys.argv[1:4]
    run = capture.setup()
    own_sysfs()
    near, far = capture.PAIRS[0]
    threads = []
    try:
        if kernel:
            peer = KernelPeer(run)
        else:
            tun = run(make_tun)
            outer = run(lambda: capture.bound(far, OUTER_PORT))
            outer.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
            peer = Peer(outer, tun)
            threads.append((peer.serve, ()))
    except OSError as e:
        print("no %s: %s" % ("WireGuard in Linux" if kernel else "TUN device", e))
        sys.exit(77)
    inner = []
    for own, address, _ in INNER:
        if ":" in address and not has_ipv6():
            continue
        echo = run(lambda: capture.bound(address, 7))
        stream = run(lambda: capture.bound(address, 80, socket.SOCK_STREAM))
        echo.settimeout(None)
        stream.settimeout(None)
        stream.listen(5)
        threads += [(serve_echo, (echo,)), (serve_streams, (stream,))]
        inner += [own, address]
    command = run(lambda: capture.bound(far, 9))
    command.settimeout(None)
    threads.append((serve_commands, (command, peer, run)))
    for func, args in threads:
        threading.Thread(target=func, args=args, daemon=True).start()
    time.sleep(1)
    subprocess.run([lsw, "kill"], stderr=subprocess.DEVNULL)
    status = subprocess.run([lsw, program, library, raw(peer.other).hex(), raw(peer.public).hex(), peer.psk.hex(),
                             "%s:%d" % (far, OUTER_PORT)] + inner + sys.argv[4:]).returncode
    if kernel:
        print("peer: %d handshakes, %d initiated" % (peer.handshakes, peer.initiated), flush=True)
    else:
        print("peer: %d handshakes, %d initiated, %d packets in, %d out, %d bad" % (
            peer.handshakes, peer.initiated, peer.packets_in, peer.packets_out, peer.bad), flush=True)
    subprocess.run([lsw, "kill"], stderr=subprocess.DEVNULL)
    sys.exit(status)


if __name__ == "__main__":
    main()
