#!/usr/bin/env python3
# The side of Linux for tests/win/loopback.c: a server or client on the same
# loopback interface, so each side is reached at 127.0.0.1 or ::1 without
# forwarding.
#
#   loopback.py server PORTFILE CONNECTIONS [ADDRESS]
#   loopback.py client PORT [ADDRESS]
import socket
import sys

DEFAULT_ADDRESS = "127.0.0.1"


def family(address):
    return socket.AF_INET6 if ":" in address else socket.AF_INET


def server(path, connections, address):
    s = socket.socket(family(address), socket.SOCK_STREAM)
    s.bind((address, 0))
    s.listen(connections)
    with open(path, "w") as f:
        f.write("%d\n" % s.getsockname()[1])
    for _ in range(connections):
        c, _ = s.accept()
        if c.recv(4) != b"ping":
            sys.exit(1)
        c.sendall(b"pong")
        c.close()
    s.close()
    print("loopback ok")


def client(port, address):
    s = socket.create_connection((address, port), 5)
    s.sendall(b"ping")
    data = s.recv(4)
    s.close()
    if data != b"pong":
        sys.exit(1)
    print("loopback ok")


if len(sys.argv) in (4, 5) and sys.argv[1] == "server":
    server(sys.argv[2], int(sys.argv[3]), sys.argv[4] if len(sys.argv) == 5 else DEFAULT_ADDRESS)
elif len(sys.argv) in (3, 4) and sys.argv[1] == "client":
    client(int(sys.argv[2]), sys.argv[3] if len(sys.argv) == 4 else DEFAULT_ADDRESS)
else:
    sys.exit(2)
