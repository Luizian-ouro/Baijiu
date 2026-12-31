#!/bin/bash
# The commands of the launcher, against a temporary data directory: the prefixes,
# the configuration, the session, doctor and version.  Wine is faked, so this
# needs neither root nor wine, but tar with zstd for export and import.
top=$(cd "$(dirname "$0")/.." && pwd)
bin=${BIN:-$top/build/tools}
lsw=$bin/lsw
status=0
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
		echo "$out" | tail -n 20 | sed 's/^/     /'
		status=1
	fi
}

# the same, for a command that has to fail with a given status
check_status() {	# name status command...
	local name=$1 want=$2 got out

	shift 2
	out=$("$@" 2>&1)
	got=$?
	if [ "$got" = "$want" ]; then
		echo "PASS $name"
	else
		echo "FAIL $name (status $got, wanted $want)"
		echo "$out" | tail -n 20 | sed 's/^/     /'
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

[ -x "$lsw" ] || { echo "no $lsw, run make tools" >&2; exit 2; }

tmp_bin=$tmp/bin
export XDG_DATA_HOME=$tmp/data
export XDG_CONFIG_HOME=$tmp/config
export XDG_RUNTIME_DIR=$tmp/run
export LSW_ROOT=$tmp/lsw
export LSW_TEST_LOG=$tmp/log
mkdir -p "$tmp_bin" "$XDG_RUNTIME_DIR" "$LSW_ROOT/bin" "$LSW_ROOT/share/lsw"
cp "$top/scripts/versions.sh" "$LSW_ROOT/share/lsw/versions.sh"
: > "$LSW_TEST_LOG"
: > "$LSW_TEST_LOG.env"

# a prefix, as wineboot makes one
cat > "$LSW_ROOT/bin/wineboot" <<'EOF'
#!/bin/sh
echo "wineboot $*" >> "$LSW_TEST_LOG"
mkdir -p "$WINEPREFIX/drive_c/windows" "$WINEPREFIX/dosdevices"
ln -sfn ../drive_c "$WINEPREFIX/dosdevices/c:"
printf 'WINE REGISTRY Version 2\n\n#arch=win64\n' > "$WINEPREFIX/system.reg"
printf 'WINE REGISTRY Version 2\n\n[Software\\\\Wine] 1\n"Version"="win10"\n' > "$WINEPREFIX/user.reg"
exit 0
EOF
cat > "$LSW_ROOT/bin/wine" <<'EOF'
#!/bin/sh
echo "wine $*" >> "$LSW_TEST_LOG"
[ -n "$WINEDEBUG" ] && echo "$WINEDEBUG" >> "$LSW_TEST_LOG.env"
case $1 in
*services.exe) exec sleep 1000 ;;
esac
exit 0
EOF
cat > "$LSW_ROOT/bin/wineserver" <<'EOF'
#!/bin/sh
echo "wineserver $*" >> "$LSW_TEST_LOG"
exit 0
EOF
cat > "$LSW_ROOT/bin/lsw-net" <<'EOF'
#!/bin/sh
exit 0
EOF
# the tools that doctor asks
cat > "$tmp_bin/dkms" <<'EOF'
#!/bin/sh
echo "lsw/$(cat "$LSW_ROOT/share/lsw/version"), $(uname -r), x86_64: installed"
EOF
cat > "$tmp_bin/vulkaninfo" <<'EOF'
#!/bin/sh
echo "Vulkan Instance Version: 1.3.280"
echo "apiVersion = 1.3.280 (VK_MAKE_API_VERSION(0, 1, 3, 280))"
EOF
cat > "$tmp_bin/getcap" <<'EOF'
#!/bin/sh
echo "$1 cap_net_admin,cap_net_raw,cap_bpf=ep"
EOF
cat > "$tmp_bin/fc-list" <<'EOF'
#!/bin/sh
echo "/usr/share/fonts/noto/NotoSansCJK-Regular.ttc: Noto Sans CJK SC"
EOF
cat > "$tmp_bin/dmesg" <<'EOF'
#!/bin/sh
exit 0
EOF
cat > "$tmp_bin/systemctl" <<'EOF'
#!/bin/sh
echo "systemctl $*" >> "$LSW_TEST_LOG"
exit 0
EOF
printf '%s\n' "$(cat "$top/VERSION")" > "$LSW_ROOT/share/lsw/version"
chmod 755 "$LSW_ROOT/bin/"* "$tmp_bin/"*
export PATH=$tmp_bin:$LSW_ROOT/bin:$bin:$PATH

# ---- the prefixes ---------------------------------------------------

