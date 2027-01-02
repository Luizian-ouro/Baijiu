#!/bin/bash
# What the two sides see of each other: the PATH, the directory, the variables
# that LSWENV passes, and unix.exe.  Without Wine, only what the launcher hands
# to it can be tested; the rest says so and exits 2.
top=$(cd "$(dirname "$0")/.." && pwd)
bin=${BIN:-$top/build/tools}
lsw=$bin/lsw
status=0
ran=1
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

has_line() {	# name expected-line command...
	local name=$1 want=$2 out key=${2%%=*}

	shift 2
	out=$("$@" 2>&1)
	if grep -qxF -- "$want" <<< "$out"; then
		echo "PASS $name"
	else
		echo "FAIL $name: no line \"$want\", but"
		grep -- "^$key=" <<< "$out" | sed 's/^/     /'
		status=1
	fi
}

lacks() {	# name pattern command...
	local name=$1 pattern=$2 out

	shift 2
	out=$("$@" 2>&1)
	if grep -q -- "$pattern" <<< "$out"; then
		echo "FAIL $name: \"$pattern\" is there"
		grep -- "$pattern" <<< "$out" | sed 's/^/     /'
		status=1
	else
		echo "PASS $name"
	fi
}

# a Linux path as a Windows program sees it
dos() { printf 'Z:%s' "$1" | tr '/' '\\'; }

[ -x "$lsw" ] || { echo "no $lsw, run make tools" >&2; exit 2; }

export HOME=$tmp/home LSW_ROOT=$tmp/root
unset LSW_PREFIX WINEPREFIX XDG_DATA_HOME XDG_CONFIG_HOME WINEPATH LSWENV
mkdir -p "$HOME" "$LSW_ROOT/bin" "$LSW_ROOT/share/lsw" "$LSW_ROOT/share/wine/mono" \
	"$LSW_ROOT/share/wine/gecko" "$tmp/stub" "$tmp/prefix/drive_c/windows/system32" \
	"$tmp/prefix/drive_c/windows/syswow64"
export LSW_PREFIX=$tmp/prefix
# instead of Wine: what it would be given
printf '#!/bin/sh\nfor a; do printf "arg=[%%s]\\n" "$a"; done\nenv\n' > "$LSW_ROOT/bin/wine"
chmod 755 "$LSW_ROOT/bin/wine"
# the two commands that a prefix gets
printf 'MZ64' > "$LSW_ROOT/share/lsw/unix64.exe"
printf 'MZ32' > "$LSW_ROOT/share/lsw/unix32.exe"
export PATH=$tmp/stub:/usr/bin:/bin

# ---- the PATH that Windows programs get ------------------------------

# /bin is /usr/bin here, so it comes out once
windows="C:\\windows\\system32;C:\\windows;C:\\windows\\system32\\WindowsPowerShell\\v1.0"
has_line "the directories of Linux follow those of Windows" \
	"WINEPATH=$windows;$(dos "$LSW_ROOT/bin");$(dos "$tmp/stub");$(dos /usr/bin)" \
	"$lsw" wine x
has_line "the directory of the shell is where the program starts" "PWD=$PWD" "$lsw" wine x
check "the same directory is not there twice" sh -c '
	"$1" wine x | sed -n "s/^WINEPATH=//p" | tr ";" "\n" | sort | uniq -d | grep -q . && exit 1
	exit 0' sh "$lsw"
lacks "a directory that is not there" "^WINEPATH=.*nowhere" \
	env PATH="$tmp/stub:/nowhere:/usr/bin" "$lsw" wine x

export XDG_CONFIG_HOME=$tmp/config
check "interop.append_linux_path = false" "$lsw" config set interop.append_linux_path false
has_line "no Z: with it off" "WINEPATH=$windows" "$lsw" wine x
lacks "and nothing that looks like one" "^WINEPATH=.*Z:" "$lsw" wine x
check "back on" "$lsw" config set interop.append_linux_path true

# ---- LSWENV ----------------------------------------------------------

has_line "a variable as it is" "LSW_TEST_COPY=hello" \
	env LSWENV=LSW_TEST_COPY LSW_TEST_COPY=hello "$lsw" wine x
has_line "a path on Z:" "LSW_TEST_PATH=$(dos /usr/bin)" \
	env LSWENV=LSW_TEST_PATH/p LSW_TEST_PATH=/usr/bin "$lsw" wine x
has_line "both at once" "LSW_TEST_COPY=hello" \
	env LSWENV=LSW_TEST_COPY,LSW_TEST_PATH/p LSW_TEST_COPY=hello LSW_TEST_PATH=/usr/bin "$lsw" wine x
lacks "nothing for a name that is not set" "^LSW_NOT_SET=" env LSWENV=LSW_NOT_SET "$lsw" wine x
has_line "a variable of Linux is not touched with /p only" "LSW_OTHER=keep" \
	env LSWENV=LSW_TEST_PATH/p LSW_OTHER=keep LSW_TEST_PATH=/usr/bin "$lsw" wine x

# ---- unix.exe in the prefix -----------------------------------------

check "the prefix got unix.exe" sh -c '"$1" wine x >/dev/null 2>&1; test -f "$2"' sh "$lsw" \
	"$LSW_PREFIX/drive_c/windows/system32/unix.exe"
check "the 64-bit one" test "$(cat "$LSW_PREFIX/drive_c/windows/system32/unix.exe")" = MZ64
check "and the 32-bit one" test "$(cat "$LSW_PREFIX/drive_c/windows/syswow64/unix.exe")" = MZ32

# ---- with Wine -------------------------------------------------------

if ${LSW_WINE:-/opt/lsw/current/bin/wine} --version 2>/dev/null | grep -q '^wine-'; then
	unset LSW_PREFIX LSW_ROOT
	if "$lsw" create live >/dev/null 2>&1 && [ -d "$HOME/.local/share/lsw/prefixes/live" ]; then
		check "unix /bin/echo hi" sh -c '"$1" cmd /c unix /bin/echo hi | grep -qx hi' sh "$lsw"
		check "the exit status of the program" sh -c '"$1" cmd /c unix /bin/false; test $? = 1' sh "$lsw"
		check "Z: mapped with -p" sh -c '"$1" cmd /c unix -p /bin/echo Z:\\tmp\\x | grep -qx /tmp/x' sh "$lsw"
		check "the PATH inside cmd has the directories of Linux" \
			sh -c '"$1" cmd /c echo %PATH% | tr ";" "\n" | grep -q "^Z:"' sh "$lsw"
		check "and not when interop.append_linux_path is false" sh -c '
			"$1" config set interop.append_linux_path false
			"$1" cmd /c echo %PATH% | tr ";" "\n" | grep -q "^Z:" && exit 1
			"$1" config set interop.append_linux_path true
			exit 0' sh "$lsw"
		"$lsw" remove live --force >/dev/null 2>&1
	else
		echo "FAIL the prefix for Wine could not be made"
		status=1
	fi
else
	echo "SKIP the checks with Wine: no wine in /opt/lsw (make install-user)"
	ran=0
fi

[ "$status" = 0 ] || exit 1
[ "$ran" = 1 ] || exit 2
exit 0
