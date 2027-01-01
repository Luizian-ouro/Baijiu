#!/usr/bin/env python3
"""OpenVPN 2.6 or 2.7 against OpenVPN for Linux: a TLS tunnel over the TAP driver, one that the GUI starts with the
help of OpenVPN's service (over Wintun with 2.6), and some whose packets only pass through the driver for data
channel offload (ovpn-dco), which encrypts them itself.

usage: openvpn_tls.py lsw directory-of-openvpn.exe linux-openvpn [tap|gui|udp|tcp|chacha|ping...]

Needs root, openssl and an installed OpenVPN in the prefix.  The server runs in a network namespace of its own; all
that comes out of it is the encrypted connection.

Run this in the VM of tests/qemu/run.sh, as root.  OpenVPN sets name servers of its adapter, and the installed bju-net
that applies them ignores LSW_NET_* under AT_SECURE: on a host without systemd-resolved or openresolv, the helper's
last resort writes a marked block of the host's /etc/resolv.conf with the servers of the test tunnel.
"""
import fcntl, hashlib, os, re, shutil, socket, struct, subprocess, sys, tempfile, threading, time

if len(sys.argv) < 4:
	sys.exit(__doc__)
lsw, directory, linux = sys.argv[1:4]
tests = sys.argv[4:] or ["tap", "gui", "udp", "tcp", "chacha", "ping"]
prefix = os.environ.get("LSW_PREFIX") or os.path.expanduser("~/.local/share/lsw/prefix")
if os.getuid() or not shutil.which("openssl") or not shutil.which(linux):
	print("needs root, openssl and OpenVPN for Linux")
	sys.exit(77)
work = tempfile.mkdtemp(prefix="lsw-openvpn-")
os.chmod(work, 0o755)
checks = failures = 0

def check(ok, what, detail=""):
	global checks, failures
	checks += 1
	if not ok:
		failures += 1
		print("FAIL", what, detail, flush=True)

