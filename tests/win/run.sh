#!/bin/bash
# Run the Windows test programs through the kernel's PE handler: they are
# executed directly, like any other program.  As root, in a VM:
#
#   tests/qemu/run.sh -k <release> -- tests/win/run.sh [test...]
#
# LSW_PREFIX may point to a ready-made prefix, which saves minutes under
# emulation.  With STOCK=1 the module is loaded but Wine is told not to use it.
# COMMANDS='delete tree' runs only these parts of the test "commands".
top=$(cd "$(dirname "$0")/../.." && pwd)
bin=$top/build/win
export HOME=${HOME:-/root}
[ "$STOCK" ] && export LSW_DISABLE=1
status=0
. "$top/tests/desktop.sh"
xserver
load() {
	insmod "$top/build/module/$(uname -r)/kernel/lsw.ko" loader="$top/build/tools/lsw" "$@" || exit 1
	chmod 666 /dev/lsw
}
reload() {
	"$top/build/tools/lsw" kill > /dev/null 2>&1
	for i in $(seq 30); do
		rmmod lsw 2>/dev/null && break
		sleep 1
	done
	load "$@"
}
load

check() {	# name expected-status expected-output command...
	local name=$1 want=$2 text=$3 out rc start=$SECONDS
	shift 3
	out=$(timeout "${TIMEOUT:-300}" "$@" 2>&1 < <(echo hello))
	rc=$?
	out=${out//$'\r'/}
	if [ $rc = "$want" ] && [[ $out == *"$text"* ]]; then
		echo "PASS $name ($((SECONDS - start)) s)"
	else
		echo "FAIL $name (status $rc, expected $want, $((SECONDS - start)) s)"
		status=1
		echo "$out" | tail -n 60 | sed 's/^/     /'
		return
	fi
	[ "$VERBOSE" ] && echo "$out" | sed 's/^/     /'
}

# A prefix of another version is updated by the first program, which takes minutes under emulation.
timeout 1500 "$bin/args64.exe" > /dev/null 2>&1 < /dev/null

tests=${*:-exec console sync iocp alpc winrt mui sideload container syscalls win7 fonts gesture d2d d2draw d2effect d2builtin d2custom d2list d2stroke uianim buffer dwm transparent wic api times propsys listgroup tasks files unixsock conpty firewall wfp callout protocol netfilter netconfig miniport connections streams wsk audio driver services swdevice objsec registry wdf filter disks stdio toast hotkey commands hardware d3d8 d3d9 d3d11 d3d12 dcomp usb}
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
	hardware)
		# only for the virtual machine: this writes to devices
		[ "$QEMU" ] || continue
		for level in off sensors full; do
			reload hw=$level
			for a in 64 32; do
				check "driver$a hw=$level" 0 "0 failures" "$bin/driver$a.exe" --hardware $level
			done
		done
		reload
		;;
	syscalls)
		check syscalls64 0 "0 failures" "$bin/syscalls64.exe" ${STOCK:-int80}
		;;
	registry)
		check registry64 0 "0 failures" "$bin/registry64.exe"
		check registry32 0 "0 failures" "$bin/registry32.exe"
		check "registry32 with a 64-bit driver" 0 "0 failures" "$bin/registry32.exe" 64
		check "registry64 with a 32-bit driver" 0 "0 failures" "$bin/registry64.exe" 32
		;;
	wdf)
		# needs the driver framework, scripts/build-kmdf.sh
		[ -f "$bin/testwdf64.sys" ] || { echo "SKIP wdf"; continue; }
		for a in 64 32; do
			check wdf$a 0 "0 failures" "$bin/wdf$a.exe"
		done
		# as on 64-bit Windows, only 64-bit programs can install devices
		check wdfpnp64 0 "0 failures" "$bin/wdfpnp64.exe"
		TIMEOUT=${TIMEOUT:-1200} check drvinst64 0 "0 failures" "$bin/drvinst64.exe"
		check drvinst32 0 "0 failures" "$bin/drvinst32.exe"
		;;
	filter)
		# needs the filter manager of LSW's Wine
		[ -f "$bin/testflt64.sys" ] || { echo "SKIP filter"; continue; }
		check filter64 0 "0 failures" "$bin/filter64.exe"
		check filter32 0 "0 failures" "$bin/filter32.exe"
		check "filter32 with a 64-bit driver" 0 "0 failures" "$bin/filter32.exe" 64
		check "filter64 with a 32-bit driver" 0 "0 failures" "$bin/filter64.exe" 32
		;;
	callout)
		# drivers that look at packets, in a network of their own
		check "packet capture" 0 " 0 failures" python3 "$top/tests/net/capture.py"
		[ -f "$bin/testwfp64.sys" ] || { echo "SKIP callout"; continue; }
		for a in "64 64" "32 32" "32 64" "64 32"; do
			check "callout${a% *} with a ${a#* }-bit driver" 0 " 0 failures" python3 "$top/tests/net/callout.py" \
				"$top/build/tools/lsw" "$bin/callout${a% *}.exe" ${a#* }
		done
		;;
	protocol)
		# drivers that bind to network adapters, in a network of their own
		[ -f "$bin/testprot64.sys" ] || { echo "SKIP protocol"; continue; }
		for a in "64 64" "32 32" "32 64" "64 32"; do
			check "protocol${a% *} with a ${a#* }-bit driver" 0 " 0 failures" python3 "$top/tests/net/protocol.py" \
				"$top/build/tools/lsw" "$bin/protocol${a% *}.exe" ${a#* }
		done
		;;
	netfilter)
		# drivers between the network adapters and everything else, in the same way
		[ -f "$bin/testlwf64.sys" ] || { echo "SKIP netfilter"; continue; }
		for a in "64 64" "32 32" "32 64" "64 32"; do
			check "netfilter${a% *} with a ${a#* }-bit driver" 0 " 0 failures" python3 "$top/tests/net/protocol.py" \
				"$top/build/tools/lsw" "$bin/netfilter${a% *}.exe" ${a#* }
		done
		;;
	netconfig)
		# installing them from .inf files, and what is bound to what
		[ -f "$bin/testnotify64.dll" ] || { echo "SKIP netconfig"; continue; }
		for a in "64 64" "32 32" "32 64" "64 32"; do
			check "netconfig${a% *} with a ${a#* }-bit driver" 0 " 0 failures" python3 "$top/tests/net/protocol.py" \
				"$top/build/tools/lsw" "$bin/netconfig${a% *}.exe" ${a#* }
		done
		;;
	miniport)
		# an adapter with a driver for NDIS 4, 5.0 and 5.1
		[ -f "$bin/testmini64.sys" ] || { echo "SKIP miniport"; continue; }
		modprobe tun 2>/dev/null
		for a in "64 64" "32 32" "32 64" "64 32"; do
			check "miniport${a% *} with a ${a#* }-bit driver" 0 " 0 failures" python3 "$top/tests/net/protocol.py" \
				"$top/build/tools/lsw" "$bin/miniport${a% *}.exe" ${a#* }
		done
		;;
	connections)
		# drivers that decide about them
		[ -f "$bin/testale64.sys" ] || { echo "SKIP connections"; continue; }
		for a in "64 64" "32 32" "32 64" "64 32"; do
			check "connections${a% *} with a ${a#* }-bit driver" 0 " 0 failures" "$bin/connections${a% *}.exe" ${a#* }
		done
		;;
	streams)
		# drivers that read and change their data
		[ -f "$bin/teststm64.sys" ] || { echo "SKIP streams"; continue; }
		for a in "64 64" "32 32" "32 64" "64 32"; do
			check "streams${a% *} with a ${a#* }-bit driver" 0 " 0 failures" "$bin/streams${a% *}.exe" ${a#* }
		done
		;;
	wsk)
		# sockets of drivers
		[ -f "$bin/testwsk64.sys" ] || { echo "SKIP wsk"; continue; }
		for a in "64 64" "32 32" "32 64" "64 32"; do
			check "wsk${a% *} with a ${a#* }-bit driver" 0 " 0 failures" "$bin/wsk${a% *}.exe" ${a#* }
		done
		;;
	audio)
		# virtual cables of a driver; the test runs the 32-bit program, too
		[ -f "$bin/testaudio64.sys" ] || { echo "SKIP audio"; continue; }
		for a in 64 32; do
			TIMEOUT=${TIMEOUT:-1500} check "audio with a $a-bit driver" 0 "audio (64-bit): " "$bin/audio64.exe" $a
		done
		;;
	stdio)
		# pipes of Linux as standard input and output
		for kind in pipes sockets; do
			for a in 64 32; do
				check "stdio$a with $kind" 0 " 0 failures" python3 "$top/tests/win/stdio.py" $kind "$bin/stdio$a.exe"
			done
		done
		;;
	transparent)
		# only a compositor shows what is behind a window; it ends at once if there is one already
		command -v xcompmgr > /dev/null || { echo "SKIP transparent, no xcompmgr"; continue; }
		xcompmgr -n > /dev/null 2>&1 &
		compositor=$!
		for a in 64 32; do
			TIMEOUT=${TIMEOUT:-1500} check transparent$a 0 " 0 failures" "$bin/transparent$a.exe"
		done
		kill $compositor 2> /dev/null
		;;
	toast)
		# notifications: with a program that plays the desktop's part, and in windows of their own
		[ -f "$bin/toast64.exe" ] || { echo "SKIP toast"; continue; }
		for a in 64 32; do
			check "toast$a with a notification service" 0 " 0 failures" dbus-run-session -- \
				sh -c '"$1/notifyd" & sleep 2; "$1/$2.exe" service; rc=$?; kill $!; exit $rc' sh "$bin" toast$a
			check "toast$a without one" 0 " 0 failures" env -u DBUS_SESSION_BUS_ADDRESS -u XDG_RUNTIME_DIR \
				"$bin/toast$a.exe" popup
		done
		;;
	hotkey)
		# keys that are pressed while a program of Linux has the focus
		for tool in xdotool xev; do
			command -v $tool > /dev/null || { echo "SKIP hotkey, no $tool"; continue 2; }
		done
		for a in 64 32; do
			SLOW=${SLOW:-3} TIMEOUT=${TIMEOUT:-1500} check hotkey$a 0 " 0 failures" \
				python3 "$top/tests/win/hotkey.py" "$top/build/tools/lsw" "$bin/hotkey$a.exe"
		done
		;;
	commands)
		# command line programs of Windows, and what deleting does with links
		for t in ${COMMANDS:-choice more tree clip forfiles tzutil lists takeown waitfor sc xcopy powercfg robocopy volumes delete scripts}; do
			TIMEOUT=2400 check "commands: $t" 0 " 0 failures" env LSW_TESTS="$bin" python3 "$top/tests/win/commands.py" "$top/build/tools/lsw" $t
		done
		;;
	usb)
		# with devices that a program plugs in over USB/IP
		modprobe -q vhci-hcd || { echo "SKIP usb, no vhci-hcd"; continue; }
		# Linux tells programs about new devices through udev
		"$top/build/tools/lsw" kill
		if ! udevadm control --ping 2>/dev/null; then
			mkdir -p /run/udev
			/lib/systemd/systemd-udevd --daemon --resolve-names=never || { echo "SKIP usb, no udevd"; continue; }
		fi
		for a in 64 32; do
			LSW_USB_DEVICE=$top/build/tests/usb_device check usb$a 0 "0 failures" "$bin/usb$a.exe"
		done
		;;
	tasks)
		# waits for many programs to start and end
		for a in 64 32; do
			TIMEOUT=${TIMEOUT:-1500} check $t$a 0 "0 failures" "$bin/$t$a.exe"
		done
		;;
	disks)
		# thousands of files on every file system
		for a in 64 32; do
			TIMEOUT=${TIMEOUT:-3000} check $t$a 0 " 0 failures" "$bin/$t$a.exe"
		done
		;;
	d2stroke)
		# slow in an emulated machine
		for a in 64 32; do
			FUZZ=${FUZZ:-30} TIMEOUT=${TIMEOUT:-1500} check $t$a 0 "0 failures" "$bin/$t$a.exe"
		done
		;;
	*)
		if [[ $t == d3d* || $t == dcomp || $t == api ]] && [ -z "$have_desktop" ]; then
			desktop
			have_desktop=1
		fi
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
