#!/bin/bash
# The battery condition of the Task Scheduler.  The emulator has no battery,
# so a private mount namespace gives Wine a fake /sys/class/power_supply with
# a mains adapter that is off and a discharging battery.  lsw-session starts
# in that namespace, and a task created by schtasks keeps its default
# DisallowStartIfOnBatteries=true: on battery its time trigger and /run do not
# start it (it stays Ready with 0x41303), /run /i does, and once the adapter is
# on /run starts it.  Exits 2 when it cannot run here.
top=$(cd "$(dirname "$0")/../.." && pwd)
bin=$top/build/win
tools=$top/build/tools
session=$tools/lsw-session
lsw=$tools/lsw
export HOME=${HOME:-/root}

[ -x "$session" ] || { echo "no $session, run make tools" >&2; exit 2; }
[ -x "$bin/tasks64.exe" ] || { echo "no $bin/tasks64.exe, run make -C tests/win" >&2; exit 2; }

if [ -z "$_LSW_TASKS_BATTERY_NS" ]; then
	[ "$QEMU" ] || { echo "not in the emulator (QEMU=1)" >&2; exit 2; }
	[ -d /sys/module/lsw ] || { echo "the lsw module is not loaded" >&2; exit 2; }
	command -v unshare >/dev/null 2>&1 || { echo "no unshare" >&2; exit 2; }
	unshare -m true 2>/dev/null || { echo "unshare -m is not permitted" >&2; exit 2; }
	export _LSW_TASKS_BATTERY_NS=1
	exec unshare -m "$0" "$@"
fi

mount --make-rprivate / 2>/dev/null || { echo "cannot make the mount namespace private" >&2; exit 2; }
power=/sys/class/power_supply
if [ ! -d "$power" ]; then
	# The emulator kernel has no power-supply class; hide only /sys/class,
	# which the task test does not need.
	power=/sys/class
	mount -t tmpfs -o mode=755 tmpfs "$power" 2>/dev/null || {
		echo "cannot mount a fake /sys/class" >&2
		exit 2
	}
	mkdir -p "$power/power_supply"
	power=$power/power_supply
else
	mount -t tmpfs -o mode=755 tmpfs "$power" 2>/dev/null || {
		echo "cannot mount a fake $power" >&2
		exit 2
	}
fi
mkdir -p "$power/AC" "$power/BAT0"
printf 'Mains\n' > "$power/AC/type"
printf '0\n' > "$power/AC/online"
printf 'Battery\n' > "$power/BAT0/type"
printf 'Discharging\n' > "$power/BAT0/status"
# fill_battery_state() reads energy_full and then energy_now/power_now.
printf '50000000\n' > "$power/BAT0/energy_full"
printf '25000000\n' > "$power/BAT0/energy_now"
printf '10000000\n' > "$power/BAT0/power_now"

prefix=${LSW_PREFIX:-${WINEPREFIX:-$HOME/.local/share/lsw/prefixes/default}}
case $prefix in /*) ;; *) echo "not a directory: $prefix" >&2; exit 2 ;; esac
prefix=$(realpath -m "$prefix")

runtime=${XDG_RUNTIME_DIR:-/tmp/lsw-$(id -u)}
sock=$runtime/lsw/$(basename "$prefix").sock
[ -e "$sock" ] && { echo "a session socket exists: $sock" >&2; exit 2; }

out=/tmp/lsw-tasks-battery.$$
winout="Z:\\tmp\\lsw-tasks-battery.$$"
log=/tmp/lsw-tasks-battery-log.$$
err=/tmp/lsw-tasks-battery-err.$$
name='LswBatteryTask'
session_pid=
task_created=

fail()
{
	echo "battery: $*" >&2
	[ -s "$log" ] && sed 's/^/     /' "$log" >&2
	exit 1
}

cleanup()
{
	[ -n "$task_created" ] && timeout 60 env LSW_PREFIX="$prefix" "$lsw" \
		schtasks /delete /tn "$name" /f >/dev/null 2>&1
	[ -n "$session_pid" ] && { kill "$session_pid" 2>/dev/null; wait "$session_pid" 2>/dev/null; }
	env LSW_PREFIX="$prefix" "$lsw" kill >/dev/null 2>&1
	rm -f "$out" "$log" "$err"
}
trap cleanup EXIT
trap 'exit 124' TERM INT

run_schtasks()
{
	timeout 900 env LSW_PREFIX="$prefix" "$lsw" schtasks "$@" >"$log" 2>&1
}

query()
{
	timeout 900 env LSW_PREFIX="$prefix" "$lsw" \
		schtasks /query /tn "$name" /fo LIST /v >"$log" 2>&1
	local rc=$?

	sed -i 's/\r$//' "$log"
	return $rc
}

check_ready_unrun()
{	# what
	grep -Eq '^Status:[[:space:]]+Ready[[:space:]]*$' "$log" ||
		fail "$1: task is not Ready"
	grep -Eq '^Last Result:[[:space:]]+267011[[:space:]]*$' "$log" ||
		fail "$1: task did not report 0x41303 (267011)"
}

wait_out()
{	# seconds
	local end=$(( $(date +%s) + $1 ))

	while [ "$(date +%s)" -le "$end" ]; do
		[ -s "$out" ] && return 0
		sleep 1
	done
	return 1
}

wait_result()
{	# code seconds
	local want=$1 end=$(( $(date +%s) + $2 ))

	while [ "$(date +%s)" -le "$end" ]; do
		if query; then
			if grep -Eq '^Status:[[:space:]]+Ready[[:space:]]*$' "$log" &&
			   grep -Eq "^Last Result:[[:space:]]+$want[[:space:]]*$" "$log"; then
				return 0
			fi
		fi
		sleep 1
	done
	return 1
}

out_text()
{
	tr -d '\0' < "$out"
}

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

# The task action writes to a file through tasks64's child mode and exits 9.
binwin="Z:${bin//\//\\}"
action="'$binwin\\tasks64.exe' child '$winout' 0 9 battery"

rm -f "$out"
run_schtasks /create /tn "$name" /tr "$action" /sc minute /mo 1 /f
rc=$?
[ $rc = 0 ] || fail "creating the task failed (status $rc)"
grep -q 'SUCCESS: The scheduled task' "$log" || fail "the task was not created"
task_created=1
created=$(date +%s)

run_schtasks /query /tn "$name" /xml || fail "querying the task XML failed"
sed -i 's/\r$//' "$log"
grep -q '<DisallowStartIfOnBatteries>true</DisallowStartIfOnBatteries>' "$log" ||
	fail "schtasks did not default to DisallowStartIfOnBatteries=true"

query || fail "querying the task on battery failed"
check_ready_unrun "after creating on battery"
next0=$(sed -n 's/^Next Run Time:[[:space:]]*//p' "$log" | head -n 1)
[ -n "$next0" ] || fail "the task has no Next Run Time"

