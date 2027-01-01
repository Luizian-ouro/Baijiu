#!/bin/bash
# The thread that handles what is plugged in and pulled out must sleep when there is nothing to
# do.  wineusb.sys first reads a device's descriptors into 512 bytes; a device with more, like a
# camera with several interfaces, is read again with the size that it needs, and one that never
# fits must be let go.  Asking for it again with the same buffer burned a core.
#
# A session of its own is started on a prefix of its own, with the libusb of tests/usb/libusb.c,
# whose root hub has 603 bytes of descriptors when LSW_USB_ROOT_DESCRIPTORS is large, and the CPU
# time of the wine_usb_pnp threads is sampled while it is idle.  With the defect each thread used
# about all of a core; without it, none uses more than a tenth.
#
# A pass must mean that the code which handles a device larger than 512 bytes ran: the libusb
# writes a line to LSW_USB_EVIDENCE for every read of descriptors into a buffer larger than 512
# bytes, and there must be one.  Without that, a libusb that ignored the knob would leave the
# defect unexercised and a driver that never read the device again would still pass.
#
# This needs no root and no device of the host, but it does need an installation of Wine, and
# that alone is a reason to skip.  A session that does not start, a driver that starts no such
# thread or whose thread goes away while it is sampled, and wineboot that does not make a prefix
# all fail.
SECONDS=0
top=$(cd "$(dirname "$0")/../.." && pwd)
bin=${BIN:-$top/build/tools}
root=${LSW_ROOT:-/opt/lsw/current}
fake=$top/build/tests/libusb-1.0.so.0
session=$bin/bju-session
tmp=$(mktemp -d)
session_pid=
prefix=
status=0

cleanup()
{
	[ "$session_pid" ] && kill "$session_pid" 2>/dev/null
	[ "$session_pid" ] && wait "$session_pid" 2>/dev/null
	[ "$prefix" ] && WINEPREFIX=$prefix "$root/bin/wineserver" -k > /dev/null 2>&1
	rm -rf "$tmp"
}
trap cleanup EXIT

skip()
{
	echo "SKIP usb spin, $*"
	exit 0
}

fail()
{
	echo "FAIL usb spin, $*"
	status=1
	exit $status
}

[ -x "$session" ] || { echo "no $session, run make tools" >&2; exit 2; }
[ -x "$root/bin/wine" ] && [ -x "$root/bin/wineserver" ] || skip "no Wine in $root"
[ -x "$root/bin/wineboot" ] || { echo "no $root/bin/wineboot" >&2; exit 2; }
[ -e "$fake" ] || { echo "no $fake, run make -C tests/usb" >&2; exit 2; }

export HOME=$tmp/home XDG_DATA_HOME=$tmp/data XDG_CONFIG_HOME=$tmp/config XDG_RUNTIME_DIR=$tmp/run
mkdir -p "$HOME" "$XDG_DATA_HOME" "$XDG_CONFIG_HOME" "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
prefix=$tmp/prefix
mkdir -p "$prefix"
prefix=$(cd "$prefix" && pwd -P)	# the session puts the name that realpath gives into the processes

# a prefix as wineboot makes one; this starts no session of its own.  The libusb of the test is
# preloaded so that setup cannot see the devices of the host, and it has a timeout: with the
# defect, a set of descriptors of the host that does not fit in 512 bytes would spin here.
timeout 60 env WINEPREFIX=$prefix LSW_ROOT=$root LD_PRELOAD=$fake LSW_USBIP=$tmp/usbip \
	"$root/bin/wineboot" -u > "$tmp/wineboot.log" 2>&1
booted=$?
if [ "$booted" != 0 ] || [ ! -d "$prefix/drive_c" ]; then
	sed 's/^/     /' "$tmp/wineboot.log" | tail -n 20
	fail "wineboot -u made no prefix (status $booted)"
fi
WINEPREFIX=$prefix "$root/bin/wineserver" -k > /dev/null 2>&1

# the processes of a prefix, by the WINEPREFIX that launcher and session put into them
prefix_procs()
{
	grep -lzxF "WINEPREFIX=$prefix" /proc/[0-9]*/environ 2>/dev/null |
		sed 's#^/proc/##; s#/environ$##'
}

