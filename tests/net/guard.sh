#!/bin/bash
# The network guardrails: what a prefix that says no to layer 2 gets, and what
# the launcher and the drivers tell the resolver.  Without Wine, only the host
# side can be tested; the rest says so and exits 2.
#
# The "sh -c" parts are POSIX on purpose: the runner's /bin/sh is dash, where a
# herestring is a syntax error, and this script's own shell is bash.
top=$(cd "$(dirname "$0")/../.." && pwd)
bin=${BIN:-$top/build/tools}
lsw=$bin/lsw
net=$bin/lsw-net
session=$bin/lsw-session
status=0
ran=1
tmp=$(mktemp -d)
pids=()

cleanup()
{
	local p

	for p in "${pids[@]}"; do
		kill "$p" 2>/dev/null
	done
	rm -rf "$tmp"
}
trap cleanup EXIT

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

check_output() {	# name expected command...
	local name=$1 want=$2 out

	shift 2
	out=$("$@" 2>&1)
	if [ "$out" = "$want" ]; then
		echo "PASS $name"
	else
		echo "FAIL $name (got '$out', wanted '$want')"
		status=1
	fi
}

[ -x "$lsw" ] && [ -x "$net" ] || { echo "run make tools" >&2; exit 2; }

export HOME=$tmp/home LSW_ROOT=$tmp/root
unset LSW_PREFIX WINEPREFIX XDG_DATA_HOME XDG_CONFIG_HOME LSW_NET_ALLOW_L2
mkdir -p "$HOME" "$tmp/stub" "$tmp/run" "$LSW_ROOT/bin" "$LSW_ROOT/share/wine/mono" \
	"$LSW_ROOT/share/wine/gecko" "$tmp/prefix/drive_c/windows/system32"
export LSW_PREFIX=$tmp/prefix XDG_RUNTIME_DIR=$tmp/run
# a fake wine that says what it got, and a wineserver that does the same
printf '#!/bin/sh\nenv > "$LSW_ENV_OUT"\nexit 0\n' > "$LSW_ROOT/bin/wine"
printf '#!/bin/sh\nenv > "$LSW_ENV_OUT.serve"\nexit 0\n' > "$LSW_ROOT/bin/wineserver"
chmod 755 "$LSW_ROOT/bin/wine" "$LSW_ROOT/bin/wineserver"
# and what doctor and net status ask: an adapter with an IPv4 and an IPv6
# name server, the way resolvectl prints them
printf '#!/bin/sh\necho "10.213.0.0/24 dev lsw0 proto 76 scope link"\necho "192.168.1.0/24 dev wlan0 proto kernel scope link"\n' > "$tmp/stub/ip"
printf '#!/bin/sh
echo "Global: 192.168.1.1"
echo "Link 2 (eth0): 192.168.1.1"
echo "Link 3 (lsw0): 10.213.0.53 2001:db8::53"
' > "$tmp/stub/resolvectl"
chmod 755 "$tmp/stub/ip" "$tmp/stub/resolvectl"
mkdir -p "$tmp/helpers"
printf '#!/bin/sh\nsleep 1000\n' > "$tmp/helpers/lsw-net"
chmod 755 "$tmp/helpers/lsw-net"
export PATH=$tmp/stub:$LSW_ROOT/bin:$bin:$PATH

# ---- what lsw-net does ----------------------------------------------

for command in frames capture divert; do
	check_status "$command is refused with 0" 13 env LSW_NET_ALLOW_L2=0 "$net" "$command"
	check "and says why" sh -c '
		LSW_NET_ALLOW_L2=0 "$1" "$2" 2>&1 |
			grep -qx "bju-net: layer 2 is disabled for this prefix"' sh "$net" "$command"
done
for command in frames capture divert; do
	check "$command without the variable is not refused" sh -c '
		! "$1" "$2" 2>&1 | grep -q "layer 2 is disabled"' sh "$net" "$command"
done
check "nor with 1" sh -c '
	! LSW_NET_ALLOW_L2=1 "$1" frames 2>&1 | grep -q "layer 2 is disabled"' sh "$net"
check "the other commands do not care" sh -c '
	! LSW_NET_ALLOW_L2=0 "$1" 2>&1 | grep -q "layer 2 is disabled"' sh "$net"