# The minute trigger is due at the first boundary after the task was created;
# give the scheduler a minute to wake up even in a slow emulator.
due=$(( (created / 60 + 1) * 60 ))
sleep_for=$(( due + 60 - $(date +%s) ))
[ "$sleep_for" -gt 0 ] && sleep "$sleep_for"

query || fail "querying after the trigger on battery failed"
[ ! -s "$out" ] || fail "the task ran on battery"
check_ready_unrun "after the trigger on battery"
next1=$(sed -n 's/^Next Run Time:[[:space:]]*//p' "$log" | head -n 1)
[ -n "$next1" ] && [ "$next1" != "$next0" ] ||
	fail "the scheduled trigger did not pass (Next Run Time still $next0)"

rm -f "$out"
run_schtasks /run /tn "$name"
rc=$?
[ $rc = 0 ] || fail "/run on battery failed (status $rc)"
grep -q 'SUCCESS: Attempted to run' "$log" || fail "/run on battery did not attempt a run"
sleep 2
[ ! -s "$out" ] || fail "/run on battery started the task"
query || fail "querying after /run on battery failed"
check_ready_unrun "after /run on battery"

rm -f "$out"
run_schtasks /run /i /tn "$name"
rc=$?
[ $rc = 0 ] || fail "/run /i on battery failed (status $rc)"
grep -q 'SUCCESS: Attempted to run' "$log" || fail "/run /i on battery did not attempt a run"
wait_out 180 || fail "/run /i on battery did not start the task"
out_text | grep -q '\[battery\]' || fail "unexpected task output: $(out_text)"
wait_result 9 120 || fail "the task did not finish with 9 after /run /i on battery"

run_schtasks /delete /tn "$name" /f || fail "deleting the task failed"
grep -q 'was successfully deleted' "$log" || fail "the task was not deleted"
task_created=

printf '1\n' > "$power/AC/online"
[ "$(cat "$power/AC/online")" = 1 ] || fail "could not turn the fake adapter on"

rm -f "$out"
future=$(date -d '+6 hours' +%H:%M)
run_schtasks /create /tn "$name" /tr "$action" /sc daily /st "$future" /f
rc=$?
[ $rc = 0 ] || fail "creating the task on AC failed (status $rc)"
grep -q 'SUCCESS: The scheduled task' "$log" || fail "the task was not created on AC"
task_created=1

rm -f "$out"
run_schtasks /run /tn "$name"
rc=$?
[ $rc = 0 ] || fail "/run on AC failed (status $rc)"
grep -q 'SUCCESS: Attempted to run' "$log" || fail "/run on AC did not attempt a run"
wait_out 180 || fail "/run on AC did not start the task"
out_text | grep -q '\[battery\]' || fail "unexpected task output on AC: $(out_text)"
wait_result 9 120 || fail "the task did not finish with 9 after /run on AC"

run_schtasks /delete /tn "$name" /f || fail "deleting the task on AC failed"
grep -q 'was successfully deleted' "$log" || fail "the task was not deleted on AC"
task_created=

echo "battery: the trigger and /run stayed Ready/0x41303 on battery, /run /i ran, and /run ran on AC"
