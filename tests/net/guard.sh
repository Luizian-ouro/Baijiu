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

wait_for() {	# ticks path what
	local i

	# A bounded wait, with what did not happen when it runs out.  A file that
	# an earlier step must make is not worth waiting minutes for.
	for i in $(seq "$1"); do
		[ -e "$2" ] && return 0
		sleep 0.05
	done
	echo "FAIL $3: $2 did not appear within $(( $1 / 20 )) s"
	status=1
	return 1
}

[ -x "$lsw" ] && [ -x "$net" ] || { echo "run make tools" >&2; exit 2; }

export HOME=$tmp/home LSW_ROOT=$tmp/root
unset LSW_PREFIX WINEPREFIX XDG_DATA_HOME XDG_CONFIG_HOME LSW_NET_ALLOW_L2 \
	LSW_NET_RESOLVECTL LSW_NET_RESOLVCONF LSW_NET_RESOLV_CONF LSW_NET_STATE_DIR \
	LSW_NET_IFACE LSW_NET_TEST_LOG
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
# A helper of a driver that stays until it is stopped.  The shell keeps its
# own command line, which "net status" reports, and takes the sleep with it
# when it is killed: a sleep of its own that outlived the script would keep
# the output pipe of the runner open after this test has ended.
cat > "$tmp/helpers/lsw-net" <<'EOF'
#!/bin/sh
trap 'kill $child 2>/dev/null' TERM
sleep 1000 & child=$!
wait
EOF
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
wait_for 400 "$XDG_RUNTIME_DIR/lsw/prefix.sock" "the session's socket" || :
wait_for 400 "$LSW_ENV_OUT.serve" "wineserver under the session" || :
check "the session passed it to wineserver" sh -c 'grep -qx "LSW_NET_ALLOW_L2=0" "$1.serve"' sh "$LSW_ENV_OUT"
check "and the prefix's setting is not the user's" "$lsw" config set net.allow_l2 true
kill "${pids[-1]}" 2>/dev/null
wait "${pids[-1]}" 2>/dev/null

# ---- net status -----------------------------------------------------

# Which mechanism the resolver line names is decided from the tools and the
# file, so this test says which of each it has.  None of them may be the
# machine's: an empty state directory, no resolvconf and a resolv.conf of the
# test.  Only "net status" runs here; nothing is given to the resolver.
export LSW_NET_STATE_DIR=$tmp/dns-state
export LSW_NET_RESOLVCONF=$tmp/no-resolvconf
export LSW_NET_RESOLV_CONF=$tmp/no-resolv.conf
mkdir -p "$LSW_NET_STATE_DIR"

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

# a resolver that is there but not running: status hears it and then says
# which of the mechanisms that are left would apply the name servers
printf '#!/bin/sh\necho "Failed to get global data: Unit dbus-org.freedesktop.resolve1.service not found." >&2\nexit 1\n' \
	> "$tmp/stub/resolvectl"
check "a resolver that is not running is heard" sh -c \
	'"$1" net status | grep -qF "dbus-org.freedesktop.resolve1.service not found"' sh "$lsw"
check "and with no other mechanism it says so" sh -c \
	'"$1" net status | grep -qF "resolver: none: systemd-resolved is not running, resolvconf is not installed, and $2 cannot be written"' \
	sh "$lsw" "$LSW_NET_RESOLV_CONF"
# openresolv, if it is there, is named as the one that would apply them
printf '#!/bin/sh\nprintf "%s\\n" "resolvconf must not run in this test" >&2\nexit 1\n' \
	> "$tmp/stub-resolvconf"
chmod 755 "$tmp/stub-resolvconf"
export LSW_NET_RESOLVCONF=$tmp/stub-resolvconf
check "status names openresolv when it is there" sh -c \
	'"$1" net status | grep -qF "resolver: openresolv (resolvconf), when it may write; systemd-resolved is not running"' sh "$lsw"
# A resolvectl named by the variable is the path that status runs; the two paths
# are two files, and telling openresolv from systemd's link is done by comparing
# them.  A path that the other one overwrote would be compared with itself, and
# openresolv would never be named while the variable is set.
export LSW_NET_RESOLVECTL=$tmp/stub/resolvectl
check "and names it when resolvectl is named by the variable too" sh -c \
	'"$1" net status | grep -qF "resolver: openresolv (resolvconf), when it may write; systemd-resolved is not running"' sh "$lsw"
unset LSW_NET_RESOLVECTL
# and the marked block, if the file may be written
printf '# the resolver of the test\nnameserver 9.9.9.9\n' > "$tmp/status-resolv.conf"
export LSW_NET_RESOLVCONF=$tmp/no-resolvconf LSW_NET_RESOLV_CONF=$tmp/status-resolv.conf
check "status names the marked block when it may write it" sh -c \
	'"$1" net status | grep -qF "resolver: $2 (a marked block); systemd-resolved is not running"' \
	sh "$lsw" "$tmp/status-resolv.conf"
# systemd's package offers resolvconf as a link to its resolvectl, which does
# not take openresolv's arguments: that is not another mechanism, and status
# must not name it as the one that would apply the name servers.
ln -s "$tmp/stub/resolvectl" "$tmp/resolvconf-link"
export LSW_NET_RESOLVCONF=$tmp/resolvconf-link
check "a resolvconf that is a link to resolvectl is not openresolv" sh -c \
	'"$1" net status | grep -qF "resolver: openresolv" && exit 1; exit 0' sh "$lsw"
