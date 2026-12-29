#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""
The other end of a tunnel of OpenVPN for Windows, and a Linux program that uses it.

	openvpn.py lsw openvpn.exe [option...]

OpenVPN runs without encryption, so that what it sends are the Ethernet frames that its network adapter gets.  The peer
has the address 10.213.30.2 behind that, answers ARP and ping, and sends datagrams for port 7 back in upper case.
"""
import os
import socket
import struct
import subprocess
import sys
import threading
import time

OWN, FAR = "10.213.30.1", "10.213.30.2"
MAC = b"\x02\x4c\x53\x57\x30\x02"
seen = {"arp": 0, "ping": 0, "udp": 0}


def checksum(data):
	if len(data) & 1:
		data += b"\0"
	total = sum(struct.unpack("!%dH" % (len(data) // 2), data))
	while total >> 16:
		total = (total & 0xffff) + (total >> 16)
	return ~total & 0xffff


def answer(frame):
	"""what the peer says to a frame"""
	if len(frame) < 34:
		return None
	kind, far = frame[12:14], socket.inet_aton(FAR)
	if kind == b"\x08\x06" and frame[20:22] == b"\0\x01" and frame[38:42] == far:
		seen["arp"] += 1
		return frame[6:12] + MAC + frame[12:20] + b"\0\x02" + MAC + far + frame[22:32]
	if kind != b"\x08\0" or frame[30:34] != far or frame[14] != 0x45:
		return None
	size = struct.unpack("!H", frame[16:18])[0]
	header, data = frame[14:34], bytearray(frame[34:14 + size])
	if header[9] == 1 and data[0] == 8:
		seen["ping"] += 1
		data[0] = 0
		data[2:4] = b"\0\0"
		data[2:4] = struct.pack("!H", checksum(bytes(data)))
	elif header[9] == 17 and data[2:4] == b"\0\x07":
		seen["udp"] += 1
		data = bytearray(data[2:4] + data[0:2] + data[4:6] + b"\0\0" + bytes(data[8:]).upper())
	else:
		return None
	header = header[:10] + b"\0\0" + header[16:20] + header[12:16]
	header = header[:10] + struct.pack("!H", checksum(header)) + header[12:]
	return frame[6:12] + MAC + b"\x08\0" + header + bytes(data)


def peer(sock):
	while True:
		try:
			frame, sender = sock.recvfrom(65536)
		except OSError:
			return
		reply = answer(frame)
		if reply:
			sock.sendto(reply, sender)


def wait_for(what, seconds=60):
	end = time.time() + seconds
	while time.time() < end:
		if what():
			return True
		time.sleep(0.2)
	return False


def has_address():
	"""can a program use the address of the tunnel?"""
	with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
		try:
			sock.bind((OWN, 0))
			return True
		except OSError:
			return False


def echo(data, tries=10):
	with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
		sock.settimeout(1)
		for _ in range(tries):
			try:
				sock.sendto(data, (FAR, 7))
				if sock.recv(65536) == data.upper():
					return True
			except OSError:
				time.sleep(0.2)
	return False


def main():
	if len(sys.argv) < 3:
		sys.exit(__doc__)
	lsw, program, options = sys.argv[1], sys.argv[2], sys.argv[3:]
	sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
	sock.bind(("127.0.0.1", 0))
	threading.Thread(target=peer, args=(sock,), daemon=True).start()

	failures = 0

	def check(ok, name):
		nonlocal failures
		failures += not ok
		print(("ok   " if ok else "FAIL ") + name, flush=True)

	with open("openvpn.log", "w+") as log:
		process = subprocess.Popen([lsw, program, "--dev", "tap", "--ifconfig", OWN, "255.255.255.0", "--nobind",
					    "--remote", "127.0.0.1", str(sock.getsockname()[1])] + options,
					   stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
		check(wait_for(lambda: has_address() or process.poll() is not None) and has_address(),
		      "the adapter gets its address")
		check(echo(b"through the tunnel"), "a datagram goes through the tunnel and back")
		if failures:
			process.terminate()
			log.seek(0)
			print(log.read()[-3000:])
			sys.exit("openvpn: it doesn't work")
		sizes = [size for size in range(0, 1473, 23) if not echo(bytes(97 + (size + i) % 26 for i in range(size)))]
		check(not sizes, "datagrams of all sizes" + (" %s" % sizes if sizes else ""))
		count = 500
		start = time.time()
		lost = sum(not echo(b"number %d" % i, 1) for i in range(count))
		print("     %d us for a datagram there and back" % ((time.time() - start) * 1e6 / count))
		check(not lost, "%d datagrams in a row, %d lost" % (count, lost))
		check(seen["arp"] > 0, "it is a network with Ethernet frames")
		subprocess.run([lsw, "taskkill", "/f", "/im", os.path.basename(program.replace("\\", "/"))],
			       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
		process.wait(30)
		check(wait_for(lambda: not has_address(), 30), "the address goes with the program")
		log.seek(0)
		text = log.read()
	if failures:
		print(text[-3000:])
	print("openvpn: %d failures" % failures)
	sys.exit(failures > 0)


main()