# ---- what the launcher passes on ------------------------------------

export XDG_CONFIG_HOME=$tmp/config LSW_ENV_OUT=$tmp/env
check "default: drivers may have layer 2" "$lsw" wine x
check "the variable is not set" sh -c 'grep -q "^LSW_NET_ALLOW_L2=" "$1" && exit 1
	exit 0' sh "$LSW_ENV_OUT"
check "net.allow_l2 = false" "$lsw" config set net.allow_l2 false
check "the launcher runs" "$lsw" wine x
check "and the variable is 0" sh -c 'grep -qx "LSW_NET_ALLOW_L2=0" "$1"' sh "$LSW_ENV_OUT"
check "true is enough to leave it alone" "$lsw" config set net.allow_l2 true
check "running again" "$lsw" wine x
check "no variable again" sh -c 'grep -q "^LSW_NET_ALLOW_L2=" "$1" && exit 1
	exit 0' sh "$LSW_ENV_OUT"

# the session starts wineserver, so it has to know as well
check "a session for the prefix" sh -c '"$1" wine x >/dev/null 2>&1; exit 0' sh "$lsw"
check "net.allow_l2 = false in the prefix" "$lsw" config set --prefix net.allow_l2 false
"$session" --prefix "$tmp/prefix" --foreground --idle-timeout 0 >/dev/null 2>&1 &
pids+=("$!")
for i in $(seq 100); do
	[ -S "$XDG_RUNTIME_DIR/lsw/prefix.sock" ] && break
	sleep 0.05
done
for i in $(seq 100); do
	[ -f "$LSW_ENV_OUT.serve" ] && break
	sleep 0.05
done
check "the session passed it to wineserver" sh -c 'grep -qx "LSW_NET_ALLOW_L2=0" "$1.serve"' sh "$LSW_ENV_OUT"
check "and the prefix's setting is not the user's" "$lsw" config set net.allow_l2 true
kill "${pids[-1]}" 2>/dev/null
wait "${pids[-1]}" 2>/dev/null

# ---- net status -----------------------------------------------------

"$tmp/helpers/lsw-net" helpers &
pids+=("$!")
sleep 0.2
check "net status" "$lsw" net status
check "the sections" sh -c '"$1" net status | grep -qx "interfaces:" && "$1" net status | grep -qx "routes:" &&
	"$1" net status | grep -qx "dns:" && "$1" net status | grep -qx "helpers:"' sh "$lsw"
check "the route of lsw" sh -c '"$1" net status | grep -q "dev lsw0 proto 76"' sh "$lsw"
check "no other route" sh -c '"$1" net status | grep -q "dev wlan0" && exit 1
	exit 0' sh "$lsw"
check "the global name server" sh -c '"$1" net status | grep -qxF "  Global: 192.168.1.1"' sh "$lsw"
check "an adapter's IPv4 name server" sh -c '"$1" net status | grep -qxF "  Link 2 (eth0): 192.168.1.1"' sh "$lsw"
check "an adapter's IPv4 and IPv6 name servers" sh -c \
	'"$1" net status | grep -qxF "  Link 3 (lsw0): 10.213.0.53 2001:db8::53"' sh "$lsw"
check "the resolver applies them" sh -c \
	'"$1" net status | grep -qxF "  resolver: systemd-resolved; name servers that drivers set are applied"' sh "$lsw"
check "the helper" sh -c '"$1" net status | grep -q "lsw-net helpers"' sh "$lsw"
check "net stop is Windows' own" sh -c '"$1" net stop BITS; test $? = 0' sh "$lsw"

# a resolver that is there but not running says so, and status then says that
# the name servers of drivers are only shown
printf '#!/bin/sh\necho "Failed to get global data: Unit dbus-org.freedesktop.resolve1.service not found." >&2\nexit 1\n' \
	> "$tmp/stub/resolvectl"
check "a resolver that is not running is heard" sh -c \
	'"$1" net status | grep -qF "dbus-org.freedesktop.resolve1.service not found"' sh "$lsw"
check "and its name servers are not used" sh -c \
	'"$1" net status | grep -q "resolver: Linux" &&
	 "$1" net status | grep -q "name servers that drivers set are shown, not used"' sh "$lsw"