check_status "no prefixes yet" 0 "$lsw" list
check "the default prefix is there from the start" sh -c '"$1" list | grep -q "^\* default"' sh "$lsw"
check_status "create" 0 "$lsw" create work --winver 10
check_status "the same name again is refused" 2 "$lsw" create work
check_status "a name with a space" 1 "$lsw" create "bad name"
check_status "a Windows version that is not one" 1 "$lsw" create other --winver 9
check "wineboot ran" grep -q "wineboot -u" "$LSW_TEST_LOG"
check "the Windows version was set" grep -q 'reg add HKCU\\Software\\Wine /v Version /d win10 /f' "$LSW_TEST_LOG"
check_status "list" 0 "$lsw" list
check "list names the prefix" sh -c '"$1" list | grep -qw work' sh "$lsw"
check "list knows the architecture" sh -c '"$1" list | grep -qw win64' sh "$lsw"

check_output "the default prefix" default "$lsw" default
check_status "a default that is not there" 2 "$lsw" default nope
check_status "choosing the default" 0 "$lsw" default work
check_output "and it is remembered" work "$lsw" default

# ---- the configuration ----------------------------------------------

check_output "a built-in default" true "$lsw" config get net.allow_l2
check_status "a key that is not there" 2 "$lsw" config get nope.nope
check_status "not a key" 1 "$lsw" config get nope
check_status "set" 0 "$lsw" config set net.allow_l2 false
check_output "and it changed" false "$lsw" config get net.allow_l2
check "list shows the effective value" sh -c '"$1" config list | grep -qx "net.allow_l2 = false"' sh "$lsw"
check_status "an unknown key is kept" 0 "$lsw" config set mine.thing one
check_output "and can be read" one "$lsw" config get mine.thing
check "it is in the file" grep -qx "thing = one" "$XDG_CONFIG_HOME/lsw/config"
check "the keys come out alphabetically" sh -c '
	section=
	while read -r line; do
		case $line in
		"["*) section=${line#[}; section=${section%]}; last= ;;
		*=*)
			key=${line%% =*}
			if [ -n "$last" ] && [ "$(printf "%s\n%s\n" "$last" "$key" | sort -c 2>/dev/null)" ]; then :; fi
			if [ -n "$last" ] && [ "$last" \> "$key" ]; then echo "out of order: $last, $key"; exit 1; fi
			last=$key ;;
		esac
	done < "${1:-/dev/null}"' sh "$XDG_CONFIG_HOME/lsw/config"
check_output "the environment comes first" 0 env LSW_NET_ALLOW_L2=0 "$lsw" config get net.allow_l2

# a setting of one prefix covers the whole file's
check_status "a prefix's own setting" 0 "$lsw" config set --prefix net.allow_l2 true
check "it went to the prefix" test -f "$XDG_DATA_HOME/lsw/prefixes/work/lsw.conf"
check_output "and it wins" true "$lsw" config get net.allow_l2
check_output "unless the environment says otherwise" 0 env LSW_NET_ALLOW_L2=0 "$lsw" config get net.allow_l2
check_status "back to the user's" 0 "$lsw" config set net.allow_l2 false

# ---- version and doctor ---------------------------------------------

check_status "version" 0 "$lsw" version
check "version names the pins" sh -c '"$1" version | grep -q "$2"' sh "$lsw" "$(sed -n 's/^WINE_REV=\([^ 	]*\).*/\1/p' "$top/scripts/versions.sh")"
check_status "doctor fails without the module" 2 "$lsw" doctor
check "doctor has one line per check" test "$("$lsw" doctor | wc -l)" = 12
check "every line starts with ok, warn or fail" sh -c '"$1" doctor | awk "\$1 != \"ok\" && \$1 != \"warn\" && \$1 != \"fail\" { exit 1 }"' sh "$lsw"
check "doctor names every check" sh -c '
	"$1" doctor | sed "s/^[a-z]* *//; s/:.*//" | sort > "$2/got"
	printf "%s\n" kernel module ftrace dkms hw net vulkan fonts prefix session wineserver dmesg | sort > "$2/want"
	diff -u "$2/want" "$2/got"' sh "$lsw" "$tmp"
check "doctor finds what works" sh -c '"$1" doctor | grep -qx "ok   vulkan: Vulkan 1.3"' sh "$lsw"
check "and what does not" sh -c '"$1" doctor | grep -q "^fail module: no /dev/lsw"' sh "$lsw"
check_status "doctor --json" 2 "$lsw" doctor --json
check "the JSON has every check" test "$("$lsw" doctor --json | grep -o '"name"' | wc -l)" = 12
check "the JSON is one line" test "$("$lsw" doctor --json | wc -l)" = 1

# ---- the session ----------------------------------------------------

