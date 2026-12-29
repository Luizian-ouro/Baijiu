"""Runs a command with a small network behind a TUN device, for programs that look at the way to a host.

It needs a network namespace of its own: unshare -n python3 netsim.py command arguments...
The hosts 10.9.0.0/16 are four hops away and the routers on the way are 10.9.N.254. Hosts that end with 13 are
unreachable, with 14 silent, with 66 lose every second request, and the second router says nothing about packets
to hosts that end with 77. Packets over 1400 bytes have to be fragmented.
"""
import fcntl
import os
import socket
import struct
import subprocess
import sys
import threading

SIOCSIFADDR, SIOCSIFFLAGS, SIOCSIFNETMASK, TUNSETIFF = 0x8916, 0x8914, 0x891c, 0x400454ca


def ifreq(name, data):
    return struct.pack('16s24s', name, data)


def sockaddr(addr):
    return struct.pack('HH4s8x', socket.AF_INET, 0, socket.inet_aton(addr))


def checksum(data):
    data += b'\0' * (len(data) % 2)
    total = sum(struct.unpack('!%dH' % (len(data) // 2), data))
    while total >> 16:
        total = (total & 0xffff) + (total >> 16)
    return ~total & 0xffff


def packet(src, dst, icmp, ttl):
    icmp = icmp[:2] + struct.pack('!H', checksum(icmp[:2] + b'\0\0' + icmp[4:])) + icmp[4:]
    head = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 20 + len(icmp), 0, 0, ttl, 1, 0, src, dst)
    return head[:10] + struct.pack('!H', checksum(head)) + head[12:] + icmp


def router(fd):
    count = 0
    while True:
        data = os.read(fd, 65536)
        if data[0] >> 4 != 4 or data[9] != 1:
            continue
        size, ttl, flags = (data[0] & 15) * 4, data[8], data[6] >> 5
        src, dst, icmp = data[12:16], data[16:20], data[size:]

        def answer(sender, kind, code, rest=0):
            os.write(fd, packet(sender, src, struct.pack('!BBHI', kind, code, 0, rest) + data[:size + 8], 60))

        hop = dst[2] if dst[3] == 254 else 4
        if icmp[0] != 8:
            continue
        if dst[3] == 66:
            count += 1
        if ttl < hop:
            if ttl != 2 or dst[3] != 77:
                answer(bytes((10, 9, ttl, 254)), 11, 0)
        elif len(data) > 1400 and flags & 2:
            answer(bytes((10, 9, 1, 254)), 3, 4, 1400)
        elif dst[3] == 13:
            answer(bytes((10, 9, 3, 254)), 3, 1)
        elif dst[3] != 14 and (dst[3] != 66 or not count % 2):
            os.write(fd, packet(dst, src, b'\0' + icmp[1:], 64 - hop))


def start():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    fcntl.ioctl(s, SIOCSIFFLAGS, struct.pack('16sH22x', b'lo', 1))
    fd = os.open('/dev/net/tun', os.O_RDWR)
    fcntl.ioctl(fd, TUNSETIFF, struct.pack('16sH22x', b'sim0', 0x1001))
    fcntl.ioctl(s, SIOCSIFADDR, ifreq(b'sim0', sockaddr('10.9.0.1')))
    fcntl.ioctl(s, SIOCSIFNETMASK, ifreq(b'sim0', sockaddr('255.255.0.0')))
    fcntl.ioctl(s, SIOCSIFFLAGS, struct.pack('16sH22x', b'sim0', 0x41))
    threading.Thread(target=router, args=(fd,), daemon=True).start()


if __name__ == '__main__':
    start()
    sys.exit(subprocess.call(sys.argv[1:]))
