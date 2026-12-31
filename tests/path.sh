#!/bin/bash
# The drives of a prefix, named from both sides: lsw mounts and lsw path.
top=$(cd "$(dirname "$0")/.." && pwd)
bin=${BIN:-$top/build/tools}
lsw=$bin/lsw
status=0
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

check() {	# name command...
	local name=$1 out

	shift
	if out=$("$@" 2>&1); then
		echo "PASS $name"
	else
		echo "FAIL $name (status $?)"
		echo "$out" | tail -n 10 | sed 's/^/     /'
		status=1
	fi
}

check_output() {	# name expected command...
	local name=$1 want=$2 out got

	shift 2
	out=$("$@" 2>&1)
	got=$?
	if [ "$got" = 0 ] && [ "$out" = "$want" ]; then
		echo "PASS $name"
	else
		echo "FAIL $name (status $got, got '$out', wanted '$want')"
		status=1
	fi
}

check_status() {	# name status command...
	local name=$1 want=$2 got out

	shift 2
	out=$("$@" 2>&1)
	got=$?
	if [ "$got" = "$want" ]; then
		echo "PASS $name"
	else
		echo "FAIL $name (status $got, wanted $want)"
		echo "$out" | tail -n 10 | sed 's/^/     /'
		status=1
	fi
}

[ -x "$lsw" ] || { echo "no $lsw, run make tools" >&2; exit 2; }

# a prefix with the drives that wineboot makes, and one with a space in its name
prefix=$tmp/prefix
export LSW_PREFIX=$prefix LSW_ROOT=$tmp/root XDG_RUNTIME_DIR=$tmp/run
unset WINEPREFIX XDG_DATA_HOME XDG_CONFIG_HOME
mkdir -p "$prefix/drive_c/windows/system32" "$prefix/dosdevices" "$tmp/space in it/x" \
	"$XDG_RUNTIME_DIR" "$tmp/exists" "$tmp/root/bin"
ln -s ../drive_c "$prefix/dosdevices/c:"
ln -s / "$prefix/dosdevices/z:"
ln -s "$tmp/space in it" "$prefix/dosdevices/d:"
real_prefix=$(realpath "$prefix")

# ---- mounts ---------------------------------------------------------

check_status "mounts" 0 "$lsw" mounts
check "the header" sh -c '"$1" mounts | head -1 | grep -q "^drive  *kind  *windows  *linux  *writable"' sh "$lsw"
check "the link of C:" sh -c '"$1" mounts | grep -q "^c:  *link  *C:\\\\  *$2  *yes"' sh "$lsw" "$real_prefix/drive_c"
# not the writable column: whether / is writable depends on who runs the suite
check "the link of Z:" sh -c '"$1" mounts | grep -q "^z:  *link  *Z:\\\\  */  *"' sh "$lsw"
check "the prefix itself" sh -c '"$1" mounts | grep -q "^c:  *prefix  *C:\\\\  *$2  *yes"' sh "$lsw" "$real_prefix/drive_c"
check "a drive with a space" sh -c '"$1" mounts | grep -q "^d:  *link  *D:\\\\  *$2  *yes"' sh "$lsw" "$tmp/space in it"

# ---- path -----------------------------------------------------------

check_output "C:\\ from Linux" "$real_prefix/drive_c" "$lsw" path --linux 'C:\'
check_output "a file on C:" "$real_prefix/drive_c/windows" "$lsw" path --linux 'C:\windows'
check_output "Z:\\tmp\\x from Linux" /tmp "$lsw" path --linux 'Z:\tmp'
check_output "a path with spaces, from Linux" "$tmp/space in it/x" "$lsw" path --linux 'D:\x'
check_output "and the other way" 'D:\x' "$lsw" path --windows "$tmp/space in it/x"
check_output "a Linux path without a drive of its own" 'Z:\tmp' "$lsw" path --windows /tmp
check_output "C: is not Z: where it belongs" 'C:\windows\system32' "$lsw" path --windows "$real_prefix/drive_c/windows/system32"

# no flag: the shape of the path decides
check_output "a Windows path is turned into a Linux one" /tmp "$lsw" path 'Z:\tmp'
check_output "and a Linux one into a Windows one" 'Z:\tmp' "$lsw" path /tmp

# round trips
check "there and back: C:" sh -c '
	one=$("$1" path --linux "C:\\windows")
	two=$("$1" path --windows "$one")
	test "$two" = "C:\\windows"' sh "$lsw"
check "there and back: a path with spaces" sh -c '
	one=$("$1" path --windows "$2")
	two=$("$1" path --linux "$one")
	test "$two" = "$2"' sh "$lsw" "$tmp/space in it/x"
check "there and back: Z:" sh -c '
	one=$("$1" path --windows /tmp)
	two=$("$1" path --linux "$one")
	test "$two" = /tmp' sh "$lsw"

check_status "a file that is not there" 2 "$lsw" path --windows "$tmp/not there"
check_status "and the same from the other side" 2 "$lsw" path --linux 'C:\not there'
check_status "a drive the prefix does not have" 2 "$lsw" path --linux 'Q:\x'
check_status "not a path at all" 2 "$lsw" path --linux 'nothing'
check_status "too many arguments" 1 "$lsw" path one two

exit $status
