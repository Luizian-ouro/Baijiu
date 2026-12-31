#!/bin/bash
# What lsw-session does: the socket, the clients, EXEC, STOP and the idle end.
# No root and no Wine: a fake wineserver and a fake wine are enough, and the
# prefix is a directory with a drive_c in it.
top=$(cd "$(dirname "$0")/.." && pwd)
bin=${BIN:-$top/build/tools}
session=$bin/lsw-session
lsw=$bin/lsw
status=0
tmp=$(mktemp -d)
pids=()

cleanup()
{
	local p

	for p in "${pids[@]}"; do
		kill "$p" 2>/dev/null
	done
	rm -rf "$tmp"
}
trap cleanup EXIT

check() {	# name command...
	local name=$1 out

	shift
	if out=$("$@" 2>&1); then
		echo "PASS $name"
	else
		echo "FAIL $name"
		echo "$out" | tail -n 20 | sed 's/^/     /'
		status=1
	fi
}

[ -x "$session" ] || { echo "no $session, run make tools" >&2; exit 2; }

export XDG_RUNTIME_DIR=$tmp/run
export LSW_ROOT=$tmp/lsw
export LSW_TEST_LOG=$tmp/log
export LSW_PREFIX=$tmp/prefix
mkdir -p "$XDG_RUNTIME_DIR" "$LSW_ROOT/bin" "$LSW_PREFIX/drive_c"
: > "$LSW_TEST_LOG"
sock=$XDG_RUNTIME_DIR/lsw/prefix.sock

# wineserver -p goes into the background and exits; wine runs services.exe and stays
cat > "$LSW_ROOT/bin/wineserver" <<'EOF'
#!/bin/sh
echo "wineserver $*" >> "$LSW_TEST_LOG"
exit 0
EOF
cat > "$LSW_ROOT/bin/wine" <<'EOF'
#!/bin/sh
if [ -n "$LSW_SESSION_ADDED" ]; then echo "wine $* added" >> "$LSW_TEST_LOG"
else echo "wine $*" >> "$LSW_TEST_LOG"
fi
case $1 in
*services.exe) exec sleep 1000 ;;
esac
exit 0
EOF
chmod 755 "$LSW_ROOT/bin/wineserver" "$LSW_ROOT/bin/wine"

wait_for_line() {	# pattern
	local i

	for i in $(seq 100); do
		grep -q "$1" "$LSW_TEST_LOG" && return 0
		sleep 0.02
	done
	return 1
}

# ask the session something; prints the value of the reply
ask() {	# op
	python3 - "$sock" "$1" <<'PY'
import socket, struct, sys

MSG = struct.Struct("=B3xIQQQ")
s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
s.settimeout(5)
s.connect(sys.argv[1])
s.send(MSG.pack(int(sys.argv[2]), 0, 0, 0, 0))
print(MSG.unpack(s.recv(64)[:32])[2])
PY
}

# The session goes into the background, so its output must not be a pipe that a
# command substitution of the caller waits for.
start() {	# idle timeout
	: > "$tmp/session.err"
	"$session" --prefix "$LSW_PREFIX" --foreground --idle-timeout "$1" \
		</dev/null >/dev/null 2>>"$tmp/session.err" &
	pid=$!
	pids+=("$pid")
	for i in $(seq 100); do
		[ -S "$sock" ] && return 0
		kill -0 "$pid" 2>/dev/null || break
		sleep 0.05
	done
	echo "the session did not make $sock" >&2
	cat "$tmp/session.err" >&2
	return 1
}

stop() {	# pid
	local i

	ask 4 >/dev/null
	for i in $(seq 100); do
		kill -0 "$1" 2>/dev/null || return 0
		sleep 0.05
	done
	return 1
}

start 600
check "the session starts" test -S "$sock"
check "the pid file is there" test -s "$XDG_RUNTIME_DIR/lsw/prefix.pid"
check "wineserver was started" wait_for_line '^wineserver -p$'
check "services.exe was started" wait_for_line 'services.exe'
check "services.exe stays" pgrep -P "$pid" >/dev/null
check "the socket is private" test "$(stat -c %a "$sock")" = 600
check "ping without clients" test "$(ask 1)" = 0

# the session notices a client that has gone away a moment later
wait_count() {	# N
	local i

	for i in $(seq 100); do
		[ "$(ask 1)" = "$1" ] && return 0
		sleep 0.02
	done
	return 1
}

python3 - "$sock" <<'PY' || status=1
import os, socket, struct, sys, time

MSG = struct.Struct("=B3xIQQQ")
PING, ADD, DEL, STOP, EXEC = 1, 2, 3, 4, 5
sock = sys.argv[1]
failures = 0


def check(cond, text):
	global failures

	print(("PASS " if cond else "FAIL ") + text)
	if not cond:
		failures += 1


def connect():
	s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
	s.settimeout(5)
	s.connect(sock)
	return s