# and one that is not installed at all
mkdir -p "$tmp/stub-noresolv"
cp "$tmp/stub/ip" "$tmp/stub-noresolv/ip"
chmod 755 "$tmp/stub-noresolv/ip"
check "a machine without resolvectl" sh -c 'PATH="$1" "$2" net status' sh "$tmp/stub-noresolv" "$lsw"
check "says the name servers are not used" sh -c \
	'PATH="$1" "$2" net status | grep -q "name servers that drivers set are shown, not used"' sh "$tmp/stub-noresolv" "$lsw"
check "and names none" sh -c \
	'PATH="$1" "$2" net status | sed -n "/^dns:/,/^helpers:/p" | grep -qx "  (none)"' sh "$tmp/stub-noresolv" "$lsw"

# ---- what lsw-net tells the resolver --------------------------------
#
# lsw-net starts the resolver by its absolute path, and naming an interface
# takes CAP_NET_ADMIN: neither a fake in PATH nor the module can stand in for
# those.  dns_shim.c answers the interface and writes down the arguments of
# each start of resolvectl, so these checks need neither systemd-resolved nor
# root.  Every line of its log is one start: the path and then the arguments.
resolve=$tmp/resolvectl.log
if command -v "${CC:-cc}" > /dev/null; then
	"${CC:-cc}" -shared -fPIC -o "$tmp/dns_shim.so" "$top/tests/net/dns_shim.c" || status=1
	export LD_PRELOAD=$tmp/dns_shim.so LSW_TEST_EXEC_LOG=$resolve
	rm -f "$resolve"
	check_status "the name servers of both families" 0 "$net" dns 10.213.0.53 2001:db8::53 search corp.example
	check "resolvectl was given them for the adapter" sh -c '
		grep -qxF "/usr/bin/resolvectl|resolvectl|dns|lsw0|10.213.0.53|2001:db8::53" "$1" &&
		grep -qxF "/usr/bin/resolvectl|resolvectl|domain|lsw0|corp.example" "$1"' sh "$resolve"
	rm -f "$resolve"
	check_status "no name servers and no domains" 0 "$net" dns
	check "both lists are cleared, not left as they were" sh -c '
		grep -qxF "/usr/bin/resolvectl|resolvectl|dns|lsw0|" "$1" &&
		grep -qxF "/usr/bin/resolvectl|resolvectl|domain|lsw0|" "$1"' sh "$resolve"
	check_status "a name server that is not an address" 22 "$net" dns 10.213.0.53 not.an.address
	rm -f "$resolve"
	check_status "a resolver that fails" 5 env LSW_TEST_EXEC_STATUS=1 "$net" dns 10.213.0.53
	check "and it was tried once" sh -c '
		[ "$(grep -c . "$1")" = 1 ] &&
		grep -qxF "/usr/bin/resolvectl|resolvectl|dns|lsw0|10.213.0.53" "$1"' sh "$resolve"
	check_status "a resolver that is not installed" 2 env LSW_TEST_EXEC_STATUS=127 "$net" dns 10.213.0.53
	unset LD_PRELOAD LSW_TEST_EXEC_LOG
else
	echo "SKIP what lsw-net tells the resolver: no C compiler"
fi

# ---- with Wine -------------------------------------------------------

if ${LSW_WINE:-/opt/lsw/current/bin/wine} --version 2>/dev/null | grep -q '^wine-'; then
	unset LSW_PREFIX LSW_ROOT LSW_ENV_OUT
	check "a prefix for Wine" "$lsw" create nettest
	check "the configuration" "$lsw" config set --prefix net.allow_l2 false
	check "a protocol driver cannot register" sh -c '
		"$1" cmd /c netcfg -c p -i testprot 2>&1 | grep -qi "denied\|refused" || exit 1' sh "$lsw"
	check "and with allow_l2 it can" sh -c '
		"$1" config set --prefix net.allow_l2 true
		"$1" cmd /c netcfg -c p -i testprot' sh "$lsw"
	"$lsw" remove nettest --force >/dev/null 2>&1
else
	echo "SKIP the checks with Wine: no wine in /opt/lsw/current (make install-user)"
	ran=0
fi

[ "$status" = 0 ] || exit 1
[ "$ran" = 1 ] || exit 2
exit 0
