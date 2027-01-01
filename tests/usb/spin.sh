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
# This needs no root and no device of the host, but it does need an installation of Wine, and it
# skips without one.  The installation is LSW_ROOT, or /opt/lsw/current, or the build tree of
# Wine with bin/wine and bin/wineserver next to it.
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

[ -x "$session" ] || { echo "no $session, run make tools" >&2; exit 2; }
[ -x "$root/bin/wine" ] && [ -x "$root/bin/wineserver" ] || skip "no Wine in $root"
[ -e "$fake" ] || skip "no $fake, run make -C tests/usb"

export HOME=$tmp/home XDG_DATA_HOME=$tmp/data XDG_CONFIG_HOME=$tmp/config XDG_RUNTIME_DIR=$tmp/run
mkdir -p "$HOME" "$XDG_DATA_HOME" "$XDG_CONFIG_HOME" "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
prefix=$tmp/prefix
mkdir -p "$prefix"
prefix=$(cd "$prefix" && pwd -P)	# the session puts the name that realpath gives into the processes

# a prefix as wineboot makes one; this starts no session of its own
if ! WINEPREFIX=$prefix LSW_ROOT=$root "$root/bin/wineboot" -u > "$tmp/wineboot.log" 2>&1 ||
		[ ! -d "$prefix/drive_c" ]; then
	sed 's/^/     /' "$tmp/wineboot.log" | tail -n 20
	skip "wineboot made no prefix"
fi
WINEPREFIX=$prefix "$root/bin/wineserver" -k > /dev/null 2>&1

# the processes of a prefix, by the WINEPREFIX that launcher and session put into them
prefix_procs()
{
	local p

	for p in /proc/[0-9]*; do
		cat "$p/environ" 2>/dev/null | tr '\0' '\n' |
			grep -qxF "WINEPREFIX=$prefix" && echo "${p#/proc/}"
	done
}

# wait for the processes of wineboot, so that the session starts on its own server
for i in $(seq 300); do
	[ "$(prefix_procs)" ] || break
	sleep 0.1
done

# the session, with a libusb that has a root hub that does not fit in 512 bytes
env WINEPREFIX=$prefix LD_PRELOAD=$fake LSW_USBIP=$tmp/usbip LSW_USB_ROOT_DESCRIPTORS=large \
	LSW_ROOT=$root "$session" --prefix "$prefix" --idle-timeout 0 --foreground \
	> "$tmp/session.log" 2>&1 &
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

threads=
for i in $(seq 900); do
	threads=$(pnp_threads)
	[ "$threads" ] && break
	kill -0 "$session_pid" 2>/dev/null || break
	sleep 0.1
done

if [ ! "$threads" ]; then
	sed 's/^/     /' "$tmp/session.log" | tail -n 20
	skip "no wine_usb_pnp thread started"
fi

declare -A before
for t in $threads; do
	before[$t]=$(ticks "$t")
done
sleep 3
threads=$(pnp_threads)
hz=$(getconf CLK_TCK 2>/dev/null) || hz=100
most=0
for t in $threads; do
	now=$(ticks "$t")
	[ "$now" ] && [ "${before[$t]}" ] || continue
	used=$((now - before[$t]))
	[ "$used" -gt "$most" ] && most=$used
done
limit=$((3 * hz / 10))	# a tenth of a core for 3 seconds

if [ "$most" -le "$limit" ]; then
	echo "PASS usb spin ($((most * 1000 / hz)) ms in 3 s)"
else
	echo "FAIL usb spin ($((most * 1000 / hz)) ms of CPU in 3 s, wanted at most $((limit * 1000 / hz)))"
	status=1
fi
exit $status