# wait for the processes of wineboot, so that the session starts on its own server; one of them
# that stayed would be sampled as if it were the session's own thread
deadline=$((SECONDS + 30))
while [ "$SECONDS" -lt "$deadline" ]; do
	[ "$(prefix_procs)" ] || break
	sleep 0.1
done
[ ! "$(prefix_procs)" ] || fail "the processes of wineboot did not go away"

# the session, with a libusb that has a root hub that does not fit in 512 bytes
env WINEPREFIX=$prefix LD_PRELOAD=$fake LSW_USBIP=$tmp/usbip LSW_USB_ROOT_DESCRIPTORS=large \
	LSW_USB_EVIDENCE=$tmp/evidence LSW_ROOT=$root "$session" --prefix "$prefix" \
	--idle-timeout 0 --foreground > "$tmp/session.log" 2>&1 &
session_pid=$!

# the threads of this session that handle hot plug
pnp_threads()
{
	local p t

	for p in $(prefix_procs); do
		for t in "/proc/$p"/task/*; do
			[ "$(cat "$t/comm" 2>/dev/null)" = wine_usb_pnp ] && echo "${t##*/}"
		done
	done
}

ticks() { awk '{ print $14 + $15 }' "/proc/$1/stat" 2>/dev/null; }

# whether the session has ended, whether or not it has been reaped yet
session_ended()
{
	[ -d "/proc/$session_pid" ] || return 0
	[ "$(sed -n 's/^State:[[:space:]]*\([A-Z]\).*/\1/p' "/proc/$session_pid/status" 2>/dev/null)" = Z ]
}

threads=
deadline=$((SECONDS + 90))
while [ "$SECONDS" -lt "$deadline" ]; do
	threads=$(pnp_threads)
	[ "$threads" ] && break
	if session_ended; then
		wait "$session_pid" 2>/dev/null
		session_status=$?
		sed 's/^/     /' "$tmp/session.log" | tail -n 20
		fail "the session exited with status $session_status before a wine_usb_pnp thread started"
	fi
	sleep 0.1
done

if [ ! "$threads" ]; then
	sed 's/^/     /' "$tmp/session.log" | tail -n 20
	if session_ended; then
		wait "$session_pid" 2>/dev/null
		session_status=$?
		fail "the session exited with status $session_status before a wine_usb_pnp thread started"
	fi
	fail "no wine_usb_pnp thread started in a session that is running"
fi

declare -A before
for t in $threads; do
	before[$t]=$(ticks "$t")
	[ "${before[$t]}" ] || fail "the CPU time of thread $t cannot be read"
done
sleep 3

# a thread that went away while it was sampled would count as one that used no time
gone=
for t in $threads; do
	[ -e "/proc/$t" ] && [ "$(cat "/proc/$t/comm" 2>/dev/null)" = wine_usb_pnp ] || gone="$gone $t"
done
[ ! "$gone" ] || fail "thread(s)$gone went away while their CPU time was sampled"

hz=$(getconf CLK_TCK 2>/dev/null) || hz=100
most=0
for t in $threads; do
	now=$(ticks "$t")
	[ "$now" ] && [ "${before[$t]}" ] || fail "the CPU time of thread $t cannot be read"
	used=$((now - before[$t]))
	[ "$used" -gt "$most" ] && most=$used
done
limit=$((3 * hz / 10))	# a tenth of a core for 3 seconds

# the defect is exercised only if the driver asked for the descriptors again with a buffer
# larger than the 512 bytes that it gives first; the libusb writes a line for each such read
oversized=
if [ -f "$tmp/evidence" ]; then
	oversized=$(awk '$1 == "descriptors" && $3 + 0 > 512 && $3 + 0 > n { n = $3 + 0 }
		END { if (n) print n }' "$tmp/evidence")
fi

if [ "$most" -gt "$limit" ]; then
	echo "FAIL usb spin ($((most * 1000 / hz)) ms of CPU in 3 s, wanted at most $((limit * 1000 / hz)))"
	status=1
elif [ ! "$oversized" ]; then
	echo "FAIL usb spin (the descriptors were never read into a buffer larger than 512 bytes)"
	status=1
else
	echo "PASS usb spin ($((most * 1000 / hz)) ms in 3 s, $oversized bytes of descriptors)"
fi
exit $status
