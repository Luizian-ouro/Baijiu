#!/bin/bash
# Run some of Wine's own conformance tests, whose expectations were verified on
# Windows, with LSW and with the stock ntsync driver, and compare.  As root, in
# a VM:
#
#   tests/qemu/run.sh -k <release> -t 7200 -- env WINE_TESTS=<build dir> \
#	tests/wine/run.sh [module:test...]
#
# WINE_TESTS is a Wine build directory configured without --disable-tests in
# which "make dlls/ntdll/tests/all ..." was run.  Some tests fail with either
# driver, because Wine is not perfect and emulation is slow; what matters is
# that there are none that only fail with LSW.
top=$(cd "$(dirname "$0")/../.." && pwd)
lsw=$top/build/tools/lsw
out=${LSW_OUT:-$(mktemp -d)}
export HOME=${HOME:-/root}
insmod "$top/build/module/$(uname -r)/kernel/lsw.ko" loader="$lsw" || exit 1
modprobe ntsync 2>/dev/null
chmod 666 /dev/lsw /dev/ntsync 2>/dev/null

if command -v Xvfb >/dev/null; then
	mkdir -p /tmp/.X11-unix
	Xvfb :5 -screen 0 1024x768x24 >/dev/null 2>&1 &
	xvfb=$!
	export DISPLAY=:5
fi

default="ntdll:sync ntdll:file ntdll:threadpool ntdll:om ntdll:thread ntdll:exception
	ntdll:pipe ntdll:virtual ntdll:time ntdll:wow64
	kernel32:sync kernel32:thread kernel32:pipe kernel32:file kernel32:timer
	kernel32:process kernel32:mailslot kernelbase:sync kernelbase:process
	ws2_32:afd ws2_32:sock"

run() {	# mode arch module test
	local exe=$WINE_TESTS/dlls/$3/tests/$2-windows/$3_test.exe
	local log=$out/$3-$4-$2-$1.txt env=()
	[ "$1" = ntsync ] && env=(LSW_DISABLE=1)
	mkdir -p /tmp/work
	(cd /tmp/work && env "${env[@]}" timeout "${TIMEOUT:-300}" "$lsw" "$exe" "$4" < /dev/null) 2>&1 |
		tr -d '\r' > "$log"
	local rc=${PIPESTATUS[0]}
	# "0024:sync: 1234 tests executed (0 marked as todo, 0 as flaky, 2 failures), 1 skipped."
	sed -nE 's/.* ([0-9]+) tests? executed \(([0-9]+) marked as todo, ([0-9]+) as flaky, ([0-9]+) failures?\).*/\1 \4/p' "$log" |
		awk -v rc="$rc" '{ n += $1; f += $2 } END { printf "%7d tests, %3d failures%s", n, f, rc == 124 ? ", timeout" : "" }'
}

for t in ${*:-$default}; do
	for arch in ${ARCHS:-x86_64 i386}; do
		m=${t%:*}
		n=${t#*:}
		for mode in ${MODES:-lsw ntsync}; do
			printf '%-22s %-6s %-6s %s\n' "$t" "$arch" "$mode" "$(run "$mode" "$arch" "$m" "$n")"
			"$lsw" kill 2>/dev/null
			sleep 0.5
		done
		# failing lines in one mode only, without thread ids
		for mode in lsw ntsync; do
			grep -E 'Test failed|Unhandled' "$out/$m-$n-$arch-$mode.txt" 2>/dev/null |
				grep -oE '[a-z0-9_]+\.c:[0-9]+' | sort -u > /tmp/fail.$mode
		done
		comm -23 /tmp/fail.lsw /tmp/fail.ntsync | tr '\n' ' ' > /tmp/only
		[ -s /tmp/only ] && echo "        only with lsw: $(cat /tmp/only)"
		comm -13 /tmp/fail.lsw /tmp/fail.ntsync | tr '\n' ' ' > /tmp/only
		[ -s /tmp/only ] && echo "        only with ntsync: $(cat /tmp/only)"
	done
done
[ "$xvfb" ] && kill "$xvfb"
exit 0
