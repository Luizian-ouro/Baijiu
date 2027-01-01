#!/usr/bin/env python3
"""WireGuard for Windows itself against the peer of wireguard.py: a tunnel as a service, as administrators set it up,
and one that is started in the program's window, for which its manager has to follow the state of services.

usage: wireguard_app.py lsw 'C:\\Program Files\\WireGuard' [service|window...]

Needs root and an installed WireGuard in the prefix, and a display and xdotool for the window.  The tunnel is in network
namespaces of its own.  On a prefix that is used otherwise, it removes a tunnel with the name lswtest.

Run this in the VM of tests/qemu/run.sh, as root.  WireGuard sets name servers of its adapter, and the installed
bju-net that applies them ignores LSW_NET_* under AT_SECURE: on a host without systemd-resolved or openresolv, the
helper's last resort writes a marked block of the host's /etc/resolv.conf with the servers of the test tunnel.
"""
import base64, os, shutil, socket, subprocess, sys, tempfile, threading, time
import capture, wireguard

NAME = "lswtest"
SIZE = 20000000
checks = failures = 0


def check(ok, what, detail=""):
    global checks, failures
    checks += 1
    if not ok:
        failures += 1
        print("FAIL", what, detail, flush=True)
    return ok


def wait(func, seconds=20):
    end = time.time() + seconds
    while True:
        result = func()
        if result or time.time() > end:
            return result
        time.sleep(0.2)


def run(*args, timeout=60):
    try:
        result = subprocess.run([lsw, *args], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                timeout=timeout)
    except subprocess.TimeoutExpired:
        return None, ""
    return result.returncode, result.stdout.decode(errors="replace").replace("\r", "")


def wireguard_exe(*args, **options):
    return run(directory + "\\wireguard.exe", *args, **options)


def state():
    words = run("sc", "query", "WireGuardTunnel$" + NAME)[1].split("STATE")
    return words[1].split()[2] if len(words) > 1 else ""


def remove(*paths):
    for path in paths:
        if os.path.exists(path):
            os.unlink(path)


def adapters():
    return {name for _, name in socket.if_nameindex() if name.startswith("lsw")}


def config(peer):
    key = lambda k: base64.b64encode(k).decode()
    addresses = [(own, other, prefix) for own, other, prefix in wireguard.INNER if ":" not in own or wireguard.has_ipv6()]
    return """[Interface]
PrivateKey = %s
Address = %s
DNS = %s
MTU = %d

[Peer]
PublicKey = %s
PresharedKey = %s
AllowedIPs = 10.77.0.0/24, fd00:77::/64
Endpoint = %s:%d
PersistentKeepalive = 5
""" % (key(wireguard.raw(peer.other)), ", ".join("%s/%d" % (own, prefix) for own, _, prefix in addresses), addresses[0][1],
       wireguard.MTU, key(wireguard.raw(peer.public)), key(peer.psk), capture.PAIRS[0][1], wireguard.OUTER_PORT)