check_status "status of a session that is not there" 2 "$lsw" session status
check_status "enable needs systemd" 2 "$lsw" session enable
check_status "start" 0 "$lsw" session start
check_status "status" 0 "$lsw" session status
check "it says running" sh -c '"$1" session status | grep -q "^running work"' sh "$lsw"
check "the socket is there" test -S "$XDG_RUNTIME_DIR/lsw/work.sock"
check_status "stop" 0 "$lsw" session stop
check_status "and it is gone" 2 "$lsw" session status
check "no socket is left" test ! -e "$XDG_RUNTIME_DIR/lsw/work.sock"

# with a manager, the unit does it
mkdir -p "$XDG_RUNTIME_DIR/systemd"
: > "$XDG_RUNTIME_DIR/systemd/private"
check_status "enable" 0 "$lsw" session enable
check_status "disable" 0 "$lsw" session disable
check "systemctl was asked" grep -q "systemctl --user enable lsw-session@work" "$LSW_TEST_LOG"
rm -rf "$XDG_RUNTIME_DIR/systemd"

# ---- the services ---------------------------------------------------

check_status "list asks sc for all services" 0 "$lsw" service list
check "the arguments of list" grep -q "^wine sc query type= service state= all$" "$LSW_TEST_LOG"
check_status "start" 0 "$lsw" service start Spooler
check "it runs sc start" grep -q "^wine sc start Spooler$" "$LSW_TEST_LOG"
check_status "stop" 0 "$lsw" service stop Spooler
check "it runs sc stop" grep -q "^wine sc stop Spooler$" "$LSW_TEST_LOG"
check_status "query" 0 "$lsw" service query Spooler
check "it runs sc query" grep -q "^wine sc query Spooler$" "$LSW_TEST_LOG"
check_status "config keeps its arguments" 0 "$lsw" service config Spooler start= demand
check "it runs sc config" grep -q "^wine sc config Spooler start= demand$" "$LSW_TEST_LOG"
check_status "no subcommand" 1 "$lsw" service
check_status "an unknown one" 1 "$lsw" service nope
check_status "start without a name" 1 "$lsw" service start

# ---- tracing --------------------------------------------------------

check_status "trace" 0 "$lsw" trace
check "trace names the prefix" sh -c '"$1" trace | grep -q "^prefix:"' sh "$lsw"
check_status "trace --json" 0 "$lsw" trace --json
check "the JSON has a prefix" sh -c '"$1" trace --json | grep -q "\"prefix\":"' sh "$lsw"
check "the JSON is one line" test "$("$lsw" trace --json | wc -l)" = 1
check_status "channels need a program" 1 "$lsw" trace --channels +relay
check_status "an argument that is not one" 1 "$lsw" trace nope
check_status "a program with channels" 0 "$lsw" trace --channels +relay -- cmd
check "the channels reach wine" grep -q '^+relay$' "$LSW_TEST_LOG.env"

# a process that belongs to a prefix is listed with what it is
pref=$tmp/trace-prefix
mkdir -p "$pref"
WINEPREFIX=$pref bash -c 'exec -a "C:\windows\system32\winedevice.exe" sleep 5' &
trace_pid=$!
sleep 0.2
check "a driver host is listed" sh -c 'LSW_PREFIX=$1 "$2" trace | grep -q "driver .*winedevice.exe"' sh "$pref" "$lsw"
check "and it is in the JSON" sh -c 'LSW_PREFIX=$1 "$2" trace --json | grep -q "\"kind\":\"driver\""' sh "$pref" "$lsw"
kill "$trace_pid" 2>/dev/null
wait "$trace_pid" 2>/dev/null

# ---- export and import ----------------------------------------------

check_status "export" 0 "$lsw" export work "$tmp/work.tar.zst"
check "the archive is there" test -s "$tmp/work.tar.zst"
check_status "export of nothing" 2 "$lsw" export nope "$tmp/nope.tar.zst"
check_status "import" 0 "$lsw" import "$tmp/work.tar.zst" copy --winver 11
check "import made a prefix" test -d "$XDG_DATA_HOME/lsw/prefixes/copy/drive_c/windows"
check "the Windows version of the copy" grep -q 'reg add HKCU\\Software\\Wine /v Version /d win11 /f' "$LSW_TEST_LOG"
check_status "import onto a name that is taken" 2 "$lsw" import "$tmp/work.tar.zst" copy
check_status "import of nothing" 2 "$lsw" import "$tmp/nope.tar.zst" third

# ---- removing -------------------------------------------------------

check_status "the default prefix is not removed" 2 "$lsw" remove work
check_status "unless it is forced" 0 "$lsw" remove --force work
check "it is gone" test ! -e "$XDG_DATA_HOME/lsw/prefixes/work"
check_status "removing it again" 2 "$lsw" remove work
check_status "removing the other one" 0 "$lsw" remove copy

# ---- what was there before ------------------------------------------

# without the module, status says so and exits 1
check_status "status still works" 1 "$lsw" status
check_status "version of the launcher" 0 "$lsw" --version
check_status "usage" 2 "$lsw"

exit $status
