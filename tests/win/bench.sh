#!/bin/bash
# Compare the ways Wine can do synchronization on the same kernel, with the
# same Wine binary.  As root, in a VM (see run.sh).
top=$(cd "$(dirname "$0")/../.." && pwd)
lsw=$top/build/tools/lsw
export HOME=${HOME:-/root}
export LSW_ROOT=${LSW_ROOT:-/opt/lsw/current}
insmod "$top/build/module/$(uname -r)/kernel/lsw.ko" loader="$lsw" || exit 1
modprobe ntsync 2>/dev/null
chmod 666 /dev/lsw /dev/ntsync 2>/dev/null

measure() {	# name environment...
	local name=$1
	shift
	for a in ${ARCHS:-64}; do
		# the first run starts the services, so that they are not measured
		env "$@" "$lsw" "$top/build/win/args64.exe" < /dev/null >/dev/null 2>&1
		echo "== $name"
		env "$@" "$lsw" "$top/build/win/bench$a.exe" "${SECONDS_EACH:-1}" 2>&1 | tr -d '\r'
		# starting programs, and files
		[ -n "$NO_FILES" ] || env "$@" "$lsw" "$top/build/win/filebench$a.exe" 2>&1 | tr -d '\r'
	done
	"$lsw" kill
	sleep 1
}
for m in ${*:-lsw ntsync fsync server}; do
	case $m in
	lsw)	measure lsw ;;
	pipes)	measure pipes LSW_PIPES=1 ;;	# lsw without its channels to wineserver
	ntsync)	measure ntsync LSW_DISABLE=1 ;;
	fsync)	measure fsync LSW_DISABLE=1 PROTON_NO_NTSYNC=1 WINEFSYNC=1 ;;
	server)	measure server LSW_DISABLE=1 PROTON_NO_NTSYNC=1 ;;
	esac
done