def echo(address):
    with socket.socket(socket.AF_INET6 if ":" in address else socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.settimeout(1)
        try:
            s.sendto(b"hello", (address, 7))
            return s.recv(100) == b"hello"
        except OSError:
            return False


def transfer(address):
    """as much as SIZE there and back"""
    received = 0
    start = time.time()
    with socket.create_connection((address, 80), timeout=30) as s:
        block = bytes(1 << 16)
        for i in range(0, SIZE, len(block)):
            s.sendall(block[:SIZE - i])
        s.shutdown(socket.SHUT_WR)
        while data := s.recv(1 << 18):
            received += len(data)
    print("%s: %.1f MB/s" % (address, 2 * SIZE / 1e6 / (time.time() - start)), flush=True)
    return received == SIZE + 12


def test_tunnel(what):
    if not check(wait(lambda: state() == "RUNNING", 30), what + ": the service doesn't run", state()):
        return
    for _, address, _ in wireguard.INNER:
        if ":" in address and not wireguard.has_ipv6():
            continue
        check(wait(lambda: echo(address)), "%s: no answer from %s" % (what, address))
        check(transfer(address), "%s: not everything has come back from %s" % (what, address))
    text = run(directory + "\\wg.exe", "show")[1]
    check("interface: " + NAME in text and "latest handshake: " in text and "transfer: " in text, what + ": wg show", text)


def test_service(peer):
    before = adapters()
    path = os.path.join(work, NAME + ".conf")
    with open(path, "w") as f:
        f.write(config(peer))
    check(wireguard_exe("/installtunnelservice", "Z:" + path.replace("/", "\\"))[0] == 0, "service: not installed")
    test_tunnel("service")
    check(len(adapters() - before) == 1, "service: no adapter", adapters())
    check(wireguard_exe("/uninstalltunnelservice", NAME)[0] == 0, "service: not removed")
    check(wait(lambda: not state() and adapters() == before), "service: something is left", (state(), adapters()))


def mouse(window, x, y, *click):
    subprocess.run(["xdotool", "mousemove", "--window", window, str(x), str(y), "click", *click, "1"])


def find_window():
    ids = subprocess.run(["xdotool", "search", "--onlyvisible", "--name", "^WireGuard$"], stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL).stdout.decode().split()
    return ids[0] if ids else ""


def test_window(peer):
    before = adapters()
    folder = os.path.join(prefix, "drive_c", *directory[3:].split("\\"), "Data", "Configurations")
    os.makedirs(folder, exist_ok=True)
    plain = os.path.join(folder, NAME + ".conf")
    hidden = plain + ".dpapi"
    # the manager doesn't replace the configuration of an earlier run
    remove(plain, hidden)
    with open(plain, "w") as f:
        f.write(config(peer))
    wireguard_exe("/installmanagerservice")
    check(wait(lambda: os.path.exists(hidden)), "window: the manager hasn't encrypted the keys", os.listdir(folder))
    # it's only an icon at first; starting the program again opens the window
    wait(lambda: wireguard_exe(timeout=5)[0] == 0 and find_window(), 40)
    window = find_window()
    if check(window, "window: there is none"):
        time.sleep(1)
        # out of the corner, where the notifications are when there's no panel
        subprocess.run(["xdotool", "windowmove", window, "300", "200"])
        time.sleep(1)
        for what in "on", "off":
            # the first tunnel in the list
            mouse(window, 60, 46)
            time.sleep(1)
            mouse(window, 60, 46, "--repeat", "2", "--delay", "60")
            if what == "on":
                test_tunnel("window")
            else:
                check(wait(lambda: not state() and adapters() == before), "window: something is left", (state(), adapters()))
    wireguard_exe("/uninstallmanagerservice")
    if state():
        wireguard_exe("/uninstalltunnelservice", NAME)
    remove(plain, hidden)


if len(sys.argv) < 3:
    sys.exit(__doc__)
lsw, directory = sys.argv[1:3]
prefix = os.environ.get("LSW_PREFIX") or os.path.expanduser("~/.local/share/lsw/prefix")
tests = sys.argv[3:] or ["service"] + ["window"] * bool(os.environ.get("DISPLAY") and shutil.which("xdotool"))
other_side = capture.setup()
wireguard.own_sysfs()
try:
    tun = other_side(wireguard.make_tun)
except OSError as e:
    print("no TUN device: %s" % e)
    sys.exit(77)
peer = wireguard.Peer(other_side(lambda: capture.bound(capture.PAIRS[0][1], wireguard.OUTER_PORT)), tun)
threads = [(peer.serve, ())]
for _, address, _ in wireguard.INNER:
    if ":" in address and not wireguard.has_ipv6():
        continue
    datagrams = other_side(lambda: capture.bound(address, 7))
    streams = other_side(lambda: capture.bound(address, 80, socket.SOCK_STREAM))
    datagrams.settimeout(None)
    streams.settimeout(None)
    streams.listen(5)
    threads += [(wireguard.serve_echo, (datagrams,)), (wireguard.serve_streams, (streams,))]
for func, args in threads:
    threading.Thread(target=func, args=args, daemon=True).start()

subprocess.run([lsw, "kill"], stderr=subprocess.DEVNULL)
# services end with the last program
keep = subprocess.Popen([lsw, "cmd", "/c", "ping -n 600 127.0.0.1 > nul"], stdin=subprocess.DEVNULL,
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
work = tempfile.mkdtemp(prefix="lsw-wireguard-")
try:
    time.sleep(3)
    if state():
        wireguard_exe("/uninstalltunnelservice", NAME)
        wait(lambda: not state())
        time.sleep(1)
        peer.bad = 0
    for test in tests:
        {"service": test_service, "window": test_window}[test](peer)
    check(not peer.bad, "the peer couldn't read everything", peer.bad)
finally:
    subprocess.run([lsw, "kill"], stderr=subprocess.DEVNULL)
    keep.wait()
    shutil.rmtree(work, ignore_errors=True)
print("wireguard: %d checks, %d failures" % (checks, failures))
sys.exit(failures != 0)
