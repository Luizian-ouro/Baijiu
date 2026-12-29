#!/usr/bin/env python3
"""OpenVPN of today against OpenVPN for Linux: a TLS tunnel over the TAP driver, and one over Wintun that the GUI
starts with the help of OpenVPN's service.

usage: openvpn_tls.py lsw directory-of-openvpn.exe linux-openvpn

Needs root, openssl and an installed OpenVPN in the prefix.  The server runs in a network namespace of its own; all
that comes out of it is the encrypted connection.
"""
import fcntl, hashlib, os, shutil, socket, struct, subprocess, sys, tempfile, threading, time

if len(sys.argv) != 4:
	sys.exit(__doc__)
lsw, directory, linux = sys.argv[1:]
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
proto udp4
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
keepalive 5 30
verb 3
"""
SIZE = 5000000

make_keys()
write("server.conf", SERVER)
data = os.urandom(1 << 16) * (SIZE // (1 << 16) + 1)
with open(os.path.join(work, "big"), "wb") as f:
	f.write(data[:SIZE])
digest = hashlib.sha256(data[:SIZE]).hexdigest()

loopback_up()
own = os.open("/proc/self/ns/net", os.O_RDONLY)
near = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
near.bind(("127.0.0.1", 0))
os.unshare(os.CLONE_NEWNET)
loopback_up()
# one for each connection: the server takes two clients at one address for the same one, which costs time
fars = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(2)]
for s in fars:
	s.connect(("127.0.0.1", 1194))
log = open(os.path.join(work, "server.log"), "w")
server = subprocess.Popen([linux, "--config", "server.conf"], cwd=work, stdout=log, stderr=subprocess.STDOUT)
web = subprocess.Popen([sys.executable, "-I", "-m", "http.server", "8000", "--bind", "0.0.0.0", "--directory", work],
	stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
echo_socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
echo_socket.bind(("0.0.0.0", 7))
os.setns(own)

client_address = None
connection = 0
def from_client():
	global client_address
	while True:
		try:
			packet, client_address = near.recvfrom(65536)
			fars[connection].send(packet)
		except OSError:
			time.sleep(0.1)

def to_client(index):
	while True:
		try:
			packet = fars[index].recv(65536)
			if client_address and index == connection:
				near.sendto(packet, client_address)
		except OSError:
			time.sleep(0.1)

def answer():
	while True:
		packet, sender = echo_socket.recvfrom(65536)
		echo_socket.sendto(packet.upper(), sender)

for f, args in (from_client, ()), (to_client, (0,)), (to_client, (1,)), (answer, ()):
	threading.Thread(target=f, args=args, daemon=True).start()

def config(*options):
	text = "client\ndev tun\nproto udp4\nremote 127.0.0.1 %d\nnobind\nremote-cert-tls server\npersist-tun\nverb 4\n" % near.getsockname()[1]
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

def test_tunnel(name, process, log, program, *needed):
	start = time.time()
	text = ""
	while "Initialization Sequence Completed" not in text and time.time() < start + 180 and process.poll() is None:
		time.sleep(0.3)
		text = read(log)
	connected = "Initialization Sequence Completed" in text
	check(connected, name + ": not connected", text[-1500:])
	if connected:
		print("     %s: connected after %.1f s" % (name, time.time() - start), flush=True)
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
	run("taskkill", "/im", program, "/f")
	run("taskkill", "/im", "openvpn.exe", "/f")
	try:
		process.wait(30)
	except subprocess.TimeoutExpired:
		check(False, name + ": the program doesn't end")
		process.kill()
	time.sleep(1)
	check(not echo(b"abc"), name + ": there is still a tunnel")

try:
	write("client.ovpn", config())
	path = os.path.join(work, "client.log")
	with open(path, "w") as log:
		client = subprocess.Popen([lsw, directory + "\\openvpn.exe", "--config", "Z:" + work.replace("/", "\\") + "\\client.ovpn"],
			stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
	test_tunnel("TAP", client, path, "openvpn.exe", "tap-windows6 device")

	connection = 1
	users = os.path.join(prefix, "drive_c", "users")
	user = os.path.join(users, next(n for n in sorted(os.listdir(users)) if n.lower() not in ("public", "default", "all users")))
	for name in "config", "log":
		os.makedirs(os.path.join(user, "OpenVPN", name), exist_ok=True)
	path = os.path.join(user, "OpenVPN", "config", "lswtest.ovpn")
	with open(path, "w") as f:
		f.write(config("windows-driver wintun"))
	os.chmod(path, 0o600)
	path = os.path.join(user, "OpenVPN", "log", "lswtest.log")
	open(path, "w").close()
	# it asks before it ends if there is a connection
	client = subprocess.Popen([lsw, directory + "\\openvpn-gui.exe", "--connect", "lswtest.ovpn"], stdin=subprocess.DEVNULL,
		stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	test_tunnel("GUI, service and Wintun", client, path, "openvpn-gui.exe", "Ring buffers registered via service",
		"DNS domain set using service")
	for name in "config/lswtest.ovpn", "log/lswtest.log":
		os.remove(os.path.join(user, "OpenVPN", name))
finally:
	server.terminate()
	web.terminate()
	server.wait()
	web.wait()
	shutil.rmtree(work, ignore_errors=True)
print("openvpn: %d checks, %d failures" % (checks, failures))
sys.exit(failures != 0)
