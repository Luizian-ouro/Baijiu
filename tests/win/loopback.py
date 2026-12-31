#!/usr/bin/env python3
# The side of Linux for tests/win/loopback.c: a server or client on the same
# loopback interface, so each side is reached at 127.0.0.1 without forwarding.
#
#   loopback.py server PORTFILE CONNECTIONS
#   loopback.py client PORT
import socket
import sys


def server(path, connections):
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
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


def client(port):
    s = socket.create_connection(("127.0.0.1", port), 5)
    s.sendall(b"ping")
    data = s.recv(4)
    s.close()
    if data != b"pong":
        sys.exit(1)
    print("loopback ok")


if len(sys.argv) == 4 and sys.argv[1] == "server":
    server(sys.argv[2], int(sys.argv[3]))
elif len(sys.argv) == 3 and sys.argv[1] == "client":
    client(int(sys.argv[2]))
else:
    sys.exit(2)
