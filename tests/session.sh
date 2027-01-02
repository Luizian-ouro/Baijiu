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
start_env=()
fallback=/tmp/lsw-$(id -u)
fallback_made=0

cleanup()
{
	local p

	for p in "${pids[@]}"; do
		kill "$p" 2>/dev/null
	done
	if [ "$fallback_made" = 1 ]; then
		rm -rf "$fallback"
	fi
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
logfile=$XDG_RUNTIME_DIR/lsw/prefix.log

# wineserver -p goes into the background and exits; wine runs services.exe and stays
cat > "$LSW_ROOT/bin/wineserver" <<'EOF'
#!/bin/sh
echo "wineserver $*" >> "$LSW_TEST_LOG"
exit 0
EOF
cat > "$LSW_ROOT/bin/wineboot" <<'EOF'
#!/bin/sh
echo "wineboot $*" >> "$LSW_TEST_LOG"
sleep 0.6
mkdir -p "$WINEPREFIX/drive_c"
exit 0
EOF
cat > "$LSW_ROOT/bin/wine" <<'EOF'
#!/bin/sh
if [ -n "$LSW_SESSION_ADDED" ]; then echo "wine $* added" >> "$LSW_TEST_LOG"
else echo "wine $*" >> "$LSW_TEST_LOG"
fi
case $1 in
*services.exe)
	echo "services-stdout"
	echo "services-stderr" >&2
	if [ -e "$WINEPREFIX/winedevice-child" ]; then
		bash -c 'echo winedevice-stdout; echo winedevice-stderr >&2; exec -a "$1" sleep 1000' _ 'C:\windows\system32\winedevice.exe' &
		child=$!
		trap 'kill "$child" 2>/dev/null; wait "$child" 2>/dev/null; exit 0' TERM INT
		while kill -0 "$child" 2>/dev/null; do sleep 0.1; done
		exit 0
	fi
	exec sleep 1000 ;;
cmd)
	case $3 in
	spam|spam-no-newline|spam-last-byte-nl|spam-long-line|spam-partial-last)
		python3 - "$3" <<'PY' >&2
import sys

mode = sys.argv[1]
if mode == "spam":
    sys.stderr.write("early-marker\n")
    for i in range(6000):
        sys.stderr.write("line %05d %s\n" % (i, "z" * 60))
    sys.stderr.write("RECENT-TAIL-LINE\n")
elif mode == "spam-no-newline":
    sys.stderr.write("N" * 300000)
elif mode == "spam-last-byte-nl":
    sys.stderr.write("L" * 300000 + "\n")
elif mode == "spam-long-line":
    sys.stderr.write("P" * 300000 + "\nAFTER-LONG-LINE\n")
elif mode == "spam-partial-last":
    sys.stderr.write("Q" * 300000 + "\nPARTIAL-TAIL")
PY
		echo "$3 done" >> "$LSW_TEST_LOG"
		;;
	esac
	;;
esac
exit 0
EOF
chmod 755 "$LSW_ROOT/bin/wineserver" "$LSW_ROOT/bin/wine" "$LSW_ROOT/bin/wineboot"

wait_for_file() {	# file pattern
	local i

	for i in $(seq 200); do
		grep -q "$2" "$1" && return 0
		sleep 0.02
	done
	return 1
}

wait_for_line() {	# pattern
	wait_for_file "$LSW_TEST_LOG" "$1"
}

