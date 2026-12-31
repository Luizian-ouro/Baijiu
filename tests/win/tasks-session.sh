#!/bin/bash
# A task at a time must run with only the session up: no program of the prefix
# is alive to keep it busy.  This is the part that tests/win/tasks.c does not
# cover, because its own process waits while the trigger fires.
#
# Runs in the emulator, where run.sh has loaded the module; exits 2 when it
# cannot run here, as the other tests do.
top=$(cd "$(dirname "$0")/../.." && pwd)
bin=$top/build/win
tools=$top/build/tools
session=$tools/lsw-session
lsw=$tools/lsw
export HOME=${HOME:-/root}

[ -x "$session" ] || { echo "no $session, run make tools" >&2; exit 2; }
[ -x "$bin/tasks64.exe" ] || { echo "no $bin/tasks64.exe, run make -C tests/win" >&2; exit 2; }

prefix=${LSW_PREFIX:-${WINEPREFIX:-$HOME/.local/share/lsw/prefixes/default}}
case $prefix in /*) ;; *) echo "not a directory: $prefix" >&2; exit 2 ;; esac
prefix=$(realpath -m "$prefix")

runtime=${XDG_RUNTIME_DIR:-/tmp/lsw-$(id -u)}
sock=$runtime/lsw/$(basename "$prefix").sock
[ -e "$sock" ] && { echo "a session socket exists: $sock" >&2; exit 2; }

out=/tmp/lsw-tasks-session.$$
winout="Z:\\tmp\\lsw-tasks-session.$$"
log=/tmp/lsw-tasks-session-log.$$
err=/tmp/lsw-tasks-session-err.$$
session_pid=

cleanup()
{
	[ -n "$session_pid" ] && { kill "$session_pid" 2>/dev/null; wait "$session_pid" 2>/dev/null; }
	env LSW_PREFIX="$prefix" "$lsw" kill >/dev/null 2>&1
	rm -f "$out" "$log" "$err"
}
trap cleanup EXIT
trap 'exit 124' TERM INT

# nothing of an earlier test may keep the prefix busy
env LSW_PREFIX="$prefix" "$lsw" kill >/dev/null 2>&1
sleep 1

"$session" --prefix "$prefix" --foreground --idle-timeout 0 \
	</dev/null >/dev/null 2>"$err" &
session_pid=$!

for _ in $(seq 300); do
	[ -S "$sock" ] && break
	kill -0 "$session_pid" 2>/dev/null || { cat "$err" >&2; exit 1; }
	sleep 1
done
[ -S "$sock" ] || { echo "no session socket: $sock" >&2; cat "$err" >&2; exit 1; }

# The session accepts a client only when the Task Scheduler answers, so the
# first connect below waits for services.exe; it is not a child of the session,
# because wineboot may have started it.

# no pipe: a service child may inherit stdout and hold a command substitution open
timeout 900 env LSW_PREFIX="$prefix" "$lsw" "$bin/tasks64.exe" session-create "$winout" \
	>"$log" 2>&1
rc=$?
sed 's/^/     /' "$log"
gone=$(date +%s)
[ $rc = 0 ] || { echo "session: creating the task failed (status $rc)" >&2; exit 1; }

slow=$(sed -n 's/.*slow=\([0-9.]*\).*/\1/p' "$log" | tail -1)
offset=$(sed -n 's/.*offset=\([0-9]*\).*/\1/p' "$log" | tail -1)
{ [ -n "$slow" ] && [ -n "$offset" ]; } || { echo "session: no slow/offset in the output" >&2; exit 1; }
margin=$(awk -v s="$slow" 'BEGIN { m=20*s; if (m<30) m=30; if (m>240) m=240; printf "%d", m }')
deadline=$((gone + offset + margin))

ran=
while [ "$(date +%s)" -le "$deadline" ]; do
	if [ -s "$out" ]; then
		mtime=$(stat -c %Y "$out")
		if [ "$mtime" -le "$gone" ]; then
			echo "session: it ran at $mtime, before the program left at $gone" >&2
			timeout 300 env LSW_PREFIX="$prefix" "$lsw" "$bin/tasks64.exe" session-check "$winout" \
				>/dev/null 2>&1
			exit 1
		fi
		ran=$(date +%s)
		break
	fi
	sleep 2
done

if [ -z "$ran" ]; then
	echo "session: no run in $((deadline - gone)) s with only the session up (slow=$slow, due +$offset s)" >&2
	timeout 300 env LSW_PREFIX="$prefix" "$lsw" "$bin/tasks64.exe" session-check "$winout" 2>&1 |
		sed 's/^/     /' >&2
	exit 1
fi

if ! text=$(timeout 300 env LSW_PREFIX="$prefix" "$lsw" "$bin/tasks64.exe" session-check "$winout" 2>&1); then
	echo "session: it ran after $((ran - gone)) s, but its state is wrong" >&2
	echo "$text" | sed 's/^/     /' >&2
	exit 1
fi

echo "session: a task ran after $((ran - gone)) s with only the session up"
