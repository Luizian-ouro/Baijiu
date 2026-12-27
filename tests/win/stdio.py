#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""The other end of the pipes for stdio.c.

usage: stdio.py pipes|sockets command...
"""
import os
import socket
import subprocess
import sys


def pattern(count):
    return bytes((i * 7 + i // 251) & 255 for i in range(count))


def main():
    kind, command = sys.argv[1], sys.argv[2:]
    if kind == 'sockets':
        ours, theirs = socket.socketpair()
        reader = writer = ours.detach()
        child_in = child_out = theirs.detach()
    else:
        child_in, writer = os.pipe()
        reader, child_out = os.pipe()
    child = subprocess.Popen(command + [kind], stdin=child_in, stdout=child_out, stderr=subprocess.PIPE)
    os.close(child_in)
    if child_out != child_in:
        os.close(child_out)

    failures = 0
    for line in child.stderr:
        line = line.decode('utf-8', 'replace').rstrip('\r\n')
        if not line.startswith('@'):
            print(line, flush=True)
            continue
        words = line[1:].split()
        if words[0] == 'send':
            data = pattern(int(words[1]))
            while data:
                data = data[os.write(writer, data):]
        elif words[0] == 'read':
            count, data = int(words[1]), b''
            while len(data) < count:
                more = os.read(reader, count - len(data))
                if not more:
                    break
                data += more
            if data != pattern(count):
                print(f'got {len(data)} of {count} bytes, or wrong ones')
                failures += 1
        elif words[0] == 'close-input':
            if kind == 'sockets':
                with socket.socket(fileno=os.dup(writer)) as s:
                    s.shutdown(socket.SHUT_WR)
            else:
                os.close(writer)
        elif words[0] == 'close-output':
            os.close(reader)
    status = child.wait()
    if failures:
        print(f'{failures} failures of the other end')
    sys.exit(status or failures)


main()