def ask(s, op, flags=0, value=0, arg=(0, 0), payload=b"", fds=()):
	s.sendmsg([MSG.pack(op, flags, value, arg[0], arg[1]) + payload],
		  [(socket.SOL_SOCKET, socket.SCM_RIGHTS, struct.pack("=3i", *fds))] if fds else [])
	return MSG.unpack(s.recv(64)[:32])[2]


s = connect()
a, b = connect(), connect()
check(ask(a, ADD) == 1, "one client")
check(ask(b, ADD) == 2, "two clients")
check(ask(b, ADD) == 2, "the same client twice is still one")
def wait_count(s, want):
	for _ in range(100):
		if ask(s, PING) == want:
			return True
		time.sleep(0.02)
	return False


a.close()
check(wait_count(b, 1), "a client that goes away is not counted")

c = connect()
c.send(b"short")
try:
	check(c.recv(32) == b"", "a short frame closes the connection")
except OSError:
	check(True, "a short frame closes the connection")
check(ask(b, PING) == 1, "the session is still there")

d = connect()
check(ask(d, 99) == 0, "an unknown operation is answered with 0")
check(ask(d, PING) == 1, "and the connection stays")

read_fd, write_fd = os.pipe()
null = os.open("/dev/null", os.O_RDONLY)
args = [b"/bin/echo", b"hi"]
payload = b"".join(a + b"\0" for a in args)
check(ask(s, EXEC, 1, 0, (len(args), len(payload)), payload, (null, write_fd, write_fd)) == 0,
      "exec of /bin/echo succeeds")
os.close(write_fd)
check(os.read(read_fd, 16) == b"hi\n", "its output comes out of the descriptors")
os.close(read_fd)
os.close(null)

e = connect()
e.send(MSG.pack(EXEC, 0, 0, 1, 5) + b"/bin\0")
try:
	check(e.recv(32) == b"", "exec without descriptors closes the connection")
except OSError:
	check(True, "exec without descriptors closes the connection")

for f in b, d, s:
	f.close()
sys.exit(1 if failures else 0)
PY

# the launcher joins the session, unless it is told not to
: > "$LSW_TEST_LOG"
check "LSW_SESSION=0 runs standalone" env LSW_SESSION=0 "$lsw" --exe prog
check "and does not join" wait_count 0
check "the program ran" wait_for_line '^wine prog$'
check "the launcher joins" "$lsw" --exe prog
check "the program knows" wait_for_line '^wine prog added$'
check "the launcher holds nothing open" wait_count 0

# and everything ends when it is told to
pid=$pid
check "stop" stop "$pid"
wait "$pid"
check "the session exited with 0" test $? = 0
check "the socket is gone" test ! -e "$sock"
check "the pid file is gone" test ! -e "$XDG_RUNTIME_DIR/lsw/prefix.pid"

# nothing that uses the prefix: it ends by itself
start 1
check "a session with an idle timeout" test -S "$sock"
for i in $(seq 60); do
	kill -0 "$pid" 2>/dev/null || break
	sleep 0.05
done
check "the idle timeout ends it" test "$(kill -0 "$pid" 2>/dev/null; echo $?)" = 1
wait "$pid"
check "with 0" test $? = 0
check "and the socket is gone" test ! -e "$sock"

# a task of the Task Scheduler keeps the prefix up
taskdir=$LSW_PREFIX/drive_c/windows/system32/tasks/LswTest
mkdir -p "$taskdir"
printf '<Task version="1.2"/>\n' > "$taskdir/session"
start 1
check "a session with a task" test -S "$sock"
sleep 2
check "a task keeps it up" kill -0 "$pid"
stop "$pid"
wait "$pid"
check "and stops with the session" test $? = 0
rm -rf "$LSW_PREFIX/drive_c/windows/system32/tasks/LswTest"
start 1
for i in $(seq 60); do
	kill -0 "$pid" 2>/dev/null || break
	sleep 0.05
done
check "without a task the idle timeout ends it" test "$(kill -0 "$pid" 2>/dev/null; echo $?)" = 1
wait "$pid"
check "with 0 after the task is gone" test $? = 0

check "the signal ends it" sh -c '"$1" --prefix "$2" --foreground >/dev/null 2>&1 & p=$!;
	for i in $(seq 100); do [ -S "$3" ] && break; sleep 0.05; done;
	kill $p; wait $p; [ $? = 0 ] && [ ! -e "$3" ]' sh "$session" "$LSW_PREFIX" "$sock"

# the boot command of the prefix runs when the session starts
printf '[session]\nboot_command = echo booted\n' > "$LSW_PREFIX/lsw.conf"
start 600
check "the boot command runs" wait_for_line '^wine cmd /c echo booted$'
stop "$pid"
wait "$pid" 2>/dev/null
rm -f "$LSW_PREFIX/lsw.conf"

exit $status