wait_for_count() {	# file pattern count
	local i

	for i in $(seq 200); do
		[ "$(grep -c "$2" "$1" 2>/dev/null || true)" -ge "$3" ] && return 0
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
	env "${start_env[@]}" "$session" --prefix "$LSW_PREFIX" --foreground --idle-timeout "$1" \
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

touch "$LSW_PREFIX/winedevice-child"
start 600
check "the session starts" test -S "$sock"
check "the pid file is there" test -s "$XDG_RUNTIME_DIR/lsw/prefix.pid"
check "wineserver was started" wait_for_line '^wineserver -p$'
check "services.exe was started" wait_for_line 'services.exe'
check "services.exe stays" pgrep -P "$pid" >/dev/null
check "the socket is private" test "$(stat -c %a "$sock")" = 600
check "ping without clients" test "$(ask 1)" = 0

# the driver host output goes to the prefix's session log, with markers
check "the session has a log" test -s "$logfile"
check "the log is private" test "$(stat -c %a "$logfile")" = 600
check "the log begins with a timestamped session marker" \
	sh -c 'head -n 1 "$1" | grep -Eq "^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:.]+Z \[lsw-session\] session start"' sh "$logfile"
check "the session start marker names the session pid" \
	sh -c 'head -n 1 "$1" | grep -qF "session start for $2 (pid $3)"' sh "$logfile" "$LSW_PREFIX" "$pid"
check "services.exe start is marked" wait_for_file "$logfile" "services.exe started (pid "
check "services.exe stdout is captured" wait_for_file "$logfile" '^services-stdout$'
check "services.exe stderr is captured" wait_for_file "$logfile" '^services-stderr$'
check "a child of services inherits the log (stdout)" wait_for_file "$logfile" '^winedevice-stdout$'
check "a child of services inherits the log (stderr)" wait_for_file "$logfile" '^winedevice-stderr$'
check "that driver host is marked" sh -c 'grep -q "driver host started.*winedevice.exe" "$1"' sh "$logfile"
rm -f "$LSW_PREFIX/winedevice-child"
WINEPREFIX=$LSW_PREFIX bash -c 'exec -a "C:\\windows\\system32\\winedevice.exe" sleep 1000' &
host_pid=$!
pids+=("$host_pid")
check "a driver host start is marked" wait_for_file "$logfile" "driver host started (pid $host_pid"
kill "$host_pid"
wait "$host_pid" 2>/dev/null
check "a driver host end is marked" wait_for_file "$logfile" "driver host ended (pid $host_pid)"
cp "$logfile" "$tmp/log.before"
check "a second session is refused" sh -c '"$1" --prefix "$2" --foreground >/dev/null 2>&1; [ $? = 2 ]' sh "$session" "$LSW_PREFIX"
check "and leaves the running log alone" cmp -s "$logfile" "$tmp/log.before"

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
check "a program's output stays on its descriptors" sh -c '! grep -qx hi "$1"' sh "$logfile"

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
check "the log has a stop marker" wait_for_file "$logfile" 'session stop'

# nothing that uses the prefix: it ends by itself
start 1
check "a session with an idle timeout" test -S "$sock"
check "the previous log is rotated aside" test -s "$logfile.1"
check "and it holds the stopped session" sh -c 'grep -q "session stop" "$1"' sh "$logfile.1"
check "the new log starts fresh" sh -c 'grep -q "session start" "$1" && ! grep -q "session stop" "$1"' sh "$logfile"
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

# a helper that writes a lot is truncated deterministically, keeping the
# latest complete lines and a marker that counts the kept bytes
rm -f "$LSW_PREFIX/winedevice-child"
printf '[session]\nboot_command = spam\n' > "$LSW_PREFIX/lsw.conf"
start 600
check "the writer finished before truncation" wait_for_line '^spam done$'
# wake the session's poll so it bounds the log now instead of after its 1 s timeout
ask 1 >/dev/null
check "large host output is truncated" wait_for_file "$logfile" "log truncated"
check "large output keeps its recent tail" wait_for_file "$logfile" '^RECENT-TAIL-LINE$'
check "the log stays bounded" sh -c '[ "$(stat -c %s "$1")" -le 262144 ]' sh "$logfile"
cat > "$tmp/check_truncation.py" <<'PY'
import re, sys

data = open(sys.argv[1], "rb").read()
nl = data.index(b"\n") + 1
marker = data[:nl].decode("utf-8")
m = re.match(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z \[lsw-session\] "
             r"log truncated, kept its last (\d+) bytes\n$", marker)
assert m, marker
n = int(m.group(1))
assert 60000 < n <= 65536, n
tail = data[nl:]
assert len(tail) == n, (len(tail), n, marker)
assert len(data) == nl + n, (len(data), nl, n)
assert tail.endswith(b"RECENT-TAIL-LINE\n"), tail[-100:]
assert b"early-marker" not in data
lines = tail.decode("utf-8").splitlines(keepends=True)
assert lines[-1] == "RECENT-TAIL-LINE\n"
for line in lines[:-1]:
    assert re.match(r"^line \d{5} z{60}\n$", line), line[:100]
assert int(lines[0].split()[1]) > 0, lines[0]
PY
check "the truncated log keeps the latest complete tail with an exact marker" \
	python3 "$tmp/check_truncation.py" "$logfile"
stop "$pid"
wait "$pid" 2>/dev/null

# edge cases of the 64 KiB window: exact byte counts (this also catches the
# marker allocation overflow when a window has no complete line)
cat > "$tmp/check_bound_edge.py" <<'PY'
import re, sys

mode, path = sys.argv[1:3]
data = open(path, "rb").read()
nl = data.index(b"\n") + 1
marker = data[:nl].decode("utf-8")
m = re.match(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z \[lsw-session\] "
             r"log truncated, kept its last (\d+) bytes\n$", marker)
assert m, marker
n = int(m.group(1))
tail = data[nl:]
assert len(tail) == n, (len(tail), n, marker)
assert len(data) == nl + n, (len(data), nl, n)
if mode == "spam-no-newline":
    assert n == 65536, n
    assert tail == b"N" * 65536, (n, tail[:20], tail[-20:])
elif mode == "spam-last-byte-nl":
    assert n == 65536, n
    assert tail == b"L" * 65535 + b"\n", (n, tail[:20], tail[-20:])
elif mode == "spam-long-line":
    assert n == 16, n
    assert tail == b"AFTER-LONG-LINE\n", tail
elif mode == "spam-partial-last":
    assert n == 12, n
    assert tail == b"PARTIAL-TAIL", tail
else:
    raise AssertionError(mode)
PY
for mode in spam-no-newline spam-last-byte-nl spam-long-line spam-partial-last; do
	printf '[session]\nboot_command = %s\n' "$mode" > "$LSW_PREFIX/lsw.conf"
	start 600
	check "$mode writer finished" wait_for_line "^$mode done$"
	ask 1 >/dev/null
	check "$mode log is truncated" wait_for_file "$logfile" "log truncated"
	check "$mode keeps the exact documented tail" \
		python3 "$tmp/check_bound_edge.py" "$mode" "$logfile"
	stop "$pid"
	wait "$pid" 2>/dev/null
done
rm -f "$LSW_PREFIX/lsw.conf"

# The session bounds the log while it waits for a synchronous EXEC program.
start 600
check "exec bound session starts" test -S "$sock"
cat > "$tmp/exec_bound.py" <<'PY'
import os, socket, struct, sys

MSG = struct.Struct("=B3xIQQQ")
sock, path = sys.argv[1:3]
s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
s.settimeout(10)
s.connect(sock)
fd = os.open(path, os.O_WRONLY | os.O_APPEND)
null = os.open("/dev/null", os.O_RDONLY)
prog = b"python3 -c 'import sys,time; sys.stderr.write(\"exec-spam\" + \"Z\" * 300000 + \"\\n\"); sys.stderr.flush(); time.sleep(2.0)'"
args = [b"/bin/sh", b"-c", prog]
payload = b"".join(a + b"\0" for a in args)
s.sendmsg([MSG.pack(5, 1, 0, len(args), len(payload)) + payload],
          [(socket.SOL_SOCKET, socket.SCM_RIGHTS, struct.pack("=3i", null, fd, fd))])
reply = s.recv(64)
assert reply, "no reply from EXEC"
status = MSG.unpack(reply[:32])[2]
assert status == 0, status
PY
python3 "$tmp/exec_bound.py" "$sock" "$logfile" > "$tmp/exec_bound.out" 2>&1 &
exec_wait=$!
check "the EXEC test client started" kill -0 "$exec_wait"
check "the log is bounded during a synchronous EXEC wait" wait_for_file "$logfile" "log truncated"
check "the EXEC client is still waiting" kill -0 "$exec_wait"
wait "$exec_wait"
exec_rc=$?
check "the bounded EXEC finishes" test "$exec_rc" = 0
check "the log stays bounded after the EXEC returns" \
	sh -c '[ "$(stat -c %s "$1")" -le 262144 ] && grep -q "log truncated" "$1"' sh "$logfile"
stop "$pid"
wait "$pid" 2>/dev/null

# A rewrite that fails part-way keeps the old log: the log rewrite saves the
# bytes it will overwrite and restores them when the write or the truncation
# fails.  An LD_PRELOAD shim fails the rewrite once (after a partial pwrite or
# at ftruncate) while a trigger file exists; the same inode stays in place.
cat > "$tmp/logfail.c" <<'EOF'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static ssize_t (*real_pwrite)(int, const void *, size_t, off_t);
static int (*real_ftruncate)(int, off_t);
static int write_phase, failed_once;

static int active(void)
{
	const char *t = getenv("LSW_TEST_LOG_TRIGGER");

	return t && *t && access(t, F_OK) == 0;
}

static const char *mode(void)
{
	const char *m = getenv("LSW_TEST_LOG_FAIL");

	return m ? m : "";
}

static void mark_done(void)
{
	const char *d = getenv("LSW_TEST_LOG_DONE");

	if (d && *d) {
		int fd = open(d, O_WRONLY | O_CREAT | O_TRUNC, 0600);

		if (fd >= 0)
			close(fd);
	}
}

static int new_content(const char *buf, size_t len)
{
	static const char marker[] = "log truncated";
	size_t n = len < 256 ? len : 256;

	return n >= sizeof(marker) - 1 && memmem(buf, n, marker, sizeof(marker) - 1);
}

ssize_t pwrite(int fd, const void *buf, size_t len, off_t off)
{
	if (!real_pwrite)
		real_pwrite = dlsym(RTLD_NEXT, "pwrite");
	if (active() && (write_phase == 1 || new_content(buf, len))) {
		if (!strcmp(mode(), "write")) {
			if (!failed_once) {
				if (write_phase == 0 && len > 1) {
					ssize_t n = real_pwrite(fd, buf, len / 2, off);

					if (n > 0) {
						write_phase = 1;
						return n;
					}
				} else if (write_phase == 1) {
					write_phase = 2;
					failed_once = 1;
					mark_done();
					errno = EIO;
					return -1;
				}
			}
			errno = EIO;
			return -1;
		}
		if (!strcmp(mode(), "truncate")) {
			if (!failed_once)
				return real_pwrite(fd, buf, len, off);
			errno = EIO;
			return -1;
		}
	}
	return real_pwrite(fd, buf, len, off);
}

int ftruncate(int fd, off_t len)
{
	struct stat st;

	if (!real_ftruncate)
		real_ftruncate = dlsym(RTLD_NEXT, "ftruncate");
	if (active() && !strcmp(mode(), "truncate") && !failed_once &&
	    !fstat(fd, &st) && len < st.st_size) {
		failed_once = 1;
		mark_done();
		errno = EIO;
		return -1;
	}
	return real_ftruncate(fd, len);
}
EOF
if ${CC:-cc} -shared -fPIC -O2 -Wall -o "$tmp/logfail.so" "$tmp/logfail.c" -ldl 2>"$tmp/logfail.cc.err"; then
	for failmode in write truncate; do
		printf '[session]\nboot_command = spam\n' > "$LSW_PREFIX/lsw.conf"
		: > "$LSW_TEST_LOG"
		trig=$tmp/trig.$failmode
		donef=$tmp/done.$failmode
		rm -f "$trig" "$donef"
		start_env=(LD_PRELOAD="$tmp/logfail.so" LSW_TEST_LOG_FAIL="$failmode" \
			LSW_TEST_LOG_TRIGGER="$trig" LSW_TEST_LOG_DONE="$donef")
		start 600
		check "$failmode failure session starts" test -S "$sock"
		check "$failmode writer finished" wait_for_line '^spam done$'
		cp "$logfile" "$tmp/log.before.$failmode"
		check "$failmode log is over the cap before the rewrite" \
			sh -c '[ "$(stat -c %s "$1")" -gt 262144 ]' sh "$logfile"
		: > "$trig"
		ask 1 >/dev/null
		if [ "$failmode" = write ]; then
			want_err="cannot rewrite the truncated session log; restored its old contents"
		else
			want_err="cannot truncate the session log; restored its old contents"
		fi
		check "$failmode failure is reported after restoring the old log" \
			wait_for_file "$tmp/session.err" "$want_err"
		check "$failmode failure was injected once" test -e "$donef"
		check "$failmode failed rewrite leaves the old log byte for byte" \
			cmp -s "$logfile" "$tmp/log.before.$failmode"
		check "$failmode failed rewrite leaves no truncation marker" \
			sh -c '! grep -q "log truncated" "$1"' sh "$logfile"
		rm -f "$trig"
		ask 1 >/dev/null
		check "$failmode the next rewrite succeeds" \
			sh -c 'for i in $(seq 100); do
				if grep -q "log truncated" "$1"; then exit 0; fi
				sleep 0.02
			done
			exit 1' sh "$logfile"
		check "$failmode log is bounded after the retry" \
			sh -c '[ "$(stat -c %s "$1")" -le 262144 ]' sh "$logfile"
		stop "$pid"
		wait "$pid" 2>/dev/null
	done
	start_env=()
else
	echo "SKIP log failure injection checks: could not compile the shim"
	cat "$tmp/logfail.cc.err" >&2
	start_env=()
fi
rm -f "$LSW_PREFIX/lsw.conf"

# unsafe runtime directories and logs are refused or replaced safely
bad_run=$tmp/bad-run
mkdir -p "$bad_run/lsw"
chmod 777 "$bad_run/lsw"
check "a runtime dir with unsafe mode is refused" \
	sh -c 'timeout 5 env XDG_RUNTIME_DIR=$1 "$2" --prefix "$3" --foreground >/dev/null 2>&1; [ $? = 3 ]' \
	sh "$bad_run" "$session" "$LSW_PREFIX"
check "and no log is created there" test ! -e "$bad_run/lsw/prefix.log"
bad_link=$tmp/bad-link-run
mkdir -p "$bad_link" "$tmp/bad-target"
ln -s "$tmp/bad-target" "$bad_link/lsw"
check "a symlinked runtime dir is refused" \
	sh -c 'timeout 5 env XDG_RUNTIME_DIR=$1 "$2" --prefix "$3" --foreground >/dev/null 2>&1; [ $? = 3 ]' \
	sh "$bad_link" "$session" "$LSW_PREFIX"
check "and nothing is made through it" test ! -e "$tmp/bad-target/prefix.log"

rm -rf "$logfile.1" "$logfile"
mkdir -p "$logfile.1"
printf 'keep\n' > "$logfile.1/marker"
printf 'DO NOT TOUCH\n' > "$tmp/victim"
ln -s "$tmp/victim" "$logfile"
check "blocked log rotation fails the session" \
	sh -c 'timeout 5 "$1" --prefix "$2" --foreground >/dev/null 2>&1; [ $? = 3 ]' sh "$session" "$LSW_PREFIX"
check "and the victim is untouched" test "$(cat "$tmp/victim")" = "DO NOT TOUCH"
check "the blocked rotation is left in place" test -d "$logfile.1"
check "and the symlink is left alone" test -L "$logfile"
rm -rf "$logfile.1" "$logfile"

printf 'VICTIM2\n' > "$tmp/victim2"
ln -s "$tmp/victim2" "$logfile"
start 600
check "a symlinked log is replaced by a private regular file" \
	sh -c '[ -f "$1" ] && [ ! -L "$1" ] && [ "$(stat -c %a "$1")" = 600 ]' sh "$logfile"
check "and its target is untouched" test "$(cat "$tmp/victim2")" = "VICTIM2"
check "the new log is real" wait_for_file "$logfile" "session start"
stop "$pid"
wait "$pid" 2>/dev/null

rm -f "$logfile" "$logfile.1"
mkfifo "$logfile"
start 600
check "a FIFO log is replaced by a private regular file" \
	sh -c '[ -f "$1" ] && [ ! -p "$1" ] && [ "$(stat -c %a "$1")" = 600 ]' sh "$logfile"
check "the session writes to it" wait_for_file "$logfile" "session start"
stop "$pid"
wait "$pid" 2>/dev/null

# session proc scanning honors LSW_PROC_ROOT, matches the exact basename and
# sanitizes newlines in the argv it writes to the log
scan_proc=$tmp/scan-proc
mkdir -p "$scan_proc/5001" "$scan_proc/5002"
printf 'C:\\windows\\system32\\winedevice.exe\0bad\nline\0' > "$scan_proc/5001/cmdline"
printf 'WINEPREFIX=%s\0' "$LSW_PREFIX" > "$scan_proc/5001/environ"
printf 'C:\\windows\\system32\\notwinedevice.exe\0' > "$scan_proc/5002/cmdline"
printf 'WINEPREFIX=%s\0' "$LSW_PREFIX" > "$scan_proc/5002/environ"
LSW_PROC_ROOT=$scan_proc "$session" --prefix "$LSW_PREFIX" --foreground --idle-timeout 600 \
	</dev/null >/dev/null 2>"$tmp/scan.err" &
pid=$!
pids+=("$pid")
for i in $(seq 100); do
	[ -S "$sock" ] && break
	kill -0 "$pid" 2>/dev/null || break
	sleep 0.05
done
check "a session with LSW_PROC_ROOT starts" test -S "$sock"
check "a fake driver host is marked" wait_for_file "$logfile" "driver host started (pid 5001"
check "its argv newline is sanitized in the log" \
	sh -c 'grep -qF "driver host started (pid 5001): C:\\windows\\system32\\winedevice.exe bad?line" "$1" && ! grep -qx "line" "$1"' sh "$logfile"
sleep 0.7
check "a notwinedevice.exe suffix is not a driver host" \
	sh -c '! grep -q "driver host started (pid 5002" "$1"' sh "$logfile"
stop "$pid"
wait "$pid" 2>/dev/null

# two simultaneous starts: one wins the lock and the log, the other leaves 2
race_pref=$tmp/raceprefix
mkdir -p "$race_pref"
race_log=$XDG_RUNTIME_DIR/lsw/raceprefix.log
"$session" --prefix "$race_pref" --foreground --idle-timeout 600 >/dev/null 2>"$tmp/race1.err" &
rp1=$!
"$session" --prefix "$race_pref" --foreground --idle-timeout 600 >/dev/null 2>"$tmp/race2.err" &
rp2=$!
pids+=("$rp1" "$rp2")
loser=0
winner=0
for i in $(seq 100); do
	if ! kill -0 "$rp1" 2>/dev/null; then
		wait "$rp1"; loser=$?
		winner=$rp2
		break
	fi
	if ! kill -0 "$rp2" 2>/dev/null; then
		wait "$rp2"; loser=$?
		winner=$rp1
		break
	fi
	sleep 0.02
done
check "one concurrent start loses with status 2" test "$loser" = 2
for i in $(seq 100); do
	[ -S "$XDG_RUNTIME_DIR/lsw/raceprefix.sock" ] && break
	sleep 0.05
done
check "the other session reaches its socket" test -S "$XDG_RUNTIME_DIR/lsw/raceprefix.sock"
check "the loser did not open or rotate the log" test ! -e "$race_log.1"
check "the winning session wrote one log header" \
	sh -c '[ "$(grep -c "session start" "$1")" = 1 ]' sh "$race_log"
kill "$winner" 2>/dev/null
for i in $(seq 100); do
	kill -0 "$winner" 2>/dev/null || break
	sleep 0.05
done
wait "$winner" 2>/dev/null
check "the winning session stops" test "$(kill -0 "$winner" 2>/dev/null; echo $?)" = 1

# services.exe is restarted three times, with markers, and then left stopped
start 600
check "services start is marked once" wait_for_count "$logfile" "services.exe started (pid " 1
for n in 1 2 3; do
	spid=$(sed -n 's/.*services.exe started (pid \([0-9][0-9]*\)).*/\1/p' "$logfile" | tail -n 1)
	kill "$spid"
	check "services restart $n is marked" wait_for_file "$logfile" \
		"services.exe stopped, starting it again in 1000 ms (restart $n)"
	check "services starts again after $n" wait_for_count "$logfile" \
		"services.exe started (pid " "$((n + 1))"
done
spid=$(sed -n 's/.*services.exe started (pid \([0-9][0-9]*\)).*/\1/p' "$logfile" | tail -n 1)
kill "$spid"
check "services stops being restarted after 3" wait_for_file "$logfile" \
	"services.exe has stopped 3 times, not starting it again"
sleep 1.2
check "and is not started a fifth time" \
	sh -c '[ "$(grep -c "services.exe started (pid " "$1")" = 4 ]' sh "$logfile"
stop "$pid"
wait "$pid" 2>/dev/null

# in the background the session start marker names the daemon in the pid file
"$session" --prefix "$LSW_PREFIX" --idle-timeout 600 </dev/null >/dev/null 2>"$tmp/bg.err" &
starter=$!
wait "$starter"
bg_status=$?
check "a background start returns 0 once its socket is ready" test "$bg_status" = 0
daemon=$(cat "$XDG_RUNTIME_DIR/lsw/prefix.pid")
pids+=("$daemon")
check "the pid file names a process other than the starter" test "$daemon" != "$starter"
check "the background start marker names the daemon pid" \
	sh -c 'head -n 1 "$1" | grep -qF "session start for $2 (pid $3)"' sh "$logfile" "$LSW_PREFIX" "$daemon"
check "the background session has its socket" test -S "$sock"
stop "$daemon"
check "the background session stops" test "$(kill -0 "$daemon" 2>/dev/null; echo $?)" = 1

# the /tmp/lsw-<uid> fallback is validated the same way (only when absent, so
# a live session of the user outside the tests is never touched)
if [ -e "$fallback" ] || [ -L "$fallback" ]; then
	echo "SKIP /tmp fallback checks: $fallback already exists"
else
	fallback_made=1
	btarget=$tmp/fallback-target
	mkdir -p "$btarget"
	mkdir "$fallback"
	chmod 777 "$fallback"
	check "a /tmp fallback dir with unsafe mode is refused" \
		sh -c 'timeout 5 env -u XDG_RUNTIME_DIR "$1" --prefix "$2" --foreground >/dev/null 2>&1; [ $? = 3 ]' \
		sh "$session" "$LSW_PREFIX"
	check "and no child is created in it" test ! -e "$fallback/lsw"
	rm -rf "$fallback"
	ln -s "$btarget" "$fallback"
	check "a symlinked /tmp fallback dir is refused" \
		sh -c 'timeout 5 env -u XDG_RUNTIME_DIR "$1" --prefix "$2" --foreground >/dev/null 2>&1; [ $? = 3 ]' \
		sh "$session" "$LSW_PREFIX"
	check "and nothing is created through it" test ! -e "$btarget/lsw"
	rm -f "$fallback"
	mkdir "$fallback"
	chmod 700 "$fallback"
	ln -s "$btarget" "$fallback/lsw"
	check "a symlinked child of the /tmp fallback is refused" \
		sh -c 'timeout 5 env -u XDG_RUNTIME_DIR "$1" --prefix "$2" --foreground >/dev/null 2>&1; [ $? = 3 ]' \
		sh "$session" "$LSW_PREFIX"
	check "and nothing is created through the child" test ! -e "$btarget/prefix.log"
	rm -f "$fallback/lsw"
	mkdir "$fallback/lsw"
	chmod 755 "$fallback/lsw"
	check "a /tmp fallback child with wrong mode is refused" \
		sh -c 'timeout 5 env -u XDG_RUNTIME_DIR "$1" --prefix "$2" --foreground >/dev/null 2>&1; [ $? = 3 ]' \
		sh "$session" "$LSW_PREFIX"
	rm -rf "$fallback"
	env -u XDG_RUNTIME_DIR "$session" --prefix "$LSW_PREFIX" --foreground --idle-timeout 600 \
		</dev/null >/dev/null 2>"$tmp/fallback.err" &
	fpid=$!
	pids+=("$fpid")
	for i in $(seq 100); do
		[ -S "$fallback/lsw/prefix.sock" ] && break
		kill -0 "$fpid" 2>/dev/null || break
		sleep 0.03
	done
	check "the /tmp fallback dir is created private" test "$(stat -c %a "$fallback")" = 700
	check "the /tmp fallback child is created private" test "$(stat -c %a "$fallback/lsw")" = 700
	check "the fallback session starts" test -S "$fallback/lsw/prefix.sock"
	check "the fallback log is private" test "$(stat -c %a "$fallback/lsw/prefix.log")" = 600
	check "the fallback log has the start marker" \
		wait_for_file "$fallback/lsw/prefix.log" "session start"
	cat > "$tmp/check_fallback_log.py" <<'PY'
import json, os, subprocess, sys

prefix, lsw, path = sys.argv[1:4]
env = dict(os.environ)
env.pop("XDG_RUNTIME_DIR", None)
env["LSW_PREFIX"] = prefix
d = json.loads(subprocess.check_output([lsw, "trace", "--json"], env=env, text=True))
assert d["log"]["path"] == path, d["log"]
assert d["log"]["present"] is True and d["log"]["tail"], d["log"]
PY
	check "trace reads the fallback log through the checked directory" \
		python3 "$tmp/check_fallback_log.py" "$LSW_PREFIX" "$lsw" "$fallback/lsw/prefix.log"
	kill "$fpid"
	for i in $(seq 100); do
		kill -0 "$fpid" 2>/dev/null || break
		sleep 0.03
	done
	wait "$fpid" 2>/dev/null
	check "the fallback session stops" test "$(kill -0 "$fpid" 2>/dev/null; echo $?)" = 1
	rm -rf "$fallback"
fi

exit $status