def sh(*args):
	subprocess.run(args, cwd=work, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

def write(name, text):
	with open(os.path.join(work, name), "w") as f:
		f.write(text)

def read(path):
	with open(path, errors="replace") as f:
		return f.read()

def make_keys():
	sh("openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "30", "-subj", "/CN=testca", "-keyout", "ca.key", "-out", "ca.crt")
	for name, usage in ("server", "serverAuth"), ("client", "clientAuth"):
		write(name + ".ext", "keyUsage=digitalSignature,keyEncipherment\nextendedKeyUsage=%s\n" % usage)
		sh("openssl", "req", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=" + name, "-keyout", name + ".key", "-out", name + ".csr")
		sh("openssl", "x509", "-req", "-in", name + ".csr", "-CA", "ca.crt", "-CAkey", "ca.key", "-CAcreateserial", "-days", "30",
			"-extfile", name + ".ext", "-out", name + ".crt")
	sh(linux, "--genkey", "tls-crypt", "tc.key")

def loopback_up():
	s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
	fcntl.ioctl(s, 0x8914, struct.pack("16sH14x", b"lo", 0x41))	# SIOCSIFFLAGS

SERVER = """port 1194
proto %s
local 127.0.0.1
dev tun
topology subnet
server 10.213.40.0 255.255.255.0
push "route 198.51.100.0 255.255.255.0"
push "dhcp-option DNS 10.213.40.1"
push "dhcp-option DOMAIN tunnel.test"
ca ca.crt
cert server.crt
key server.key
dh none
tls-crypt tc.key
keepalive %s
verb 3
"""
SIZE = 5000000

make_keys()
data = os.urandom(1 << 16) * (SIZE // (1 << 16) + 1)
with open(os.path.join(work, "big"), "wb") as f:
	f.write(data[:SIZE])
digest = hashlib.sha256(data[:SIZE]).hexdigest()

loopback_up()
own = os.open("/proc/self/ns/net", os.O_RDONLY)
os.unshare(os.CLONE_NEWNET)
loopback_up()
other = os.open("/proc/self/ns/net", os.O_RDONLY)
web = subprocess.Popen([sys.executable, "-I", "-m", "http.server", "8000", "--bind", "0.0.0.0", "--directory", work],
	stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
echo_socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
echo_socket.bind(("0.0.0.0", 7))
os.setns(own)

def answer():
	while True:
		packet, sender = echo_socket.recvfrom(65536)
		echo_socket.sendto(packet.upper(), sender)

threading.Thread(target=answer, daemon=True).start()

def in_other(f, *args, **options):
	os.setns(other)
	try:
		return f(*args, **options)
	finally:
		os.setns(own)

class Server:
	"""OpenVPN for Linux, and what passes on the encrypted connections between it and here"""
	def __init__(self, tcp=False, keepalive="5 30"):
		self.tcp = tcp
		self.near = socket.socket(socket.AF_INET, socket.SOCK_STREAM if tcp else socket.SOCK_DGRAM)
		self.near.bind(("127.0.0.1", 0))
		self.port = self.near.getsockname()[1]
		self.address = None
		self.ended = False
		write("server.conf", SERVER % ("tcp4-server" if tcp else "udp4", keepalive))
		self.start()
		if tcp:
			self.near.listen(5)
			threading.Thread(target=self.accept, daemon=True).start()
		else:
			self.far = in_other(socket.socket, socket.AF_INET, socket.SOCK_DGRAM)
			self.far.connect(("127.0.0.1", 1194))
			threading.Thread(target=self.from_client, daemon=True).start()
			threading.Thread(target=self.to_client, daemon=True).start()

	def start(self):
		self.log = open(os.path.join(work, "server.log"), "w")
		self.process = in_other(subprocess.Popen, [linux, "--config", "server.conf"], cwd=work, stdout=self.log,
			stderr=subprocess.STDOUT)
		while "Initialization Sequence Completed" not in read(os.path.join(work, "server.log")) and self.process.poll() is None:
			time.sleep(0.1)

	def stop(self):
		self.process.terminate()
		self.process.wait()

	def end(self):
		self.stop()
		self.ended = True

	def from_client(self):
		while not self.ended:
			try:
				packet, self.address = self.near.recvfrom(65536)
				self.far.send(packet)
			except OSError:
				time.sleep(0.1)

	def to_client(self):
		while not self.ended:
			try:
				packet = self.far.recv(65536)
				if self.address:
					self.near.sendto(packet, self.address)
			except OSError:
				time.sleep(0.1)

	def accept(self):
		while True:
			client = self.near.accept()[0]
			far = in_other(socket.socket, socket.AF_INET, socket.SOCK_STREAM)
			try:
				far.connect(("127.0.0.1", 1194))
			except OSError:
				client.close()
				continue
			for a, b in (client, far), (far, client):
				threading.Thread(target=self.copy, args=(a, b), daemon=True).start()

	def copy(self, a, b):
		try:
			while data := a.recv(1 << 18):
				b.sendall(data)
		except OSError:
			pass
		for s in a, b:
			try:
				s.shutdown(socket.SHUT_RDWR)
			except OSError:
				pass

def config(server, *options):
	text = "client\ndev tun\nproto %s\nremote 127.0.0.1 %d\n" % ("tcp4-client" if server.tcp else "udp4", server.port)
	text += "nobind\nremote-cert-tls server\npersist-tun\nverb 4\n"
	text += "".join(o + "\n" for o in options)
	for tag, name in ("ca", "ca.crt"), ("cert", "client.crt"), ("key", "client.key"), ("tls-crypt", "tc.key"):
		text += "<%s>\n%s</%s>\n" % (tag, read(os.path.join(work, name)), tag)
	return text

def echo(packet, address="10.213.40.1"):
	with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
		s.settimeout(3)
		for _ in range(4):
			try:
				s.sendto(packet, (address, 7))
				if s.recv(65536) == packet.upper():
					return True
			except OSError:
				time.sleep(0.2)
	return False

def run(*args):
	r = subprocess.run([lsw, "wine", *args], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=300)
	return r.returncode, r.stdout.decode(errors="replace").replace("\r", "")

def wait_text(path, text, seconds, process=None):
	end = time.time() + seconds
	while time.time() < end:
		if text in read(path):
			return True
		if process and process.poll() is not None:
			break
		time.sleep(0.2)
	return False

def end_client(name, process, program):
	run("taskkill", "/im", program, "/f")
	run("taskkill", "/im", "openvpn.exe", "/f")
	try:
		process.wait(30)
	except subprocess.TimeoutExpired:
		check(False, name + ": the program doesn't end")
		process.kill()
	time.sleep(1)
	check(not echo(b"abc"), name + ": there is still a tunnel")

def test_tunnel(name, process, log, *needed):
	start = time.time()
	connected = wait_text(log, "Initialization Sequence Completed", 180, process)
	check(connected, name + ": not connected", read(log)[-1500:])
	if not connected:
		return False
	print("     %s: connected after %.1f s" % (name, time.time() - start), flush=True)
	text = read(log)
	for line in needed:
		check(line in text, "%s: no '%s' in the log" % (name, line))
	sizes = [n for n in (1, 3, 100, 700, 1200, 1372, 2000) if not echo(b"x" * n)]
	check(not sizes, "%s: datagrams of these sizes got no answer: %s" % (name, sizes))
	code, out = run("ping", "-n", "2", "10.213.40.1")
	check(code == 0 and "Reply from 10.213.40.1" in out, name + ": ping", out)
	target = os.path.join(work, "copy")
	start = time.time()
	code, out = run("curl.exe", "-s", "-o", "Z:" + target.replace("/", "\\"), "-w", "%{http_code}", "http://10.213.40.1:8000/big")
	seconds = time.time() - start
	check(code == 0 and out == "200", "%s: curl.exe %d %s" % (name, code, out))
	if code == 0:
		with open(target, "rb") as f:
			check(hashlib.sha256(f.read()).hexdigest() == digest, name + ": the file is different")
		print("     %s: %.1f MB/s" % (name, SIZE / seconds / 1e6), flush=True)
	code, out = run("ipconfig", "/all")
	check("tunnel.test" in out and "10.213.40.2" in out, name + ": ipconfig", out)
	code, out = run("route", "print", "-4")
	check("198.51.100.0" in out, name + ": no route", out)
	return True

def start_client(server, *options):
	write("client.ovpn", config(server, *options))
	path = os.path.join(work, "client.log")
	with open(path, "w") as log:
		return subprocess.Popen([lsw, directory + "\\openvpn.exe", "--config", "Z:" + work.replace("/", "\\") + "\\client.ovpn"],
			stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT), path

def version_of(*args):
	r = subprocess.run([*args, "--version"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
	found = re.search(rb"OpenVPN (\d+)\.(\d+)", r.stdout)
	return tuple(int(n) for n in found.groups()) if found else (2, 6)

def test_tap():
	server = Server()
	client, log = start_client(server, "disable-dco", "windows-driver tap-windows6")
	test_tunnel("TAP", client, log, "tap-windows6 device")
	end_client("TAP", client, "openvpn.exe")
	server.end()

def test_gui():
	server = Server()
	users = os.path.join(prefix, "drive_c", "users")
	user = os.path.join(users, next(n for n in sorted(os.listdir(users)) if n.lower() not in ("public", "default", "all users")))
	for name in "config", "log":
		os.makedirs(os.path.join(user, "OpenVPN", name), exist_ok=True)
	path = os.path.join(user, "OpenVPN", "config", "lswtest.ovpn")
	name, driver = "GUI, service and Wintun", "windows-driver wintun"
	lines = "Ring buffers registered via service", "DNS domain set using service"
	if version >= (2, 7):
		name, driver = "GUI, service and offload", ""
		lines = "ovpn-dco device", "DNS domains set using service"
	with open(path, "w") as f:
		f.write(config(server, driver))
	os.chmod(path, 0o600)
	path = os.path.join(user, "OpenVPN", "log", "lswtest.log")
	open(path, "w").close()
	# it asks before it ends if there is a connection
	client = subprocess.Popen([lsw, directory + "\\openvpn-gui.exe", "--connect", "lswtest.ovpn"], stdin=subprocess.DEVNULL,
		stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	test_tunnel(name, client, path, *lines)
	end_client(name, client, "openvpn-gui.exe")
	for file in "config/lswtest.ovpn", "log/lswtest.log":
		os.remove(os.path.join(user, "OpenVPN", file))
	server.end()

def test_offload(name, tcp, cipher, reneg):
	server = Server(tcp, "1 6")
	client, log = start_client(server, "windows-driver ovpn-dco", "data-ciphers " + cipher, "reneg-sec %d" % reneg)
	if test_tunnel(name, client, log, "ovpn-dco device", "Data Channel: cipher '%s'" % cipher) and reneg:
		# new keys, while there is traffic and when only the driver's own packets keep it alive
		packets = lost = 0
		end = time.time() + 2 * reneg
		while time.time() < end:
			packets += 1
			lost += not echo(b"%d" % packets)
			time.sleep(0.02)
		check(not lost, "%s: %d of %d packets got no answer" % (name, lost, packets))
		time.sleep(max(reneg, 8))
		check(echo(b"abc"), name + ": no answer after a while without traffic")
		count = read(log).count("Control Channel: TLS")
		check(count >= 3, "%s: %d keys" % (name, count))
		check("Restart" not in read(log), name + ": it has started again", read(log)[-1500:])
	if version >= (2, 7) and version_of(linux) >= (2, 7):
		check("aead-epoch" in read(log), name + ": no keys for epochs", read(log)[-1500:])
	end_client(name, client, "openvpn.exe")
	server.end()

def test_ping():
	name = "server gone"
	server = Server(False, "1 6")
	client, log = start_client(server, "windows-driver ovpn-dco")
	check(wait_text(log, "Initialization Sequence Completed", 60, client), name + ": not connected", read(log)[-1500:])
	check(echo(b"abc"), name + ": no answer")
	server.process.kill()
	server.process.wait()
	check(wait_text(log, "restarting", 30, client), name + ": the client doesn't notice", read(log)[-1500:])
	server.start()
	start = time.time()
	while read(log).count("Initialization Sequence Completed") < 2 and time.time() < start + 60:
		time.sleep(0.2)
	check(echo(b"abc"), name + ": there is no new connection", read(log)[-1500:])
	end_client(name, client, "openvpn.exe")
	server.end()

version = version_of(lsw, directory + "\\openvpn.exe")
try:
	for test in tests:
		if test == "tap":
			test_tap()
		elif test == "gui":
			test_gui()
		elif test == "udp":
			test_offload("offload", False, "AES-256-GCM", 12)
		elif test == "tcp":
			test_offload("offload, TCP", True, "AES-128-GCM", 12)
		elif test == "chacha":
			test_offload("offload, ChaCha20", False, "CHACHA20-POLY1305", 0)
		elif test == "ping":
			test_ping()
		else:
			sys.exit(__doc__)
finally:
	web.terminate()
	web.wait()
	if os.environ.get("KEEP"):
		print(work)
	else:
		shutil.rmtree(work, ignore_errors=True)
print("openvpn: %d checks, %d failures" % (checks, failures))
sys.exit(failures != 0)