check "and the marked block is named instead" sh -c \
	'"$1" net status | grep -qF "resolver: $2 (a marked block); systemd-resolved is not running"' \
	sh "$lsw" "$tmp/status-resolv.conf"
export LSW_NET_RESOLVCONF=$tmp/no-resolvconf
export LSW_NET_RESOLV_CONF=$tmp/no-resolv.conf

# and one that is not installed at all
mkdir -p "$tmp/stub-noresolv"
cp "$tmp/stub/ip" "$tmp/stub-noresolv/ip"
chmod 755 "$tmp/stub-noresolv/ip"
check "a machine without resolvectl" sh -c 'PATH="$1" "$2" net status' sh "$tmp/stub-noresolv" "$lsw"
check "says no mechanism is left" sh -c \
	'PATH="$1" "$2" net status | grep -qF "resolver: none: systemd-resolved is not running, resolvconf is not installed, and $3 cannot be written"' \
	sh "$tmp/stub-noresolv" "$lsw" "$LSW_NET_RESOLV_CONF"
check "and names none" sh -c \
	'PATH="$1" "$2" net status | sed -n "/^dns:/,/^helpers:/p" | grep -qx "  (none)"' sh "$tmp/stub-noresolv" "$lsw"

# ---- what lsw-net tells the resolver --------------------------------
#
# lsw-net starts the resolver by its absolute path, and naming an interface
# takes CAP_NET_ADMIN: neither a fake in PATH nor the module can stand in for
# those.  dns_shim.c answers the interface and writes down the arguments of
# each start of resolvectl, so these checks need neither systemd-resolved nor
# root.  Every line of its log is one start: the path and then the arguments.
#
# After a resolvectl that fails, lsw-net tries openresolv and then a marked
# block of resolv.conf.  Both of those are kept in this test: a state
# directory, a resolv.conf and a resolvconf path of its own, so that neither
# the machine's resolvconf nor its /etc/resolv.conf can be reached.
resolve=$tmp/resolvectl.log
export LSW_NET_STATE_DIR=$tmp/shim-state LSW_NET_RESOLV_CONF=$tmp/shim-resolv.conf \
	LSW_NET_RESOLVCONF=$tmp/no-resolvconf
reset_dns() {
	rm -rf "$tmp/shim-state" "$tmp/shim-link.conf"
	mkdir -p "$tmp/shim-state"
	printf '# the resolver of the test\nnameserver 9.9.9.9\n' > "$tmp/shim-resolv.conf"
	rm -f "$resolve"
	: > "$resolve"
}
if command -v "${CC:-cc}" > /dev/null; then
	"${CC:-cc}" -shared -fPIC -o "$tmp/dns_shim.so" "$top/tests/net/dns_shim.c" || status=1
	export LD_PRELOAD=$tmp/dns_shim.so LSW_TEST_EXEC_LOG=$resolve
	reset_dns
	check_status "the name servers of both families" 0 "$net" dns 10.213.0.53 2001:db8::53 search corp.example
	check "resolvectl was given them for the adapter" sh -c '
		grep -qxF "/usr/bin/resolvectl|resolvectl|dns|lsw0|10.213.0.53|2001:db8::53" "$1" &&
		grep -qxF "/usr/bin/resolvectl|resolvectl|domain|lsw0|corp.example" "$1"' sh "$resolve"
	reset_dns
	check_status "no name servers and no domains" 0 "$net" dns
	check "both lists are cleared, not left as they were" sh -c '
		grep -qxF "/usr/bin/resolvectl|resolvectl|dns|lsw0|" "$1" &&
		grep -qxF "/usr/bin/resolvectl|resolvectl|domain|lsw0|" "$1"' sh "$resolve"
	check_status "a name server that is not an address" 22 "$net" dns 10.213.0.53 not.an.address
	reset_dns
	# resolvectl fails: openresolv is not here, so the marked block takes over
	check_status "a resolver that fails" 0 env LSW_TEST_EXEC_STATUS=1 "$net" dns 10.213.0.53
	check "and it was tried once" sh -c '
		[ "$(grep -c . "$1")" = 1 ] &&
		grep -qxF "/usr/bin/resolvectl|resolvectl|dns|lsw0|10.213.0.53" "$1"' sh "$resolve"
	check "the marked block took the server" sh -c 'grep -qxF "nameserver 10.213.0.53" "$1"' \
		sh "$tmp/shim-resolv.conf"
	check "and the record says which mechanism" sh -c 'grep -qxF "mechanism=resolv.conf" "$1"' \
		sh "$tmp/shim-state/if-lsw0"
	reset_dns
	check_status "without resolvectl the block is used" 0 \
		env LSW_NET_RESOLVECTL=$tmp/no-resolvectl "$net" dns 10.213.0.53
	check "and resolvectl was not started" sh -c '[ ! -s "$1" ]' sh "$resolve"
	check "the record names the block" sh -c 'grep -qxF "mechanism=resolv.conf" "$1"' \
		sh "$tmp/shim-state/if-lsw0"
	# and when the block cannot be written either, it fails without touching
	# anything of the machine: a symbolic link is another resolver's file
	reset_dns
	ln -s "$tmp/shim-target" "$tmp/shim-link.conf"
	check_status "a resolver that fails and no block" 95 \
		env LSW_TEST_EXEC_STATUS=1 LSW_NET_RESOLV_CONF=$tmp/shim-link.conf "$net" dns 10.213.0.53
	check "the link is left alone" test -L "$tmp/shim-link.conf"
	check "and the record says not applied" sh -c 'grep -qxF "applied=0" "$1"' \
		sh "$tmp/shim-state/if-lsw0"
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
