#!/bin/bash
# Run the Windows test programs through the kernel's PE handler: they are
# executed directly, like any other program.  As root, in a VM:
#
#   tests/qemu/run.sh -k <release> -- tests/win/run.sh [test...]
#
# LSW_PREFIX may point to a ready-made prefix, which saves minutes under
# emulation.  With STOCK=1 the module is loaded but Wine is told not to use it.
top=$(cd "$(dirname "$0")/../.." && pwd)
bin=$top/build/win
export HOME=${HOME:-/root}
[ "$STOCK" ] && export LSW_DISABLE=1
status=0
if command -v Xvfb >/dev/null; then
	mkdir -p /tmp/.X11-unix
	Xvfb :5 -screen 0 1024x768x24 >/dev/null 2>&1 &
	xvfb=$!
	export DISPLAY=:5
fi
insmod "$top/build/module/$(uname -r)/kernel/lsw.ko" loader="$top/build/tools/lsw" || exit 1
chmod 666 /dev/lsw

check() {	# name expected-status expected-output command...
	local name=$1 want=$2 text=$3 out rc
	shift 3
	out=$(timeout "${TIMEOUT:-300}" "$@" 2>&1 < <(echo hello))
	rc=$?
	out=${out//$'\r'/}
	if [ $rc = "$want" ] && [[ $out == *"$text"* ]]; then
		echo "PASS $name"
	else
		echo "FAIL $name (status $rc, expected $want)"
		status=1
		echo "$out" | tail -n 60 | sed 's/^/     /'
		return
	fi
	[ "$VERBOSE" ] && echo "$out" | sed 's/^/     /'
}

# Wine gives the desktop 10 seconds to appear, which is not enough for an
# emulated CPU; have it there before the tests that need it, and keep it.
desktop() {
	local i notepad
	[ "$DISPLAY" ] && [ -z "$desktop" ] || return
	desktop=1
	for ((i = 0; i < 300; i++)); do
		# it ends at once if there is no desktop yet
		if ! kill -0 "$notepad" 2>/dev/null; then
			"$top/build/tools/lsw" wine notepad >/dev/null 2>&1 &
			notepad=$!
		fi
		xwininfo -root -tree 2>/dev/null | grep -qi notepad && return
		sleep 1
	done
	echo "no desktop"
}

tests=${*:-exec sync iocp syscalls win7 d3d11 d3d12}
for t in $tests; do
	case $t in
	exec)
		cd "$bin" || exit 1
		for a in 64 32; do
			check "./args$a.exe" 42 $'arg1=[a b]\narg2=[c"d]\nstdin=[hello' ./args$a.exe 'a b' 'c"d'
			check "testdll$a.dll" 0 "dll $a-bit attached=1 args=[x y]" ./testdll$a.dll Entry x y
		done
		check "from PATH" 42 "64-bit" env PATH="$bin:$PATH" args64.exe
		;;
	syscalls)
		check syscalls64 0 "0 failures" "$bin/syscalls64.exe" ${STOCK:-int80}
		;;
	*)
		[[ $t == d3d* ]] && desktop
		for a in 64 32; do
			check $t$a 0 "0 failures" "$bin/$t$a.exe"
		done
		;;
	esac
done
"$top/build/tools/lsw" kill
sleep 1
[ "$xvfb" ] && kill "$xvfb"
rmmod lsw || { echo "FAIL rmmod"; status=1; }
exit $status
