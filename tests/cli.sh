#!/bin/bash
# The commands of the launcher, against a temporary data directory: the prefixes,
# the configuration, the session, doctor, version and installing.  Wine is faked,
# and so are the package managers, curl, sudo and mokutil, so this needs neither
# root nor wine nor the network, but tar with zstd for export, import and bundles.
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
# a device node that is not there, so that doctor and status see no module even
# on a machine that has one loaded
export LSW_DEVICE=$tmp/dev/lsw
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
cat > "$LSW_ROOT/bin/bju-net" <<'EOF'
#!/bin/sh
exit 0
EOF
# the tools that doctor asks
cat > "$tmp_bin/dkms" <<'EOF'
#!/bin/sh
echo "lsw/$(cat "$LSW_ROOT/share/lsw/version"), $(uname -r), x86_64: installed"
EOF
# the key that signed a module, as kmod reports it: nothing when it is unsigned
cat > "$tmp_bin/modinfo" <<'EOF'
#!/bin/sh
[ "$1 $2" = "-F signer" ] || exit 1
printf '%s\n' "${LSW_TEST_SIGNER:-}"
exit 0
EOF
# the questions doctor asks about the signing key, answered from the environment;
# parse options like mokutil's getopt_long: --test-key takes a required argument,
# and --mokx is a flag that can appear anywhere
cat > "$tmp_bin/mokutil" <<'EOF'
#!/bin/sh
key=
mokx=0
while [ $# -gt 0 ]; do
	case $1 in
	--test-key)
		[ $# -ge 2 ] || exit 1
		key=$2
		shift 2 ;;
	--test-key=*)
		key=${1#--test-key=}
		shift ;;
	-t)
		[ $# -ge 2 ] || exit 1
		key=$2
		shift 2 ;;
	-t?*)
		key=${1#-t}
		shift ;;
	--mokx|-X)
		mokx=1
		shift ;;
	-m|--mok)
		shift ;;
	-*)
		exit 1 ;;
	*)
		shift ;;	# positional arguments are left over, as getopt leaves them
	esac
done
[ -n "$key" ] || exit 1
if [ "$mokx" = 1 ]; then
	echo "$key ${LSW_TEST_MOKX:-is not enrolled}"
else
	echo "$key ${LSW_TEST_ENROLMENT:-is not enrolled}"
fi
exit 0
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
# the USB/IP tool, with one host and one device that are there and one of each that are not
cat > "$tmp_bin/usbip" <<'EOF'
#!/bin/sh
echo "usbip $*" >> "$LSW_TEST_LOG"
case "$*" in
"port")
	echo "Imported USB devices"
	echo "Port 00: <Port in Use> at High Speed(480Mbps)"
	exit 0 ;;
"list -r goodhost")
	echo "Exportable USB devices"
	echo " - 1-1: Example device"
	exit 0 ;;
"list -r badhost")
	echo "usbip: error: unable to connect to badhost"
	exit 1 ;;
"attach -r goodhost -b 1-1")
	exit 0 ;;
"attach -r goodhost -b 9-9")
	echo "usbip: error: device 9-9 is not exported"
	exit 1 ;;
"detach -p 00")
	echo "usbip: info: Port 00 is now detached"
	exit 0 ;;
"detach -p 99")
	echo "usbip: error: there is no port 99"
	exit 1 ;;
"bind -b 1-1")
	echo "usbip: info: bind device on busid 1-1: complete"
	exit 0 ;;
"bind -b 9-9")
	echo "usbip: error: device 9-9 not found"
	exit 1 ;;
"unbind -b 1-1")
	echo "usbip: info: unbind device on busid 1-1: complete"
	exit 0 ;;
"unbind -b 9-9")
	echo "usbip: error: device 9-9 is not bound"
	exit 1 ;;
*)
	echo "usbip: error: unexpected arguments: $*"
	exit 1 ;;
esac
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
check "doctor has one line per check" test "$("$lsw" doctor | wc -l)" = 14
check "every line starts with ok, warn or fail" sh -c '"$1" doctor | awk "\$1 != \"ok\" && \$1 != \"warn\" && \$1 != \"fail\" { exit 1 }"' sh "$lsw"
check "doctor names every check" sh -c '
	"$1" doctor | sed "s/^[a-z]* *//; s/:.*//" | sort > "$2/got"
	printf "%s\n" kernel module signing ftrace dkms hw net vulkan fonts prefix session wineserver watchdog dmesg | sort > "$2/want"
	diff -u "$2/want" "$2/got"' sh "$lsw" "$tmp"
check "doctor finds what works" sh -c '"$1" doctor | grep -qx "ok   vulkan: Vulkan 1.3"' sh "$lsw"
check "and what does not" sh -c '"$1" doctor | grep -qF "fail module: no $2:"' sh "$lsw" "$LSW_DEVICE"
check_status "doctor --json" 2 "$lsw" doctor --json
check "the JSON has every check" test "$("$lsw" doctor --json | grep -o '"name"' | wc -l)" = 14
check "the JSON is one line" test "$("$lsw" doctor --json | wc -l)" = 1

# ---- a helper that hangs --------------------------------------------
#
# capture_tool bounds every helper that a report runs; the bound is one
# LSW_TOOL_TIMEOUT for the test, the helper and its children are killed, and
# the report says that it did not answer instead of hanging.

mkdir -p "$tmp/hangbin" "$tmp/net-state"
cat > "$tmp/sleepy-tool" <<'EOF'
#!/bin/sh
sleep 30 </dev/null >/dev/null 2>&1 &
echo $! >> "$LSW_TEST_LOG.hang.pids"
wait
EOF
chmod 755 "$tmp/sleepy-tool"
cp "$tmp/sleepy-tool" "$tmp/hangbin/dkms"
chmod 755 "$tmp/hangbin/dkms"
printf '# the resolver of the test\nnameserver 9.9.9.9\n' > "$tmp/net-resolv.conf"
: > "$tmp/log.hang.pids"
start=$(date +%s%N)
out=$(timeout 5 env LSW_TOOL_TIMEOUT=1 LSW_NET_RESOLVECTL="$tmp/sleepy-tool" \
	LSW_NET_STATE_DIR="$tmp/net-state" LSW_NET_RESOLV_CONF="$tmp/net-resolv.conf" \
	LSW_NET_RESOLVCONF="$tmp/no-resolvconf" "$lsw" net status 2>&1)
rc=$?
elapsed_ms=$(( ($(date +%s%N) - start) / 1000000 ))
check "net status returns when resolvectl hangs" test "$rc" = 0
check "and says resolvectl did not answer" sh -c \
	'printf "%s\n" "$1" | grep -qF "resolvectl did not answer within 1 s"' sh "$out"
check "and does not wait for the 30 s sleep" test "$elapsed_ms" -lt 3000
check "the hung resolvectl is killed" sh -c '
	for p in $(cat "$1"); do
		kill -0 "$p" 2>/dev/null && exit 1
	done
	exit 0' sh "$tmp/log.hang.pids"

: > "$tmp/log.hang.pids"
start=$(date +%s%N)
out=$(timeout 5 env LSW_TOOL_TIMEOUT=1 PATH="$tmp/hangbin:$PATH" "$lsw" doctor 2>&1)
rc=$?
elapsed_ms=$(( ($(date +%s%N) - start) / 1000000 ))
check "doctor returns promptly when dkms hangs" test "$rc" = 2
check "doctor reports that dkms did not answer" sh -c \
	'printf "%s\n" "$1" | grep -qF "dkms did not answer within 1 s"' sh "$out"
check "and still has one line per check" test "$(printf "%s\n" "$out" | wc -l)" = 14
check "and does not wait for the 30 s sleep" test "$elapsed_ms" -lt 3000
check "the hung dkms is killed" sh -c '
	for p in $(cat "$1"); do
		kill -0 "$p" 2>/dev/null && exit 1
	done
	exit 0' sh "$tmp/log.hang.pids"

out=$(timeout 5 env LSW_TOOL_TIMEOUT=1 PATH="$tmp/hangbin:$PATH" "$lsw" doctor --json 2>/dev/null)
check "doctor --json reports the timeout too" sh -c '
	printf "%s\n" "$1" | python3 -c "
import json, sys
d = json.load(sys.stdin)
s = [c for c in d[\"checks\"] if c[\"name\"] == \"dkms\"][0]
assert \"did not answer within 1 s\" in s[\"detail\"], s[\"detail\"]
"' sh "$out"

# ---- a helper that floods stdout, and one that answers slowly --------
#
# Captured output is capped at 4 MiB, so a helper that never stops printing
# is killed with its process group and reported instead of growing memory or
# waiting for the timeout.  A helper that keeps printing within the cap is
# still held to the deadline, and a large answer under the cap is kept.

mkdir -p "$tmp/floodbin" "$tmp/slowbin" "$tmp/bigbin"
cat > "$tmp/floodbin/dkms" <<'EOF'
#!/bin/sh
sleep 30 </dev/null >/dev/null 2>&1 &
echo $! >> "$LSW_TEST_LOG.flood.pids"
exec yes flood
EOF
cat > "$tmp/slowbin/dkms" <<'EOF'
#!/bin/sh
sleep 30 </dev/null >/dev/null 2>&1 &
echo $! >> "$LSW_TEST_LOG.slow.pids"
while :; do
	printf 'still answering\n'
	sleep 0.05
done
EOF
bju_version=$("$lsw" version | sed -n 's/^bju //p')
cat > "$tmp/bigbin/dkms" <<EOF
#!/bin/sh
head -c 1048576 /dev/zero | tr '\000' x
echo
echo "lsw/$bju_version, $(uname -r), x86_64: installed"
EOF
chmod 755 "$tmp/floodbin/dkms" "$tmp/slowbin/dkms" "$tmp/bigbin/dkms"

: > "$tmp/log.flood.pids"
start=$(date +%s%N)
out=$(timeout 5 bash -c 'ulimit -v 131072; exec env LSW_TOOL_TIMEOUT=3 PATH="$1:$PATH" "$2" doctor' \
	sh "$tmp/floodbin" "$lsw" 2>"$tmp/flood.err")
rc=$?
elapsed_ms=$(( ($(date +%s%N) - start) / 1000000 ))
printf '%s\n' "$out" > "$tmp/flood.out"
check "doctor returns when a helper floods stdout" test "$rc" = 2
check "and reports that dkms printed too much output" sh -c \
	'grep -qF "dkms printed too much output" "$1"' sh "$tmp/flood.out"
check "with a clear error that names the limit" sh -c \
	'grep -qF "too much output (limit 4194304 bytes)" "$1"' sh "$tmp/flood.err"
check "and still has one line per check" test "$(printf "%s\n" "$out" | wc -l)" = 14
check "without running out of memory" sh -c \
	'! grep -qiF "out of memory" "$1" && ! grep -qiF "out of memory" "$2"' \
	sh "$tmp/flood.out" "$tmp/flood.err"
check "and does not wait for the helper timeout" test "$elapsed_ms" -lt 2000
check "the flooded dkms and its child are killed" sh -c '
	for p in $(cat "$1"); do
		kill -0 "$p" 2>/dev/null && exit 1
	done
	exit 0' sh "$tmp/log.flood.pids"

: > "$tmp/log.slow.pids"
start=$(date +%s%N)
out=$(timeout 5 env LSW_TOOL_TIMEOUT=1 PATH="$tmp/slowbin:$PATH" "$lsw" doctor 2>&1)
rc=$?
elapsed_ms=$(( ($(date +%s%N) - start) / 1000000 ))
check "doctor still times out a helper that prints slowly" test "$rc" = 2
check "and says dkms did not answer" sh -c \
	'printf "%s\n" "$1" | grep -qF "dkms did not answer within 1 s"' sh "$out"
check "without waiting past the deadline" test "$elapsed_ms" -lt 3000
check "the slowly printing dkms and its child are killed" sh -c '
	for p in $(cat "$1"); do
		kill -0 "$p" 2>/dev/null && exit 1
	done
	exit 0' sh "$tmp/log.slow.pids"

out=$(timeout 5 env PATH="$tmp/bigbin:$PATH" "$lsw" doctor 2>"$tmp/big.err")
rc=$?
check "doctor accepts a large answer under the output cap" test "$rc" = 2
check "and keeps what it printed" sh -c \
	'printf "%s\n" "$1" | grep -q "ok *dkms: lsw/"' sh "$out"
check "without saying it was too much output" sh -c \
	'! grep -qF "too much output" "$1"' sh "$tmp/big.err"

# ---- Secure Boot and the signature of the module --------------------

# doctor reads the EFI variables, the tree of modules, the lockdown file and
# the certificate that DKMS signs with from these, as it reads LSW_DEVICE, so
# that a machine with Secure Boot on, or with lsw loaded, reports here what
# this test says it should.  The kernel is the real one: doctor looks for the
# module of the kernel that runs.
export LSW_EFI=$tmp/efi LSW_MODULES_DIR=$tmp/modules LSW_LOCKDOWN=$tmp/lockdown \
	LSW_SIG_ENFORCE=$tmp/sig_enforce LSW_MOK_ROOT=$tmp/mokroot
unset LSW_MOK_CERT
sbvar=$LSW_EFI/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c
module=$LSW_MODULES_DIR/$(uname -r)/updates/dkms/lsw.ko
dkms_cert=$LSW_MOK_ROOT/var/lib/dkms/mok.pub
ubuntu_cert=$LSW_MOK_ROOT/var/lib/shim-signed/mok/MOK.der
mkdir -p "$LSW_EFI/efivars" "${module%/*}" "$tmp/empty" "${dkms_cert%/*}" \
	"${ubuntu_cert%/*}" "$tmp/no-mokutil" "$tmp/efi-no-efivars"
: > "$dkms_cert"
: > "$ubuntu_cert"
cp "$tmp_bin/modinfo" "$tmp/no-mokutil/modinfo"
chmod 755 "$tmp/no-mokutil/modinfo"

secure_boot() {	# 1 or 0
	printf '\006\000\000\000' > "$sbvar"
	printf "\\$(printf '%03o' "$1")" >> "$sbvar"
}

lockdown() {	# the level in force, as /sys/kernel/security/lockdown shows it
	printf '[%s] none integrity confidentiality\n' "$1" > "$LSW_LOCKDOWN"
}

sig_enforce() {	# Y or N, as /sys/module/module/parameters/sig_enforce shows it
	printf '%s\n' "$1" > "$LSW_SIG_ENFORCE"
}

module_file() {	# signed|unsigned|compressed|compressed-gz|compressed-xz
	rm -f "$module" "$module.zst" "$module.gz" "$module.xz"
	case $1 in
	signed) printf 'ELF~Module signature appended~\n' > "$module" ;;
	unsigned) head -c 64 /dev/zero > "$module" ;;
	compressed) printf 'ELF~Module signature appended~\n' > "$module.zst" ;;
	compressed-gz) printf 'ELF~Module signature appended~\n' > "$module.gz" ;;
	compressed-xz) printf 'ELF~Module signature appended~\n' > "$module.xz" ;;
	esac
}

# the level of the one check, and what it says; NAME=VALUE pairs go to doctor
signing_is() {	# level text [NAME=VALUE...]
	local level=$1 text=$2 out

	shift 2
	out=$( ( [ $# -eq 0 ] || export "$@"; "$lsw" doctor ) )
	printf '%s\n' "$out" | sed -n 's/^\([a-z]*\) *signing: .*/\1/p' | grep -qx "$level" &&
		printf '%s\n' "$out" | grep -qF "$text"
}

secure_boot 0
lockdown none
sig_enforce N
module_file unsigned
check "without Secure Boot a signature is not needed" \
	signing_is ok "Secure Boot is off, so lsw.ko need not be signed"

mkdir -p "$tmp/hangmodinfo"
cp "$tmp/sleepy-tool" "$tmp/hangmodinfo/modinfo"
chmod 755 "$tmp/hangmodinfo/modinfo"
: > "$tmp/log.hang.pids"
start=$(date +%s%N)
check "without Secure Boot a hung modinfo is reported, not hidden" sh -c '
	out=$(timeout 5 env LSW_TOOL_TIMEOUT=1 PATH="$2:$PATH" "$1" doctor 2>&1)
	[ "$(printf "%s\n" "$out" | wc -l)" = 14 ] &&
	printf "%s\n" "$out" | grep -qF "ok   signing: Secure Boot is off, so lsw.ko need not be signed (modinfo did not answer within 1 s)"' sh "$lsw" "$tmp/hangmodinfo"
elapsed_ms=$(( ($(date +%s%N) - start) / 1000000 ))
check "and does not wait for the 30 s sleep" test "$elapsed_ms" -lt 3000
check "the hung modinfo is killed" sh -c '
	for p in $(cat "$1"); do
		kill -0 "$p" 2>/dev/null && exit 1
	done
	exit 0' sh "$tmp/log.hang.pids"

rm -f "$module"
check "and a missing module is said, even then" \
	signing_is warn "Secure Boot is off, and there is no lsw.ko for $(uname -r)"

secure_boot 1
lockdown integrity
module_file unsigned
check "an unsigned module is refused, and doctor says why" \
	signing_is fail "Secure Boot is on and lsw.ko is not signed; modprobe lsw is refused"

module_file signed
check "a signed module that is not enrolled names the command" \
	signing_is warn "not enrolled: sudo mokutil --import $dkms_cert, then reboot" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is not enrolled"
check "the Debian and Arch signer resolves to mok.pub under LSW_MOK_ROOT" \
	signing_is warn "not enrolled: sudo mokutil --import $dkms_cert, then reboot" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is not enrolled"
check "an Ubuntu signer names MOK.der, not the dkms key" \
	signing_is warn "not enrolled: sudo mokutil --import $ubuntu_cert, then reboot" \
	LSW_TEST_SIGNER="workstation Secure Boot Module Signature key" \
	LSW_TEST_ENROLMENT="is not enrolled"
check "a signed module whose key is enrolled is fine" \
	signing_is ok "whose key is enrolled" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is already enrolled"
check "an enrolled Ubuntu key is fine" \
	signing_is ok "whose key is enrolled" \
	LSW_TEST_SIGNER="workstation Secure Boot Module Signature key" \
	LSW_TEST_ENROLMENT="is already enrolled"
check "a key in the firmware db is enrolled" \
	signing_is ok "whose key is enrolled" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is already in db"
check "a key in the built-in keyring is enrolled" \
	signing_is ok "whose key is enrolled" \
	LSW_TEST_SIGNER="DKMS module signing key" \
	LSW_TEST_ENROLMENT="is already in the built-in trusted keyring"
check "a key whose enrolment is pending is said to be pending" \
	signing_is warn "whose key is pending enrolment: reboot and confirm it in MokManager" \
	LSW_TEST_SIGNER="DKMS module signing key" \
	LSW_TEST_ENROLMENT="is already in the enrollment request"
check "a key blocked in dbx is refused" \
	signing_is fail "whose key is blocked (dbx or MokListX)" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is blocked in dbx"
check "a key blocked in MokListX is refused" \
	signing_is fail "whose key is blocked (dbx or MokListX)" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is blocked in MokListX"
check "a key in the MokX revocation list is refused too" \
	signing_is fail "whose key is blocked (dbx or MokListX)" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is not enrolled" \
	LSW_TEST_MOKX="is already in MokListX"
check "an enrolled key blocked in MokListX is refused" \
	signing_is fail "whose key is blocked (dbx or MokListX)" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is already enrolled" \
	LSW_TEST_MOKX="is blocked in MokListX"
check "an enrolled key with a pending MokX revocation is refused" \
	signing_is fail "whose key is blocked (dbx or MokListX)" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is already enrolled" \
	LSW_TEST_MOKX="is already in the enrollment request"
check "a missing mokutil is named when the signer is known" \
	signing_is warn "mokutil is not installed" \
	PATH="$tmp/no-mokutil" LSW_TEST_SIGNER="DKMS module signing key"
odd_cert="$tmp/cert dir/MOK.der"
mkdir -p "${odd_cert%/*}"
: > "$odd_cert"
check "the suggested import command quotes a path with a space" \
	signing_is warn "sudo mokutil --import '$odd_cert', then reboot" \
	LSW_MOK_CERT="$odd_cert" LSW_TEST_SIGNER="workstation Secure Boot Module Signature key" \
	LSW_TEST_ENROLMENT="is not enrolled"
check "another key is not one that bju can look up" \
	signing_is warn "whether the kernel trusts that key is not visible here" \
	LSW_TEST_SIGNER="CN=a key of the administrator"

# the trailer and the compression are what is left without kmod
check "without modinfo the trailer of the module is the evidence" \
	signing_is warn 'signed by "a key that modinfo does not name"; whether the kernel trusts' \
	PATH="$tmp/empty"
module_file compressed
check "kmod's answer that there is no signer is believed, whatever the file" \
	signing_is fail "Secure Boot is on and lsw.ko is not signed"
check "without kmod the inside of a compressed module is not readable" \
	signing_is warn "cannot see the signature of the compressed lsw.ko" PATH="$tmp/empty"
module_file compressed-gz
check "a .gz module is found and its signature read through kmod" \
	signing_is ok "whose key is enrolled" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is already enrolled"
module_file compressed-xz
check "a .xz module is found and its signature read through kmod" \
	signing_is ok "whose key is enrolled" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is already enrolled"
rm -f "$module.zst" "$module.gz" "$module.xz"

# efivarfs that nobody but root reads, and no mokutil to read it instead
rm -f "$sbvar"
module_file signed
check "an unreadable EFI variable is said to be unreadable" \
	signing_is warn "cannot tell whether Secure Boot is on" PATH="$tmp/empty"
lockdown none
check "and without EFI firmware there is no Secure Boot" \
	signing_is ok "Secure Boot is off" LSW_EFI="$tmp/no-efi"
check "an EFI directory without efivars cannot tell" \
	signing_is warn "cannot tell whether Secure Boot is on" LSW_EFI="$tmp/efi-no-efivars"

# Secure Boot off is not enough when lockdown or module.sig_enforce still
# refuses an unsigned module
secure_boot 0
lockdown integrity
sig_enforce N
module_file unsigned
check "Secure Boot off with lockdown integrity still refuses an unsigned module" \
	signing_is fail "Secure Boot is off, but module signatures are enforced (lockdown=integrity) and lsw.ko is not signed; modprobe lsw is refused"
lockdown none
sig_enforce Y
check "Secure Boot off with module.sig_enforce refuses an unsigned module" \
	signing_is fail "Secure Boot is off, but module signatures are enforced (module.sig_enforce=1) and lsw.ko is not signed; modprobe lsw is refused"
lockdown integrity
sig_enforce N
module_file signed
check "Secure Boot off with lockdown integrity checks the signing key" \
	signing_is warn "Secure Boot is off, but module signatures are enforced (lockdown=integrity); lsw.ko is signed by \"DKMS module signing key\", whose key is not enrolled" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is not enrolled"
sig_enforce N
lockdown none

secure_boot 1
module_file unsigned
check "a kernel that is not locked down takes an unsigned module" \
	signing_is warn "the kernel is not locked down, so an unsigned lsw.ko loads"
module_file signed
check "a signed module whose key is enrolled is fine without lockdown" \
	signing_is ok "Secure Boot is on; lsw.ko is signed by \"DKMS module signing key\", whose key is enrolled" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is already enrolled"
check "a signed module whose key is not enrolled still names the import command without lockdown" \
	signing_is warn "whose key is not enrolled: sudo mokutil --import $dkms_cert, then reboot" \
	LSW_TEST_SIGNER="DKMS module signing key" LSW_TEST_ENROLMENT="is not enrolled"
module_file unsigned
sig_enforce Y
check "module.sig_enforce refuses an unsigned module even without lockdown" \
	signing_is fail "Secure Boot is on and lsw.ko is not signed; modprobe lsw is refused"
sig_enforce N

# a module the kernel has already taken needs no enrolment; /dev/null opens,
# which is all that doctor asks of the device node
lockdown integrity
module_file signed
check "a module that is loaded was taken, whatever signed it" \
	signing_is ok "and the kernel took it" \
	LSW_DEVICE=/dev/null LSW_TEST_SIGNER="CN=a key of the administrator"

# an unsigned module does not pass just because the device node is there
module_file unsigned
check "an unsigned module is refused even if it looks loaded" \
	signing_is fail "Secure Boot is on and lsw.ko is not signed; modprobe lsw is refused" \
	LSW_DEVICE=/dev/null

# a signer with a newline and control characters stays on one line, in text
# and in JSON
module_file signed
bad_signer=$(printf 'bad\nkey\001"\\')
check "a control character in the signer stays on one line" sh -c '
	out=$(LSW_TEST_SIGNER=$2 "$1" doctor)
	[ "$(printf "%s\n" "$out" | wc -l)" = 14 ] || exit 1
	printf "%s\n" "$out" | grep -qF "signed by \"bad?key?"' sh "$lsw" "$bad_signer"
check "doctor --json with a control character in the signer is valid JSON" sh -c '
	out=$(LSW_TEST_SIGNER=$2 "$1" doctor --json)
	[ "$(printf "%s\n" "$out" | wc -l)" = 1 ] || exit 1
	printf "%s\n" "$out" | python3 -c "
import json, sys
d = json.load(sys.stdin)
s = [c for c in d[\"checks\"] if c[\"name\"] == \"signing\"][0]
assert \"bad?key?\" in s[\"detail\"], s[\"detail\"]
"' sh "$lsw" "$bad_signer"

# malformed UTF-8 cannot be printed in JSON either, while valid non-ASCII stays
bad_utf8_signer=$(printf 'bad\377key')
check "malformed UTF-8 in the signer becomes ? in text" sh -c '
	out=$(LSW_TEST_SIGNER=$2 "$1" doctor)
	[ "$(printf "%s\n" "$out" | wc -l)" = 14 ] || exit 1
	printf "%s\n" "$out" | grep -qF "signed by \"bad?key\""
' sh "$lsw" "$bad_utf8_signer"
check "malformed UTF-8 in the signer is valid JSON" sh -c '
	out=$(LSW_TEST_SIGNER=$2 "$1" doctor --json)
	[ "$(printf "%s\n" "$out" | wc -l)" = 1 ] || exit 1
	printf "%s\n" "$out" | python3 -c "
import json, sys
d = json.load(sys.stdin)
s = [c for c in d[\"checks\"] if c[\"name\"] == \"signing\"][0]
assert \"bad?key\" in s[\"detail\"], s[\"detail\"]
"
' sh "$lsw" "$bad_utf8_signer"
utf8_signer=$(printf 'CN=cl\303\251 \316\224')
check "valid non-ASCII in the signer is kept in JSON" sh -c '
	out=$(LSW_TEST_SIGNER=$2 "$1" doctor --json)
	[ "$(printf "%s\n" "$out" | wc -l)" = 1 ] || exit 1
	printf "%s\n" "$out" | python3 -c "
import json, sys
d = json.load(sys.stdin)
s = [c for c in d[\"checks\"] if c[\"name\"] == \"signing\"][0]
assert \"CN=cl\u00e9 \u0394\" in s[\"detail\"], s[\"detail\"]
"
' sh "$lsw" "$utf8_signer"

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
check "the JSON has a log object" sh -c '"$1" trace --json | grep -q "\"log\":{\"path\":"' sh "$lsw"
check "the JSON is one line" test "$("$lsw" trace --json | wc -l)" = 1
check_status "channels need a program" 1 "$lsw" trace --channels +relay
check_status "an argument that is not one" 1 "$lsw" trace nope
check_status "sample needs a number" 1 "$lsw" trace --sample nope
check_status "sample refuses a negative time" 1 "$lsw" trace --sample -1
check_status "sample of zero is allowed" 0 "$lsw" trace --sample 0
check_status "a program with channels" 0 "$lsw" trace --channels +relay -- cmd
check "the channels reach wine" grep -q '^+relay$' "$LSW_TEST_LOG.env"

# a process that belongs to a prefix is listed with what it is
pref=$tmp/trace-prefix
mkdir -p "$pref"
mkdir -p "$XDG_RUNTIME_DIR/lsw"
chmod 700 "$XDG_RUNTIME_DIR/lsw"
rm -f "$XDG_RUNTIME_DIR/lsw/trace-prefix.log" "$XDG_RUNTIME_DIR/lsw/trace-prefix.log.1"
check "trace says when there is no session log" \
	sh -c 'LSW_PREFIX=$1 "$2" trace | grep -q "(no session log)"' sh "$pref" "$lsw"
cat > "$tmp/check_missing_log.py" <<'PY'
import json, os, subprocess, sys

prefix, lsw, path = sys.argv[1:4]
out = subprocess.check_output([lsw, "trace", "--json"],
			      env=dict(os.environ, LSW_PREFIX=prefix), text=True)
d = json.loads(out)
log = d["log"]
assert log == {"path": path, "present": False, "truncated": False, "tail": []}, log
PY
check "the missing log is present:false with an empty tail" \
	python3 "$tmp/check_missing_log.py" "$pref" "$lsw" "$XDG_RUNTIME_DIR/lsw/trace-prefix.log"
WINEPREFIX=$pref bash -c 'exec -a "C:\\windows\\system32\\winedevice.exe" sleep 5' &
trace_pid=$!
sleep 0.2
check "a driver host is listed" sh -c 'LSW_PREFIX=$1 "$2" trace | grep -q "driver .*winedevice.exe"' sh "$pref" "$lsw"
check "and it is in the JSON" sh -c 'LSW_PREFIX=$1 "$2" trace --json | grep -q "\"kind\":\"driver\""' sh "$pref" "$lsw"
check "a live driver host is sampled by default" sh -c 'LSW_PREFIX=$1 "$2" trace | grep -q "^sample:   250 ms"' sh "$pref" "$lsw"
kill "$trace_pid" 2>/dev/null
wait "$trace_pid" 2>/dev/null

# the session log is shown by path and a bounded, sanitized recent tail
mkdir -p "$XDG_RUNTIME_DIR/lsw"
chmod 700 "$XDG_RUNTIME_DIR/lsw"
trace_log=$XDG_RUNTIME_DIR/lsw/trace-prefix.log
rm -f "$trace_log" "$trace_log.1"
python3 - "$trace_log" <<'PY'
import sys

out = []
for i in range(100):
    out.append(("old line %03d %s\n" % (i, "a" * 80)).encode())
out.append(b"far-sentinel\n")
for i in range(5):
    out.append(("big %d %s\n" % (i, "b" * 2000)).encode())
out.append(b"near-sentinel\n")
out.append(b"recent driver line\n")
out.append(b"y" * 700 + b"\n")
out.append(b"ctrl\x01tab\tquote\"slash\\\n")
out.append(b"bad\xffutf8\x7fend\n")
open(sys.argv[1], "wb").write(b"".join(out))
PY
check "trace names the session log" sh -c 'LSW_PREFIX=$1 "$2" trace | grep -qF "driver log: $3"' sh "$pref" "$lsw" "$trace_log"
check "trace shows the recent tail" sh -c 'LSW_PREFIX=$1 "$2" trace | grep -qF "recent driver line"' sh "$pref" "$lsw"
check "trace marks a truncated tail" sh -c 'LSW_PREFIX=$1 "$2" trace --json | grep -q "\"present\":true"' sh "$pref" "$lsw"
check "trace sanitizes control bytes in text" \
	sh -c 'LSW_PREFIX=$1 "$2" trace | grep -qF "ctrl?tab?quote\"slash\\"' sh "$pref" "$lsw"
check "trace sanitizes malformed UTF-8 in text" \
	sh -c 'LSW_PREFIX=$1 "$2" trace | grep -qF "bad?utf8?end"' sh "$pref" "$lsw"
check "trace hides the far old line in text" \
	sh -c '! LSW_PREFIX=$1 "$2" trace | grep -qF "far-sentinel"' sh "$pref" "$lsw"
cat > "$tmp/check_trace_log.py" <<'PY'
import json, os, subprocess, sys

prefix, lsw, path = sys.argv[1:4]
out = subprocess.check_output([lsw, "trace", "--json"],
			      env=dict(os.environ, LSW_PREFIX=prefix), text=True)
d = json.loads(out)
log = d["log"]
assert log["path"] == path, log
assert log["present"] is True, log
assert log["truncated"] is True, log
tail = log["tail"]
assert 0 < len(tail) <= 20, len(tail)
assert all(len(line) <= 512 for line in tail), [len(x) for x in tail]
assert "far-sentinel" not in tail, tail
assert "near-sentinel" in tail, tail
assert "recent driver line" in tail, tail
assert any(len(line) == 512 and line.startswith("big ") for line in tail), tail
assert 'ctrl?tab?quote"slash\\' in tail, tail
assert "bad?utf8?end" in tail, tail
assert all(not any(ord(c) < 0x20 or ord(c) == 0x7f for c in line) for line in tail)
PY
check "the trace JSON has the 8 KiB tail, line caps and sanitizing" \
	python3 "$tmp/check_trace_log.py" "$pref" "$lsw" "$trace_log"

python3 - "$trace_log" <<'PY'
import sys

with open(sys.argv[1], "w") as f:
    for i in range(30):
        f.write("line %d\n" % i)
PY
cat > "$tmp/check_trace_lines.py" <<'PY'
import json, os, subprocess, sys

prefix, lsw = sys.argv[1:3]
d = json.loads(subprocess.check_output([lsw, "trace", "--json"],
				       env=dict(os.environ, LSW_PREFIX=prefix), text=True))
tail = d["log"]["tail"]
assert tail == ["line %d" % i for i in range(10, 30)], tail
assert d["log"]["truncated"] is True, d["log"]
PY
check "the trace tail keeps at most 20 lines" python3 "$tmp/check_trace_lines.py" "$pref" "$lsw"

# NUL bytes become '?' and do not hide the lines after them; a complete line at
# the start of the 8 KiB window is kept
python3 - "$trace_log" <<'PY'
import sys

with open(sys.argv[1], "wb") as f:
    f.write(b"before\nfoo\x00bar\nafter-nul-line\n")
PY
cat > "$tmp/check_trace_nul.py" <<'PY'
import json, os, subprocess, sys

prefix, lsw = sys.argv[1:3]
d = json.loads(subprocess.check_output([lsw, "trace", "--json"],
				       env=dict(os.environ, LSW_PREFIX=prefix), text=True))
assert d["log"]["tail"] == ["before", "foo?bar", "after-nul-line"], d["log"]
PY
check "NUL bytes are sanitized and later lines are kept" \
	python3 "$tmp/check_trace_nul.py" "$pref" "$lsw"

python3 - "$trace_log" <<'PY'
import sys

window = b"BOUNDARY-FIRST\n" + b"x" * (8192 - 15 - 1) + b"\n"
assert len(window) == 8192
open(sys.argv[1], "wb").write(b"prefix line\n" + window)
PY
cat > "$tmp/check_trace_boundary.py" <<'PY'
import json, os, subprocess, sys

prefix, lsw = sys.argv[1:3]
d = json.loads(subprocess.check_output([lsw, "trace", "--json"],
				       env=dict(os.environ, LSW_PREFIX=prefix), text=True))
tail = d["log"]["tail"]
assert "BOUNDARY-FIRST" in tail, tail
assert d["log"]["truncated"] is True, d["log"]
PY
check "a line at the 8 KiB window boundary is kept" \
	python3 "$tmp/check_trace_boundary.py" "$pref" "$lsw"

# a symlinked log and a FIFO are not read, and an unsafe runtime dir is refused
printf 'VICTIM-SECRET\n' > "$tmp/victim"
rm -f "$trace_log"
ln -s "$tmp/victim" "$trace_log"
check "a symlinked log is not followed" sh -c '
	out=$(LSW_PREFIX=$1 "$2" trace --json)
	printf "%s\n" "$out" | python3 -c "
import json, sys
d = json.load(sys.stdin)
assert d[\"log\"][\"present\"] is False, d[\"log\"]
assert d[\"log\"][\"tail\"] == [], d[\"log\"]
" && ! printf "%s" "$out" | grep -q VICTIM-SECRET
' sh "$pref" "$lsw"
check "and its target is untouched" test "$(cat "$tmp/victim")" = "VICTIM-SECRET"
rm -f "$trace_log"
mkfifo "$trace_log"
check "a FIFO log does not hang trace" \
	sh -c 'timeout 5 env LSW_PREFIX="$1" "$2" trace --json > "$3"' sh "$pref" "$lsw" "$tmp/fifo.json"
check "and is reported as absent" python3 -c '
import json
d = json.load(open("'"$tmp/fifo.json"'"))
assert d["log"]["present"] is False, d["log"]
assert d["log"]["tail"] == [], d["log"]
'
rm -f "$trace_log"

bad_runtime=$tmp/bad-runtime
mkdir -p "$bad_runtime/lsw"
chmod 777 "$bad_runtime/lsw"
printf 'UNSAFE-SECRET\n' > "$bad_runtime/lsw/trace-prefix.log"
check "an unsafe runtime dir is not read" sh -c '
	out=$(XDG_RUNTIME_DIR=$1 LSW_PREFIX=$2 "$3" trace --json)
	printf "%s\n" "$out" | python3 -c "
import json, sys
d = json.load(sys.stdin)
assert d[\"log\"][\"present\"] is False, d[\"log\"]
assert d[\"log\"][\"tail\"] == [], d[\"log\"]
" && ! printf "%s" "$out" | grep -q UNSAFE-SECRET
' sh "$bad_runtime" "$pref" "$lsw"

# driver hosts and their threads: idle, burning CPU, stuck, stopped, capped
fake_proc=$tmp/proc
clk=$(getconf CLK_TCK 2>/dev/null || echo 100)
sample=1000
high=$((clk * sample * 95 / 100000))
low=$((clk * sample * 78 / 100000))
fake_stat() {	# pid comm state utime stime starttime file
	printf '%s (%s) %s 1 1 1 0 -1 4194304 0 0 0 0 %s %s 0 20 0 1 0 100 %s 1 0\n' \
		"$1" "$2" "$3" "$4" "$5" "$6" > "$7"
}
for fp in 4101 4102 4103 4212 4203 4204 4206 4207 4208 4209; do
	mkdir -p "$fake_proc/$fp"
	printf 'C:\\windows\\system32\\winedevice.exe\0' > "$fake_proc/$fp/cmdline"
	printf 'WINEPREFIX=%s\0' "$pref" > "$fake_proc/$fp/environ"
done
mkdir -p "$fake_proc/4101/task/4101" "$fake_proc/4102/task/4102" \
	"$fake_proc/4103/task/4103" "$fake_proc/4212/task/4212" \
	"$fake_proc/4203/task/4203" "$fake_proc/4204/task/42041" \
	"$fake_proc/4204/task/42042" "$fake_proc/4209/task/42091"
mkdir -p "$fake_proc/4206/task"
for i in $(seq 1 40); do
	mkdir -p "$fake_proc/4206/task/$((420600 + i))"
done
fake_idle() {
	fake_stat 4101 winedevice.exe S 10 5 1000 "$fake_proc/4101/stat"
	fake_stat 4101 winedevice.exe S 10 5 1000 "$fake_proc/4101/task/4101/stat"
	fake_stat 4102 winedevice.exe R 0 0 1000 "$fake_proc/4102/stat"
	fake_stat 4102 winedevice.exe R 0 0 1000 "$fake_proc/4102/task/4102/stat"
	fake_stat 4212 winedevice.exe R 0 0 1000 "$fake_proc/4212/stat"
	fake_stat 4212 winedevice.exe R 0 0 1000 "$fake_proc/4212/task/4212/stat"
	fake_stat 4103 winedevice.exe D 5 0 1000 "$fake_proc/4103/stat"
	fake_stat 4103 winedevice.exe D 5 0 1000 "$fake_proc/4103/task/4103/stat"
	fake_stat 4203 winedevice.exe T 0 0 1000 "$fake_proc/4203/stat"
	fake_stat 4203 winedevice.exe T 0 0 1000 "$fake_proc/4203/task/4203/stat"
	fake_stat 4204 winedevice.exe R 0 0 1000 "$fake_proc/4204/stat"
	fake_stat 42041 winedevice.exe R 0 0 1000 "$fake_proc/4204/task/42041/stat"
	fake_stat 42042 winedevice.exe R 0 0 1000 "$fake_proc/4204/task/42042/stat"
	fake_stat 4206 winedevice.exe S 0 0 1000 "$fake_proc/4206/stat"
	for i in $(seq 1 40); do
		fake_stat "$((420600 + i))" winedevice.exe S 0 0 1000 \
			"$fake_proc/4206/task/$((420600 + i))/stat"
	done
	fake_stat 4207 winedevice.exe D 0 0 1000 "$fake_proc/4207/stat"
	fake_stat 4208 winedevice.exe D 0 0 1000 "$fake_proc/4208/stat"
	fake_stat 4209 winedevice.exe S 0 0 1000 "$fake_proc/4209/stat"
	fake_stat 42091 winedevice.exe D 0 0 1000 "$fake_proc/4209/task/42091/stat"
}
fake_advance() {
	fake_stat 4102 winedevice.exe R "$high" 0 1000 "$fake_proc/4102/stat"
	fake_stat 4102 winedevice.exe R "$high" 0 1000 "$fake_proc/4102/task/4102/stat"
	fake_stat 4212 winedevice.exe R "$low" 0 1000 "$fake_proc/4212/stat"
	fake_stat 4212 winedevice.exe R "$low" 0 1000 "$fake_proc/4212/task/4212/stat"
	fake_stat 4204 winedevice.exe R "$high" 0 1000 "$fake_proc/4204/stat"
	fake_stat 42041 winedevice.exe R "$high" 0 1000 "$fake_proc/4204/task/42041/stat"
	fake_stat 42042 winedevice.exe S 0 0 1000 "$fake_proc/4204/task/42042/stat"
	rm -f "$fake_proc/4207/stat"
	fake_stat 4208 winedevice.exe D "$high" 0 2000 "$fake_proc/4208/stat"
	fake_stat 42091 winedevice.exe D "$high" 0 2000 "$fake_proc/4209/task/42091/stat"
}
fake_idle
( sleep 0.5; fake_advance ) &
spike=$!
trace_text=$(LSW_PROC_ROOT=$fake_proc LSW_PREFIX=$pref "$lsw" trace --sample "$sample" 2>&1)
wait "$spike"
check "trace warns of a driver host burning CPU" sh -c 'printf "%s\n" "$1" | grep -q "warning:.*burning CPU"' sh "$trace_text"
check "and of one stuck in state D" sh -c 'printf "%s\n" "$1" | grep -q "warning:.*stuck (state D)"' sh "$trace_text"
check "the thread state is shown" sh -c 'printf "%s\n" "$1" | grep -q "thread 4103: state D"' sh "$trace_text"
check "the idle driver host is shown too" sh -c 'printf "%s\n" "$1" | grep -q "thread 4101: state S"' sh "$trace_text"
check "a T-state process is stopped, with its thread line" \
	sh -c 'printf "%s\n" "$1" | grep -q "thread 4203: state T" && printf "%s\n" "$1" | grep -q "warning:.*stopped (state T)"' sh "$trace_text"
check "the process warning names its busy thread and the thread line is shown" \
	sh -c 'printf "%s\n" "$1" | grep -q "warning:.*thread 42041 burning CPU" && printf "%s\n" "$1" | grep -q "thread 42041: state R" && printf "%s\n" "$1" | grep -q "thread 42042: state S"' sh "$trace_text"
fake_idle
( sleep 0.5; fake_advance ) &
spike=$!
LSW_PROC_ROOT=$fake_proc LSW_PREFIX=$pref "$lsw" trace --json --sample "$sample" > "$tmp/trace_proc.json" 2>&1
wait "$spike"
cat > "$tmp/check_trace_proc.py" <<'PY'
import json, os, sys

d = json.load(open(sys.argv[1]))
clk = os.sysconf("SC_CLK_TCK")
assert d["sample_ms"] == 1000, d["sample_ms"]
procs = {p["pid"]: p for p in d["processes"]}
idle, busy, stuck = procs[4101], procs[4102], procs[4103]
assert idle["kind"] == busy["kind"] == stuck["kind"] == "driver"
assert idle["state"] == "S" and idle["sampled"] is True
assert idle["busy"] is False and idle["stuck"] is False
assert idle["cpu_ms"] == 15 * 1000 // clk, (idle["cpu_ms"], clk)
assert idle["threads"][0]["cpu_ms"] == 15 * 1000 // clk, idle["threads"][0]
assert 80 <= busy["cpu_percent"] < 99, busy
assert busy["state"] == "R" and busy["sampled"] is True
assert busy["busy"] is True and busy["cpu_percent"] >= 80, busy
assert "burning CPU" in busy["warning"], busy
assert any(t["busy"] and "burning CPU" in t["warning"] for t in busy["threads"]), busy["threads"]
low = procs[4212]
assert low["busy"] is False and 70 < low["cpu_percent"] < 80, low
assert "burning" not in low["warning"], low
assert stuck["state"] == "D" and stuck["stuck"] is True and stuck["busy"] is False
assert "stuck" in stuck["warning"], stuck
assert any(t["tid"] == 4103 and t["state"] == "D" and t["stuck"] for t in stuck["threads"]), stuck["threads"]
stopped = procs[4203]
assert stopped["state"] == "T" and stopped["stuck"] is False and stopped["busy"] is False, stopped
assert "stopped (state T)" in stopped["warning"], stopped
assert any(t["tid"] == 4203 and t["state"] == "T" and not t["stuck"] and
           "stopped" in t["warning"] for t in stopped["threads"]), stopped["threads"]
multi = procs[4204]
by_tid = {t["tid"]: t for t in multi["threads"]}
assert set(by_tid) == {42041, 42042}, by_tid
assert by_tid[42041]["busy"] is True and by_tid[42041]["cpu_percent"] >= 80
assert by_tid[42042]["busy"] is False and by_tid[42042]["cpu_percent"] < 80
assert multi["busy"] is True and multi["cpu_percent"] >= 80, multi
assert "thread 42041 burning CPU" in multi["warning"], multi
cap = procs[4206]
assert len(cap["threads"]) == 32, len(cap["threads"])
exited = procs[4207]
assert exited["state"] == "?" and exited["sampled"] is False, exited
assert exited["cpu_ms"] == 0 and exited["busy"] is False and exited["stuck"] is False, exited
assert exited["warning"] == "" and exited["threads"] == [], exited
reused = procs[4208]
assert reused["state"] == "?" and reused["sampled"] is False, reused
assert reused["cpu_ms"] == 0 and reused["busy"] is False and reused["stuck"] is False, reused
assert reused["warning"] == "", reused
thread_reuse = procs[4209]
assert thread_reuse["state"] == "S" and thread_reuse["sampled"] is True, thread_reuse
t = [t for t in thread_reuse["threads"] if t["tid"] == 42091][0]
assert t["state"] == "?" and t["cpu_ms"] == 0, t
assert t["busy"] is False and t["stuck"] is False and t["warning"] == "", t
PY
check "the trace JSON separates idle, busy, low, stuck, stopped and reused states" python3 "$tmp/check_trace_proc.py" "$tmp/trace_proc.json"

fake_idle
cat > "$tmp/check_trace_sample0.py" <<'PY'
import json, os, subprocess, sys

prefix, lsw, proc = sys.argv[1:4]
env = dict(os.environ, LSW_PREFIX=prefix, LSW_PROC_ROOT=proc)
d = json.loads(subprocess.check_output([lsw, "trace", "--json", "--sample", "0"], env=env, text=True))
assert d["sample_ms"] == 0, d["sample_ms"]
procs = {p["pid"]: p for p in d["processes"]}
assert procs[4103]["state"] == "D", procs[4103]
for p in d["processes"]:
    assert p["sampled"] is False, p
    assert p["cpu_percent"] == 0, p
    assert p["busy"] is False and p["stuck"] is False, p
    assert p["warning"] == "", p
    for t in p["threads"]:
        assert t["cpu_percent"] == 0 and t["busy"] is False and t["stuck"] is False, t
        assert t["warning"] == "", t
text = subprocess.check_output([lsw, "trace", "--sample", "0"], env=env, text=True)
assert "warning:" not in text and "sample:" not in text, text
PY
check "sample 0 disables sampling and its warnings" python3 "$tmp/check_trace_sample0.py" "$pref" "$lsw" "$fake_proc"

# doctor's watchdog check samples the driver hosts of the prefix like trace:
# no host is immediate and ok, idle hosts sample for 250 ms by default
# (LSW_WATCHDOG_SAMPLE_MS overrides it), and spinning/stuck/stopped hosts warn
# with the same thresholds while a non-driver or a reused pid stays quiet.
diag_proc=$tmp/diag-proc
mkdir -p "$diag_proc"
for fp in 7001 7002 7003 7004; do
	mkdir -p "$diag_proc/$fp/task/$fp"
	case $fp in
	7003) wp=/some/other/prefix ;;
	*) wp=$pref ;;
	esac
	if [ "$fp" = 7004 ]; then
		printf 'C:\\windows\\system32\\program.exe\0' > "$diag_proc/$fp/cmdline"
	else
		printf 'C:\\windows\\system32\\winedevice.exe\0' > "$diag_proc/$fp/cmdline"
	fi
	printf 'WINEPREFIX=%s\0' "$wp" > "$diag_proc/$fp/environ"
done
fake_stat 7001 winedevice.exe S 10 5 1000 "$diag_proc/7001/stat"
fake_stat 7001 winedevice.exe S 10 5 1000 "$diag_proc/7001/task/7001/stat"
fake_stat 7002 winedevice.exe R 0 0 1000 "$diag_proc/7002/stat"
fake_stat 7002 winedevice.exe R 0 0 1000 "$diag_proc/7002/task/7002/stat"
fake_stat 7003 winedevice.exe D 1000 0 1000 "$diag_proc/7003/stat"
fake_stat 7003 winedevice.exe D 1000 0 1000 "$diag_proc/7003/task/7003/stat"
fake_stat 7004 program.exe R 0 0 1000 "$diag_proc/7004/stat"
fake_stat 7004 program.exe R 0 0 1000 "$diag_proc/7004/task/7004/stat"
empty_proc=$tmp/empty-proc
mkdir -p "$empty_proc"
cat > "$tmp/check_doctor_watchdog.py" <<'PY'
import json, sys

path, want_level, *need = sys.argv[1:]
d = json.load(open(path))
check = [c for c in d["checks"] if c["name"] == "watchdog"][0]
assert check["level"] == want_level, check
for text in need:
    assert text in check["detail"], (text, check["detail"])
PY
out=$(LSW_PROC_ROOT=$empty_proc LSW_PREFIX=$pref "$lsw" doctor --json 2>/dev/null || true)
printf '%s\n' "$out" > "$tmp/doctor_watchdog.json"
check "doctor's watchdog check is ok with no driver host" \
	python3 "$tmp/check_doctor_watchdog.py" "$tmp/doctor_watchdog.json" ok "no driver host"
out=$(LSW_PROC_ROOT=$diag_proc LSW_PREFIX=$pref "$lsw" doctor 2>/dev/null || true)
check "doctor's watchdog check samples live driver hosts for 250 ms by default" \
	sh -c 'printf "%s\n" "$1" | grep -qx "ok   watchdog: 2 driver hosts, none spinning or stuck (250 ms sample)"' sh "$out"
out=$(LSW_PROC_ROOT=$diag_proc LSW_PREFIX=$pref LSW_WATCHDOG_SAMPLE_MS=100 "$lsw" doctor --json 2>/dev/null || true)
printf '%s\n' "$out" > "$tmp/doctor_watchdog.json"
check "the watchdog sample is configurable" \
	python3 "$tmp/check_doctor_watchdog.py" "$tmp/doctor_watchdog.json" ok "2 driver hosts" "100 ms sample"
for bad in nope -1 60001; do
	out=$(LSW_PROC_ROOT=$diag_proc LSW_PREFIX=$pref LSW_WATCHDOG_SAMPLE_MS=$bad \
		"$lsw" doctor --json 2>/dev/null || true)
	printf '%s\n' "$out" > "$tmp/doctor_watchdog.json"
	check "a bad watchdog sample ($bad) is reported safely" \
		python3 "$tmp/check_doctor_watchdog.py" "$tmp/doctor_watchdog.json" warn \
		"LSW_WATCHDOG_SAMPLE_MS is not a millisecond count"
done
out=$(LSW_PROC_ROOT=$diag_proc LSW_PREFIX=$pref LSW_WATCHDOG_SAMPLE_MS=0 "$lsw" doctor --json 2>/dev/null || true)
printf '%s\n' "$out" > "$tmp/doctor_watchdog.json"
check "a zero watchdog sample is reported as disabled" \
	python3 "$tmp/check_doctor_watchdog.py" "$tmp/doctor_watchdog.json" warn \
	"sampling is disabled"

diag_run=$tmp/diag-run-proc
mkdir -p "$diag_run"
for fp in 7101 7102 7103 7104 7105 7106 7107 7108; do
	mkdir -p "$diag_run/$fp"
	printf 'C:\\windows\\system32\\winedevice.exe\0' > "$diag_run/$fp/cmdline"
	printf 'WINEPREFIX=%s\0' "$pref" > "$diag_run/$fp/environ"
done
# the three warned hosts above have no task stat, only the process stat;
# these five have tasks too
for fp in 7104 7105 7106 7107 7108; do
	mkdir -p "$diag_run/$fp/task/$fp"
done
diag_sample=1000
diag_high=$((clk * diag_sample * 95 / 100000))
diag_low=$((clk * diag_sample * 78 / 100000))
diag_run_idle() {
	fake_stat 7101 winedevice.exe R 0 0 1000 "$diag_run/7101/stat"
	fake_stat 7102 winedevice.exe D 0 0 1000 "$diag_run/7102/stat"
	fake_stat 7103 winedevice.exe T 0 0 1000 "$diag_run/7103/stat"
	fake_stat 7104 winedevice.exe R 0 0 1000 "$diag_run/7104/stat"
	fake_stat 7104 winedevice.exe R 0 0 1000 "$diag_run/7104/task/7104/stat"
	fake_stat 7105 winedevice.exe S 0 0 1000 "$diag_run/7105/stat"
	fake_stat 7105 winedevice.exe S 0 0 1000 "$diag_run/7105/task/7105/stat"
	fake_stat 7106 winedevice.exe D 0 0 1000 "$diag_run/7106/stat"
	fake_stat 7106 winedevice.exe D 0 0 1000 "$diag_run/7106/task/7106/stat"
	fake_stat 7107 winedevice.exe D 0 0 1000 "$diag_run/7107/stat"
	fake_stat 7107 winedevice.exe D 0 0 1000 "$diag_run/7107/task/7107/stat"
	printf 'not a proc stat\n' > "$diag_run/7108/stat"
	printf 'not a proc stat\n' > "$diag_run/7108/task/7108/stat"
}
diag_run_advance() {
	fake_stat 7101 winedevice.exe R "$diag_high" 0 1000 "$diag_run/7101/stat"
	fake_stat 7104 winedevice.exe R "$diag_low" 0 1000 "$diag_run/7104/stat"
	fake_stat 7104 winedevice.exe R "$diag_low" 0 1000 "$diag_run/7104/task/7104/stat"
	rm -f "$diag_run/7106/stat"
	rm -f "$diag_run/7106/task/7106/stat"
	fake_stat 7107 winedevice.exe R "$diag_high" 0 2000 "$diag_run/7107/stat"
	fake_stat 7107 winedevice.exe R "$diag_high" 0 2000 "$diag_run/7107/task/7107/stat"
}
diag_run_idle
( sleep 0.5; diag_run_advance ) &
diag_spike=$!
out=$(LSW_PROC_ROOT=$diag_run LSW_PREFIX=$pref LSW_WATCHDOG_SAMPLE_MS=$diag_sample \
	"$lsw" doctor --json 2>/dev/null || true)
wait "$diag_spike"
printf '%s\n' "$out" > "$tmp/doctor_watchdog.json"
check "doctor's watchdog check warns of spinning, stuck and stopped driver hosts" \
	python3 "$tmp/check_doctor_watchdog.py" "$tmp/doctor_watchdog.json" warn \
	"driver host 7101" "burning CPU" "driver host 7102" "stuck (state D)" \
	"driver host 7103" "stopped (state T)"
check "the watchdog detail keeps the 78% host, idle, exited, reused and bad stat quiet" \
	sh -c '! printf "%s\n" "$1" | grep -q "7104\|7105\|7106\|7107\|7108"' sh "$out"
diag_run_idle
( sleep 0.5; diag_run_advance ) &
diag_spike=$!
out=$(LSW_PROC_ROOT=$diag_run LSW_PREFIX=$pref LSW_WATCHDOG_SAMPLE_MS=$diag_sample \
	"$lsw" doctor 2>/dev/null || true)
wait "$diag_spike"
check "the watchdog check has readable text output" \
	sh -c 'printf "%s\n" "$1" | grep -qE "^warn watchdog: .*driver host 7101: .*burning CPU"' sh "$out"
# ---- the devices of another machine ---------------------------------

# vhci-hcd is not loaded and usbip is not run for real; a directory that looks
# like the controller and a fake usbip stand in, so that the arguments and the
# errors can be checked without root or a device.
mkdir -p "$tmp/vhci" "$tmp/usbip-host" "$tmp/empty"
: > "$tmp/vhci/attach"
: > "$tmp/vhci/detach"
: > "$tmp/usbip-host/bind"
: > "$tmp/usbip-host/unbind"

check_status "usb list of what is attached" 0 env LSW_USB_VHCI="$tmp/vhci" "$lsw" usb list
check "it asks usbip for the ports" grep -q "^usbip port$" "$LSW_TEST_LOG"
check_status "usb list of a host" 0 env LSW_USB_VHCI="$tmp/vhci" "$lsw" usb list goodhost
check "it asks usbip for that host's devices" grep -q "^usbip list -r goodhost$" "$LSW_TEST_LOG"
check_status "a host that does not answer" 3 env LSW_USB_VHCI="$tmp/vhci" "$lsw" usb list badhost
check "and it asks about usbipd" sh -c 'LSW_USB_VHCI=$2 "$1" usb list badhost 2>&1 | grep -q "is usbipd running"' sh "$lsw" "$tmp/vhci"

check_status "attach" 0 env LSW_USB_VHCI="$tmp/vhci" "$lsw" usb attach goodhost 1-1
check "the arguments of attach" grep -q "^usbip attach -r goodhost -b 1-1$" "$LSW_TEST_LOG"
check "attach says what it did" sh -c 'LSW_USB_VHCI=$2 "$1" usb attach goodhost 1-1 | grep -q "attached 1-1 from goodhost"' sh "$lsw" "$tmp/vhci"
check_status "a device that is not exported" 2 env LSW_USB_VHCI="$tmp/vhci" "$lsw" usb attach goodhost 9-9
check "and it says where to look" sh -c 'LSW_USB_VHCI=$2 "$1" usb attach goodhost 9-9 2>&1 | grep -q "is 9-9 exported on goodhost"' sh "$lsw" "$tmp/vhci"

check_status "detach" 0 env LSW_USB_VHCI="$tmp/vhci" "$lsw" usb detach 00
check "the arguments of detach" grep -q "^usbip detach -p 00$" "$LSW_TEST_LOG"
check_status "a port that is not attached" 2 env LSW_USB_VHCI="$tmp/vhci" "$lsw" usb detach 99
check "and it points at the list" sh -c 'LSW_USB_VHCI=$2 "$1" usb detach 99 2>&1 | grep -q "see: bju usb list"' sh "$lsw" "$tmp/vhci"

check_status "export" 0 env LSW_USB_USBIP_HOST="$tmp/usbip-host" "$lsw" usb export 1-1
check "the arguments of export" grep -q "^usbip bind -b 1-1$" "$LSW_TEST_LOG"
check "export says what it did" sh -c 'LSW_USB_USBIP_HOST=$2 "$1" usb export 1-1 | grep -q "^exported 1-1$"' sh "$lsw" "$tmp/usbip-host"
check_status "a device that is not here" 2 env LSW_USB_USBIP_HOST="$tmp/usbip-host" "$lsw" usb export 9-9
check "usbip's bind error is shown" sh -c 'LSW_USB_USBIP_HOST=$2 "$1" usb export 9-9 2>&1 | grep -q "device 9-9 not found"' sh "$lsw" "$tmp/usbip-host"
check "and it says where to look" sh -c 'LSW_USB_USBIP_HOST=$2 "$1" usb export 9-9 2>&1 | grep -q "usbip bind failed.*see: usbip list -l"' sh "$lsw" "$tmp/usbip-host"
check_status "unexport" 0 env LSW_USB_USBIP_HOST="$tmp/usbip-host" "$lsw" usb unexport 1-1
check "the arguments of unexport" grep -q "^usbip unbind -b 1-1$" "$LSW_TEST_LOG"
check "unexport says what it did" sh -c 'LSW_USB_USBIP_HOST=$2 "$1" usb unexport 1-1 | grep -q "^unexported 1-1$"' sh "$lsw" "$tmp/usbip-host"
check_status "a device that is not exported" 2 env LSW_USB_USBIP_HOST="$tmp/usbip-host" "$lsw" usb unexport 9-9
check "usbip's unbind error is shown" sh -c 'LSW_USB_USBIP_HOST=$2 "$1" usb unexport 9-9 2>&1 | grep -q "device 9-9 is not bound"' sh "$lsw" "$tmp/usbip-host"
check "and it says where to look" sh -c 'LSW_USB_USBIP_HOST=$2 "$1" usb unexport 9-9 2>&1 | grep -q "usbip unbind failed.*see: usbip list -l"' sh "$lsw" "$tmp/usbip-host"

# the checks before usbip runs, so that nothing can fail silently
check_status "usb without the tool" 3 env PATH="$tmp/empty" LSW_USB_VHCI="$tmp/vhci" "$lsw" usb attach goodhost 1-1
check "and it says what to install" sh -c 'PATH=$2 LSW_USB_VHCI=$3 "$1" usb list 2>&1 | grep -q "usbip is not installed"' sh "$lsw" "$tmp/empty" "$tmp/vhci"
check_status "export without the tool" 3 env PATH="$tmp/empty" LSW_USB_USBIP_HOST="$tmp/usbip-host" "$lsw" usb export 1-1
check "and it says what to install for export" sh -c 'PATH=$2 LSW_USB_USBIP_HOST=$3 "$1" usb export 1-1 2>&1 | grep -q "usbip is not installed"' sh "$lsw" "$tmp/empty" "$tmp/usbip-host"
check_status "without vhci-hcd" 3 env LSW_USB_VHCI="$tmp/nope" "$lsw" usb list
check "and it says to load the module" sh -c 'LSW_USB_VHCI=$2 "$1" usb attach goodhost 1-1 2>&1 | grep -q "sudo modprobe vhci-hcd"' sh "$lsw" "$tmp/nope"
check_status "export without usbip-host" 3 env LSW_USB_USBIP_HOST="$tmp/nope" "$lsw" usb export 1-1
check "and it says to load usbip-host" sh -c 'LSW_USB_USBIP_HOST=$2 "$1" usb export 1-1 2>&1 | grep -q "sudo modprobe usbip-host"' sh "$lsw" "$tmp/nope"

# as root every file is writable, so this path can only be seen from a user
mkdir -p "$tmp/vhci-ro" "$tmp/usbip-host-ro"
: > "$tmp/vhci-ro/attach"
: > "$tmp/usbip-host-ro/bind"
: > "$tmp/usbip-host-ro/unbind"
chmod 0444 "$tmp/vhci-ro/attach" "$tmp/usbip-host-ro/bind" "$tmp/usbip-host-ro/unbind"
if [ "$(id -u)" = 0 ]; then
	echo "SKIP usb attach without root: running as root"
else
	check_status "attach without root" 3 env LSW_USB_VHCI="$tmp/vhci-ro" "$lsw" usb attach goodhost 1-1
	check "and it names the command" sh -c 'LSW_USB_VHCI=$2 "$1" usb attach goodhost 1-1 2>&1 | grep -q "sudo bju usb attach goodhost 1-1"' sh "$lsw" "$tmp/vhci-ro"
fi
if [ "$(id -u)" = 0 ]; then
	echo "SKIP usb export without root: running as root"
else
	check_status "export without root" 3 env LSW_USB_USBIP_HOST="$tmp/usbip-host-ro" "$lsw" usb export 1-1
	check "and it names the export command" sh -c 'LSW_USB_USBIP_HOST=$2 "$1" usb export 1-1 2>&1 | grep -q "sudo bju usb export 1-1"' sh "$lsw" "$tmp/usbip-host-ro"
	check_status "unexport without root" 3 env LSW_USB_USBIP_HOST="$tmp/usbip-host-ro" "$lsw" usb unexport 1-1
	check "and it names the unexport command" sh -c 'LSW_USB_USBIP_HOST=$2 "$1" usb unexport 1-1 2>&1 | grep -q "sudo bju usb unexport 1-1"' sh "$lsw" "$tmp/usbip-host-ro"
fi

# and the usage names the other side
check_status "no usb subcommand" 1 "$lsw" usb
check_status "an unknown usb subcommand" 1 "$lsw" usb nope
check_status "attach without a busid" 1 "$lsw" usb attach goodhost
check_status "detach without a port" 1 "$lsw" usb detach
check_status "export without a busid" 1 "$lsw" usb export
check_status "unexport without a busid" 1 "$lsw" usb unexport
check "the usage explains the export side" sh -c '"$1" usb 2>&1 | grep -q "usbipd -D"' sh "$lsw"
check "the usage names export and unexport" sh -c '"$1" usb 2>&1 | grep -q "bju usb export BUSID"' sh "$lsw"
check "and unexport" sh -c '"$1" usb 2>&1 | grep -q "bju usb unexport BUSID"' sh "$lsw"

# ---- export and import ----------------------------------------------

check_status "export" 0 "$lsw" export work "$tmp/work.tar.zst"
check "the archive is there" test -s "$tmp/work.tar.zst"
check_status "export of nothing" 2 "$lsw" export nope "$tmp/nope.tar.zst"
check_status "import" 0 "$lsw" import "$tmp/work.tar.zst" copy --winver 11
check "import made a prefix" test -d "$XDG_DATA_HOME/lsw/prefixes/copy/drive_c/windows"
check "the Windows version of the copy" grep -q 'reg add HKCU\\Software\\Wine /v Version /d win11 /f' "$LSW_TEST_LOG"
check_status "import onto a name that is taken" 2 "$lsw" import "$tmp/work.tar.zst" copy
check_status "import of nothing" 2 "$lsw" import "$tmp/nope.tar.zst" third

check "export to a pipe" bash -c 'set -o pipefail; "$1" export work - | "$1" import - piped --winver 11' bash "$lsw"
check "the piped copy is there" test -d "$XDG_DATA_HOME/lsw/prefixes/piped/drive_c/windows"
check "the stream is a zstd tarball" bash -c '"$1" export work - | tar --zstd -tf - | grep -q "dosdevices"' bash "$lsw"

# ---- removing -------------------------------------------------------

check_status "the default prefix is not removed" 2 "$lsw" remove work
check_status "unless it is forced" 0 "$lsw" remove --force work
check "it is gone" test ! -e "$XDG_DATA_HOME/lsw/prefixes/work"
check_status "removing it again" 2 "$lsw" remove work
check_status "removing the other one" 0 "$lsw" remove copy
check_status "removing the piped one" 0 "$lsw" remove piped

# ---- net status -----------------------------------------------------

# resolvectl can be there without systemd-resolved running, and says why on
# standard error; net status reports that as part of its dns section on
# standard output.
mkdir -p "$tmp/net-status" "$tmp/net-state"
printf '#!/bin/sh\necho "Failed to get global data: Unit dbus-org.freedesktop.resolve1.service not found." >&2\nexit 1\n' \
	> "$tmp/net-status/resolvectl"
printf '#!/bin/sh\nexit 0\n' > "$tmp/net-status/ip"
chmod 755 "$tmp/net-status/resolvectl" "$tmp/net-status/ip"
check "net status reports why resolvectl failed" env PATH="$tmp/net-status:$PATH" \
	LSW_NET_RESOLVECTL="$tmp/net-status/resolvectl" LSW_NET_STATE_DIR="$tmp/net-state" \
	LSW_NET_RESOLVCONF="$tmp/no-resolvconf" LSW_NET_RESOLV_CONF="$tmp/no-resolv.conf" \
	sh -c '"$1" net status >"$2.out" 2>"$2.err" &&
		grep -qxF "  Failed to get global data: Unit dbus-org.freedesktop.resolve1.service not found." "$2.out" &&
		! test -s "$2.err"' sh "$lsw" "$tmp/net-status"

# ---- installing -----------------------------------------------------
#
# bju install against fake package managers, a fake curl, a fake sudo and a
# fake mokutil.  Nothing is downloaded, installed or written outside
# $tmp/install: each machine is a directory of the programs that answer for
# it, and PATH is that directory alone, so the machine that runs the test and
# the package manager it has cannot be seen.

inst=$tmp/install
mkdir -p "$inst/home" "$inst/dev" "$inst/root" "$inst/dl" "$inst/from" \
	 "$inst/from-bad" "$inst/from-nosum" "$inst/modules/$(uname -r)/build" \
	 "$inst/os"
: > "$inst/modules/$(uname -r)/build/Makefile"

# os-release of the machines the install tests pretend to be, so the host's own
# /etc/os-release never decides what these runs do
cat > "$inst/os/cachyos" <<'EOF'
NAME="CachyOS Linux"
PRETTY_NAME="CachyOS"
ID=cachyos
ID_LIKE=arch
VERSION_ID=rolling
EOF
cat > "$inst/os/arch" <<'EOF'
NAME="Arch Linux"
PRETTY_NAME="Arch Linux"
ID=arch
VERSION_ID=rolling
EOF
cat > "$inst/os/debian12" <<'EOF'
PRETTY_NAME="Debian GNU/Linux 12 (bookworm)"
NAME="Debian GNU/Linux"
VERSION_ID="12"
VERSION="12 (bookworm)"
VERSION_CODENAME=bookworm
ID=debian
EOF
cat > "$inst/os/debian11" <<'EOF'
PRETTY_NAME="Debian GNU/Linux 11 (bullseye)"
NAME="Debian GNU/Linux"
VERSION_ID="11"
VERSION="11 (bullseye)"
VERSION_CODENAME=bullseye
ID=debian
EOF
cat > "$inst/os/debian12-nocodename" <<'EOF'
PRETTY_NAME="Debian GNU/Linux 12"
NAME="Debian GNU/Linux"
VERSION_ID="12"
ID=debian
EOF
cat > "$inst/os/debian12-emptycodename" <<'EOF'
PRETTY_NAME="Debian GNU/Linux 12"
NAME="Debian GNU/Linux"
VERSION_ID="12"
VERSION_CODENAME=
ID=debian
EOF
cat > "$inst/os/debian11-nocodename" <<'EOF'
PRETTY_NAME="Debian GNU/Linux 11"
NAME="Debian GNU/Linux"
VERSION_ID="11"
ID=debian
EOF
cat > "$inst/os/debian13" <<'EOF'
PRETTY_NAME="Debian GNU/Linux 13 (trixie)"
NAME="Debian GNU/Linux"
VERSION_ID="13"
VERSION="13 (trixie)"
VERSION_CODENAME=trixie
ID=debian
EOF
cat > "$inst/os/debian-sid" <<'EOF'
PRETTY_NAME="Debian GNU/Linux sid"
NAME="Debian GNU/Linux"
VERSION_ID="12"
VERSION_CODENAME=sid
ID=debian
EOF
cat > "$inst/os/debian-noversion" <<'EOF'
PRETTY_NAME="Debian GNU/Linux (bookworm)"
NAME="Debian GNU/Linux"
VERSION_CODENAME=bookworm
ID=debian
EOF
cat > "$inst/os/raspbian12" <<'EOF'
PRETTY_NAME="Raspbian GNU/Linux 12 (bookworm)"
NAME="Raspbian GNU/Linux"
VERSION_ID="12"
VERSION_CODENAME=bookworm
ID=raspbian
ID_LIKE="ubuntu debian"
EOF
cat > "$inst/os/debian12-noid" <<'EOF'
PRETTY_NAME="Debian GNU/Linux 12 (bookworm)"
NAME="Debian GNU/Linux"
VERSION_ID="12"
VERSION_CODENAME=bookworm
EOF
cat > "$inst/os/debian12-emptyid" <<'EOF'
PRETTY_NAME="Debian GNU/Linux 12 (bookworm)"
NAME="Debian GNU/Linux"
ID=
VERSION_ID="12"
VERSION_CODENAME=bookworm
EOF
cat > "$inst/os/debian12-emptyversion" <<'EOF'
PRETTY_NAME="Debian GNU/Linux 12 (bookworm)"
NAME="Debian GNU/Linux"
ID=debian
VERSION_ID=
VERSION_CODENAME=bookworm
EOF
cat > "$inst/os/ubuntu2404-conflict" <<'EOF'
PRETTY_NAME="Ubuntu 24.04.1 LTS"
NAME="Ubuntu"
VERSION_ID="24.04"
VERSION_CODENAME=trixie
ID=ubuntu
ID_LIKE=debian
EOF
cat > "$inst/os/ubuntu2404" <<'EOF'
PRETTY_NAME="Ubuntu 24.04.1 LTS"
NAME="Ubuntu"
VERSION_ID="24.04"
VERSION="24.04.1 LTS (Noble Numbat)"
VERSION_CODENAME=noble
ID=ubuntu
ID_LIKE=debian
EOF
cat > "$inst/os/ubuntu2404-nocodename" <<'EOF'
PRETTY_NAME="Ubuntu 24.04.1 LTS"
NAME="Ubuntu"
VERSION_ID="24.04"
ID=ubuntu
ID_LIKE=debian
EOF
cat > "$inst/os/ubuntu2404-emptycodename" <<'EOF'
PRETTY_NAME="Ubuntu 24.04.1 LTS"
NAME="Ubuntu"
VERSION_ID="24.04"
VERSION_CODENAME=
ID=ubuntu
ID_LIKE=debian
EOF
cat > "$inst/os/ubuntu-noble-noversion" <<'EOF'
PRETTY_NAME="Ubuntu 24.04.1 LTS"
NAME="Ubuntu"
VERSION_CODENAME=noble
ID=ubuntu
ID_LIKE=debian
EOF
cat > "$inst/os/ubuntu-noble-emptyversion" <<'EOF'
PRETTY_NAME="Ubuntu 24.04.1 LTS"
NAME="Ubuntu"
VERSION_ID=
VERSION_CODENAME=noble
ID=ubuntu
ID_LIKE=debian
EOF
cat > "$inst/os/ubuntu2404-noid" <<'EOF'
PRETTY_NAME="Ubuntu 24.04.1 LTS"
NAME="Ubuntu"
VERSION_ID="24.04"
VERSION_CODENAME=noble
EOF
cat > "$inst/os/ubuntu2404-emptyid" <<'EOF'
PRETTY_NAME="Ubuntu 24.04.1 LTS"
NAME="Ubuntu"
ID=
VERSION_ID="24.04"
VERSION_CODENAME=noble
EOF
cat > "$inst/os/ubuntu2404-emptyfields" <<'EOF'
PRETTY_NAME="Ubuntu 24.04.1 LTS"
NAME="Ubuntu"
ID=ubuntu
VERSION_ID=
VERSION_CODENAME=
EOF
cat > "$inst/os/ubuntu-noble-wrongversion" <<'EOF'
PRETTY_NAME="Ubuntu 22.04.5 LTS"
NAME="Ubuntu"
VERSION_ID="22.04"
VERSION_CODENAME=noble
ID=ubuntu
ID_LIKE=debian
EOF
cat > "$inst/os/ubuntu2204" <<'EOF'
PRETTY_NAME="Ubuntu 22.04.5 LTS"
NAME="Ubuntu"
VERSION_ID="22.04"
VERSION="22.04.5 LTS (Jammy Jellyfish)"
VERSION_CODENAME=jammy
ID=ubuntu
ID_LIKE=debian
EOF
cat > "$inst/os/linuxmint22" <<'EOF'
PRETTY_NAME="Linux Mint 22"
NAME="Linux Mint"
VERSION_ID="22"
VERSION_CODENAME=wilma
ID=linuxmint
ID_LIKE="ubuntu debian"
EOF
cat > "$inst/os/unknown" <<'EOF'
PRETTY_NAME="Mystery Linux 1"
NAME="Mystery Linux"
ID=mystery
VERSION_ID=1
EOF
cat > "$inst/os/unknown-noid" <<'EOF'
PRETTY_NAME="Mystery Linux 1"
NAME="Mystery Linux"
EOF
cat > "$inst/os/unknown-empty" <<'EOF'
PRETTY_NAME="Mystery Linux 1"
NAME="Mystery Linux"
ID=
VERSION_ID=
VERSION_CODENAME=
EOF
cat > "$inst/os/fedora" <<'EOF'
PRETTY_NAME="Fedora Linux 41"
NAME="Fedora Linux"
ID=fedora
VERSION_ID=41
EOF

# what every run needs, and the two programs that answer for Secure Boot and root
install_bin() {	# dir
	local dir=$1 t

	mkdir -p "$dir"
	for t in uname sha256sum tar zstd dirname cp ln rm sed mkdir; do
		ln -sfn "$(command -v "$t")" "$dir/$t"
	done
	cat > "$dir/mokutil" <<'EOF'
#!/bin/sh
[ "$*" = "--sb-state" ] || exit 1
if [ "$FAKE_SB" = on ]; then echo "SecureBoot enabled"; else echo "SecureBoot disabled"; fi
EOF
	cat > "$dir/sudo" <<'EOF'
#!/bin/sh
echo "sudo $*" >> "$LSW_TEST_LOG"
exec "$@"
EOF
	cat > "$dir/curl" <<'EOF'
#!/bin/sh
echo "curl $*" >> "$LSW_TEST_LOG"
out=; url=
while [ $# -gt 0 ]; do
	case $1 in
	-o) out=$2; shift 2 ;;
	http*) url=$1; shift ;;
	*) shift ;;
	esac
done
[ -n "$out" ] || exit 2
src=${url##*/}
[ -f "$FAKE_RELEASE/$src" ] || { echo "curl: (22) the release has no $src" >&2; exit 22; }
cp "$FAKE_RELEASE/$src" "$out"
EOF
	chmod 755 "$dir/mokutil" "$dir/sudo" "$dir/curl"
}

install_pacman() {	# dir
	cat > "$1/pacman" <<'EOF'
#!/bin/sh
echo "pacman $*" >> "$LSW_TEST_LOG"
case $1 in
-Q)
	case $2 in
	baijiu) v=$FAKE_USER ;;
	baijiu-dkms) v=$FAKE_DKMS ;;
	*) exit 1 ;;
	esac
	[ -n "$v" ] || exit 1
	echo "$2 $v"
	if [ "$FAKE_WARN" = 1 ]; then echo "warning: config file modified" >&2; fi
	exit 0 ;;
-U)
	[ "$FAKE_FAIL" = 1 ] && exit 1
	[ "$FAKE_LOAD" = 1 ] && : > "$LSW_DEVICE"
	exit 0 ;;
esac
exit 1
EOF
	chmod 755 "$1/pacman"
}

install_apt() {	# dir
	cat > "$1/apt-get" <<'EOF'
#!/bin/sh
echo "apt-get $*" >> "$LSW_TEST_LOG"
[ "$1" = install ] || exit 1
[ "$FAKE_FAIL" = 1 ] && exit 1
[ "$FAKE_LOAD" = 1 ] && : > "$LSW_DEVICE"
exit 0
EOF
	cat > "$1/dpkg-query" <<'EOF'
#!/bin/sh
echo "dpkg-query $*" >> "$LSW_TEST_LOG"
for last in "$@"; do :; done
case $last in
baijiu) v=$FAKE_USER ;;
baijiu-dkms) v=$FAKE_DKMS ;;
*) exit 1 ;;
esac
[ -n "$v" ] || exit 1
printf '%s' "$v"
if [ "$FAKE_WARN" = 1 ]; then echo "warning: config-file modified" >&2; fi
EOF
	chmod 755 "$1/apt-get" "$1/dpkg-query"
}

install_os() {	# dir name
	cp "$inst/os/$2" "$1/os-release"
}

install_bin "$inst/arch"; install_pacman "$inst/arch"; install_os "$inst/arch" cachyos
install_bin "$inst/archlinux"; install_pacman "$inst/archlinux"; install_os "$inst/archlinux" arch
install_bin "$inst/deb";  install_apt "$inst/deb"; install_os "$inst/deb" debian12
install_bin "$inst/deb11"; install_apt "$inst/deb11"; install_os "$inst/deb11" debian11
install_bin "$inst/deb11nc"; install_apt "$inst/deb11nc"; install_os "$inst/deb11nc" debian11-nocodename
install_bin "$inst/deb12nc"; install_apt "$inst/deb12nc"; install_os "$inst/deb12nc" debian12-nocodename
install_bin "$inst/deb12ec"; install_apt "$inst/deb12ec"; install_os "$inst/deb12ec" debian12-emptycodename
install_bin "$inst/deb13"; install_apt "$inst/deb13"; install_os "$inst/deb13" debian13
install_bin "$inst/debsid"; install_apt "$inst/debsid"; install_os "$inst/debsid" debian-sid
install_bin "$inst/debnov"; install_apt "$inst/debnov"; install_os "$inst/debnov" debian-noversion
install_bin "$inst/raspbian"; install_apt "$inst/raspbian"; install_os "$inst/raspbian" raspbian12
install_bin "$inst/debnoid"; install_apt "$inst/debnoid"; install_os "$inst/debnoid" debian12-noid
install_bin "$inst/debemptyid"; install_apt "$inst/debemptyid"; install_os "$inst/debemptyid" debian12-emptyid
install_bin "$inst/debemptyver"; install_apt "$inst/debemptyver"; install_os "$inst/debemptyver" debian12-emptyversion
install_bin "$inst/ubuntu"; install_apt "$inst/ubuntu"; install_os "$inst/ubuntu" ubuntu2404
install_bin "$inst/ubuntuconflict"; install_apt "$inst/ubuntuconflict"; install_os "$inst/ubuntuconflict" ubuntu2404-conflict
install_bin "$inst/ubuntunc"; install_apt "$inst/ubuntunc"; install_os "$inst/ubuntunc" ubuntu2404-nocodename
install_bin "$inst/ubuntuec"; install_apt "$inst/ubuntuec"; install_os "$inst/ubuntuec" ubuntu2404-emptycodename
install_bin "$inst/ubuntunov"; install_apt "$inst/ubuntunov"; install_os "$inst/ubuntunov" ubuntu-noble-noversion
install_bin "$inst/ubuntunovec"; install_apt "$inst/ubuntunovec"; install_os "$inst/ubuntunovec" ubuntu-noble-emptyversion
install_bin "$inst/ubuntunoid"; install_apt "$inst/ubuntunoid"; install_os "$inst/ubuntunoid" ubuntu2404-noid
install_bin "$inst/ubuntuemptyid"; install_apt "$inst/ubuntuemptyid"; install_os "$inst/ubuntuemptyid" ubuntu2404-emptyid
install_bin "$inst/ubuntuemptyfields"; install_apt "$inst/ubuntuemptyfields"; install_os "$inst/ubuntuemptyfields" ubuntu2404-emptyfields
install_bin "$inst/ubuntunoblewrongver"; install_apt "$inst/ubuntunoblewrongver"; install_os "$inst/ubuntunoblewrongver" ubuntu-noble-wrongversion
install_bin "$inst/ubuntu2204"; install_apt "$inst/ubuntu2204"; install_os "$inst/ubuntu2204" ubuntu2204
install_bin "$inst/mint"; install_apt "$inst/mint"; install_os "$inst/mint" linuxmint22
install_bin "$inst/unknown"; install_apt "$inst/unknown"; install_os "$inst/unknown" unknown
install_bin "$inst/unknownnoid"; install_apt "$inst/unknownnoid"; install_os "$inst/unknownnoid" unknown-noid
install_bin "$inst/unknownempty"; install_apt "$inst/unknownempty"; install_os "$inst/unknownempty" unknown-empty
install_bin "$inst/noosapt"; install_apt "$inst/noosapt"
install_bin "$inst/none"; install_os "$inst/none" fedora
install_bin "$inst/noos"
install_bin "$inst/dnf"; install_os "$inst/dnf" fedora
printf '#!/bin/sh\nexit 1\n' > "$inst/dnf/dnf"
chmod 755 "$inst/dnf/dnf"
install_bin "$inst/arm"; install_os "$inst/arm" cachyos
rm -f "$inst/arm/uname"
printf '#!/bin/sh\n[ "$1" = -m ] && { echo aarch64; exit 0; }\nexec %s "$@"\n' \
	"$(command -v uname)" > "$inst/arm/uname"
chmod 755 "$inst/arm/uname"
install_bin "$inst/nosudo"; install_pacman "$inst/nosudo"; install_os "$inst/nosudo" cachyos; rm -f "$inst/nosudo/sudo"
install_bin "$inst/nofetch"; install_pacman "$inst/nofetch"; install_os "$inst/nofetch" cachyos; rm -f "$inst/nofetch/curl"
# a machine whose sha256sum warns on stderr, as a wrapper around coreutils might
install_bin "$inst/warn"; install_apt "$inst/warn"; install_os "$inst/warn" debian12
rm -f "$inst/warn/sha256sum"
printf '#!/bin/sh\necho "warning: config-file modified" >&2\nexec %s "$@"\n' \
	"$(command -v sha256sum)" > "$inst/warn/sha256sum"
chmod 755 "$inst/warn/sha256sum"
# and one whose uname does
install_bin "$inst/warnuname"; install_pacman "$inst/warnuname"; install_os "$inst/warnuname" cachyos
rm -f "$inst/warnuname/uname"
printf '#!/bin/sh\necho "warning: config-file modified" >&2\nexec %s "$@"\n' \
	"$(command -v uname)" > "$inst/warnuname/uname"
chmod 755 "$inst/warnuname/uname"

# One release, as the release workflow lays it out: the Arch packages, the
# bookworm and noble .debs with their build metadata, the source tarball, the
# portable bundle, the tarballs' own .sha256 files, and a SHA256SUMS over
# everything else.  The noble files carry .noble before their extension.
release=$inst/dl
printf 'userspace\n' > "$release/baijiu-0.1.0-1-x86_64.pkg.tar.zst"
printf 'module\n' > "$release/baijiu-dkms-0.1.0-1-x86_64.pkg.tar.zst"
printf 'bookworm userspace\n' > "$release/baijiu_0.1.0_amd64.deb"
printf 'bookworm module\n' > "$release/baijiu-dkms_0.1.0_amd64.deb"
printf 'bookworm buildinfo\n' > "$release/baijiu_0.1.0_amd64.buildinfo"
printf 'bookworm changes\n' > "$release/baijiu_0.1.0_amd64.changes"
printf 'noble userspace\n' > "$release/baijiu_0.1.0_amd64.noble.deb"
printf 'noble module\n' > "$release/baijiu-dkms_0.1.0_amd64.noble.deb"
printf 'noble buildinfo\n' > "$release/baijiu_0.1.0_amd64.noble.buildinfo"
printf 'noble changes\n' > "$release/baijiu_0.1.0_amd64.noble.changes"
printf 'source\n' > "$release/baijiu-0.1.0.tar.gz"
bundle=$inst/bundle/baijiu-0.1.0
mkdir -p "$bundle/bin"
printf '#!/bin/sh\nexit 0\n' > "$bundle/bin/bju"
printf '#!/bin/sh\nexit 0\n' > "$bundle/bin/baijiu"
chmod 755 "$bundle/bin/bju" "$bundle/bin/baijiu"
sed 's|@VERSION@|0.1.0|g' "$top/packaging/portable/install.sh" > "$bundle/install.sh"
chmod 755 "$bundle/install.sh"
cp "$top/packaging/portable/baijiu.desktop.in" \
   "$top/packaging/portable/lsw-session@.service.in" "$bundle/"
(cd "$inst/bundle" && tar --zstd -cf "$release/baijiu-0.1.0-x86_64.tar.zst" baijiu-0.1.0)
(cd "$release" &&
	sha256sum baijiu-0.1.0.tar.gz | cut -d' ' -f1 > baijiu-0.1.0.tar.gz.sha256 &&
	sha256sum baijiu-0.1.0-x86_64.tar.zst | cut -d' ' -f1 > baijiu-0.1.0-x86_64.tar.zst.sha256 &&
	find . -maxdepth 1 -type f ! -name SHA256SUMS -printf '%f\n' |
	LC_ALL=C sort | xargs sha256sum > SHA256SUMS)
# a release that carried only the bookworm .deb files: a noble machine must not
# silently install those instead
mkdir -p "$inst/dl-bookworm"
cp "$release/baijiu_0.1.0_amd64.deb" "$release/baijiu-dkms_0.1.0_amd64.deb" \
   "$inst/dl-bookworm/"
(cd "$inst/dl-bookworm" && sha256sum baijiu_0.1.0_amd64.deb \
	baijiu-dkms_0.1.0_amd64.deb > SHA256SUMS)
# the same release with the noble module's digest wrong
mkdir -p "$inst/dl-noble-bad"
cp "$release"/* "$inst/dl-noble-bad/"
(cd "$inst/dl-noble-bad" &&
	find . -maxdepth 1 -type f ! -name SHA256SUMS \
		-printf '%f\n' | LC_ALL=C sort | xargs sha256sum |
	awk '{ if ($2 == "baijiu-dkms_0.1.0_amd64.noble.deb")
		$1 = "0000000000000000000000000000000000000000000000000000000000000000";
		print }' > SHA256SUMS)
# a release whose sums are not of its files
mkdir -p "$inst/dl-bad"
cp "$release/baijiu-0.1.0-1-x86_64.pkg.tar.zst" "$inst/dl-bad/"
echo "0000000000000000000000000000000000000000000000000000000000000000  baijiu-0.1.0-1-x86_64.pkg.tar.zst" \
	> "$inst/dl-bad/SHA256SUMS"
# a release whose sums also name a package through a path, which the wildcard
# that finds the package must not take for a second package of the release
mkdir -p "$inst/dl-slash"
cp "$release"/*.zst "$release"/*.deb "$release/SHA256SUMS" "$inst/dl-slash/"
printf '%s  baijiu-0.1.0-1/../baijiu-0.1.0-1-x86_64.pkg.tar.zst\n' \
	"$(sha256sum "$release/baijiu-0.1.0-1-x86_64.pkg.tar.zst" | cut -d' ' -f1)" \
	>> "$inst/dl-slash/SHA256SUMS"
# the same files, for --from, with the sums that came beside them
cp "$release/baijiu-0.1.0-1-x86_64.pkg.tar.zst" \
   "$release/baijiu-dkms_0.1.0_amd64.deb" "$release/baijiu_0.1.0_amd64.deb" \
   "$release/baijiu_0.1.0_amd64.noble.deb" \
   "$release/baijiu-dkms_0.1.0_amd64.noble.deb" \
   "$release/baijiu-0.1.0-x86_64.tar.zst" "$inst/from/"
(cd "$inst/from" && sha256sum baijiu-0.1.0-1-x86_64.pkg.tar.zst \
	baijiu_0.1.0_amd64.deb baijiu-dkms_0.1.0_amd64.deb \
	baijiu_0.1.0_amd64.noble.deb baijiu-dkms_0.1.0_amd64.noble.deb \
	baijiu-0.1.0-x86_64.tar.zst > SHA256SUMS)
cp "$release/baijiu_0.1.0_amd64.deb" "$inst/from/baijiu_0.2.0_amd64.deb"
: > "$inst/from/baijiu-0.1.0.tar.gz"
cp "$release/baijiu_0.1.0_amd64.deb" "$inst/from-nosum/"
cp "$release/baijiu_0.1.0_amd64.deb" "$inst/from-bad/"
echo "0000000000000000000000000000000000000000000000000000000000000000  baijiu_0.1.0_amd64.deb" \
	> "$inst/from-bad/SHA256SUMS"
# the same file with a .sha256 that holds only the digest, as some publish it
mkdir -p "$inst/from-bare"
cp "$release/baijiu_0.1.0_amd64.deb" "$inst/from-bare/"
(cd "$inst/from-bare" &&
	sha256sum baijiu_0.1.0_amd64.deb | cut -d' ' -f1 > baijiu_0.1.0_amd64.deb.sha256)

FAKE_RELEASE_DIR=$inst/dl
FAKE_CACHE=$inst/cache
FAKE_MODULES=$inst/modules
FAKE_SB=off
FAKE_USER=
FAKE_DKMS=
FAKE_LOAD=
FAKE_FAIL=
FAKE_WARN=

install_run() {	# machine arguments...
	local machine=$1

	shift
	env PATH="$machine" HOME="$inst/home" XDG_CACHE_HOME="$FAKE_CACHE" \
		XDG_DATA_HOME="$inst/data" XDG_CONFIG_HOME="$inst/config" \
		LSW_TEST_LOG="$inst/log" LSW_MODULES_DIR="$FAKE_MODULES" \
		LSW_OS_RELEASE="$machine/os-release" \
		LSW_DEVICE="$inst/dev/lsw" LSW_ROOT="$inst/root" \
		FAKE_RELEASE="$FAKE_RELEASE_DIR" FAKE_SB="$FAKE_SB" \
		FAKE_USER="$FAKE_USER" FAKE_DKMS="$FAKE_DKMS" \
		FAKE_LOAD="$FAKE_LOAD" FAKE_FAIL="$FAKE_FAIL" FAKE_WARN="$FAKE_WARN" \
		"$lsw" install "$@"
}

install_reset() {
	: > "$inst/log"
	rm -f "$inst/dev/lsw"
}

install_run_status() {	# name status machine arguments...
	local name=$1 want=$2 machine=$3 out got

	shift 3
	out=$(install_run "$machine" "$@" 2>&1)
	got=$?
	printf '%s\n' "$out" > "$inst/out"
	if [ "$got" = "$want" ]; then
		echo "PASS $name"
	else
		echo "FAIL $name (status $got, wanted $want)"
		printf '%s\n' "$out" | tail -n 20 | sed 's/^/     /'
		status=1
	fi
}

said() { grep -qE -- "$1" "$inst/out"; }
said_not() { ! grep -qE -- "$1" "$inst/out"; }
ran() { grep -qE -- "$1" "$inst/log"; }
ran_not() { ! grep -qE -- "$1" "$inst/log"; }

# the arguments, and a build that does not say which release it is
install_reset
install_run_status "an argument that is not one" 1 "$inst/arch" --nope
install_run_status "--version without a version" 1 "$inst/arch" --version
install_run_status "--from without a file" 1 "$inst/arch" --from
install_run_status "--version and a file of another version" 1 "$inst/arch" \
	--version 0.1.0 --from "$inst/from/baijiu_0.2.0_amd64.deb"
check "the usage names install" sh -c '"$1" --help | grep -q "bju install"' sh "$lsw"
if "$lsw" --version | awk '{print $2}' | grep -qE '^v?[0-9]+\.[0-9]+\.[0-9]+$'; then
	echo "SKIP install without --version: this build says it is a release"
else
	install_run_status "no version, and this bju is not a release" 1 "$inst/arch" --check
	check "and it says what to do" said 'say bju install --version'
fi

# ---- what bju install finds -----------------------------------------

install_reset
install_run_status "Arch derivative, headers, nothing installed" 0 "$inst/arch" --check --version 0.1.0
check "it found pacman" said '\(pacman\)'
check "it read the distribution" said '^system: +CachyOS \(pacman\), .*cachyos'
check "it found the headers" said 'headers present'
check "it read Secure Boot" said '^secure boot: off'
check "it names the release" said '^plan:     download v0\.1\.0'
check "it would run pacman for the userspace" said '(sudo )?pacman -U .*baijiu-0\.1\.0-<pkgrel>-x86_64\.pkg\.tar\.zst'
check "and for the module" said 'baijiu-dkms-0\.1\.0-<pkgrel>-x86_64\.pkg\.tar\.zst'
check "a check downloads nothing" ran_not '^curl '
check "and installs nothing" ran_not '^(sudo )?pacman -U '
check "and runs nothing as root" ran_not '^sudo '
check "and writes nothing in the cache" test ! -e "$inst/cache/lsw/install/v0.1.0"

install_reset
FAKE_MODULES=$inst/nomodules
mkdir -p "$FAKE_MODULES/$(uname -r)"
printf 'linux-test\n' > "$FAKE_MODULES/$(uname -r)/pkgbase"
install_run_status "Arch without headers" 6 "$inst/arch" --check --version 0.1.0
check "it says there are none" said '^kernel: .*no headers'
check "the plan is the userspace only" said '(sudo )?pacman -U .*baijiu-0\.1\.0-<pkgrel>'
check "the module package is not in it" said_not 'baijiu-dkms'
check "and it says what would give headers" said 'no headers for .*install linux-test-headers first'
install_reset
FAKE_MODULES=$inst/nopkgbase
mkdir -p "$FAKE_MODULES/$(uname -r)"
install_run_status "Arch without headers or a package name" 6 "$inst/arch" --check --version 0.1.0
check "and it says what would give headers" said 'no headers for .*install the headers of .* first'
FAKE_MODULES=$inst/modules

install_reset
FAKE_USER=0.1.0-1
FAKE_DKMS=0.1.0-1
: > "$inst/dev/lsw"
install_run_status "the same version already there" 4 "$inst/arch" --check --version 0.1.0
check "it says so, and that the module is loaded" said 'already installed, and lsw\.ko is loaded'
FAKE_USER=
FAKE_DKMS=

install_reset
FAKE_USER=0.2.0-1
FAKE_DKMS=0.2.0-1
install_run_status "a newer version is installed" 5 "$inst/arch" --check --version 0.1.0
check "it will not go back" said 'newer than 0\.1\.0'
FAKE_USER=
FAKE_DKMS=

# a package manager that warns on a successful query: the warning is not the answer
install_reset
FAKE_USER=0.1.0-1
FAKE_DKMS=0.1.0-1
FAKE_WARN=1
: > "$inst/dev/lsw"
install_run_status "a pacman that warns on stderr" 4 "$inst/arch" --check --version 0.1.0
check "the version is read from its own line" said '^installed: 0\.1\.0 \('
check "the warning is not taken for the version" said_not 'installed: .*modified'
FAKE_USER=
FAKE_DKMS=
FAKE_WARN=

install_reset
FAKE_USER=0.1.0-1
FAKE_DKMS=0.1.0-1
FAKE_WARN=1
: > "$inst/dev/lsw"
install_run_status "a dpkg-query that warns on stderr" 4 "$inst/deb" --check --version 0.1.0
check "the version is read from its own line" said '^installed: 0\.1\.0 \('
check "the warning is not taken for the version" said_not 'installed: .*modified'
FAKE_USER=
FAKE_DKMS=
FAKE_WARN=

install_reset
install_run_status "a uname that warns on stderr" 0 "$inst/warnuname" --check --version 0.1.0
check "the machine is still x86_64" said '^system: .*x86_64'
check "the warning is not taken for the machine" said_not 'system: .*modified'

# a tree of make install is installed, but it is not the package of that version
install_reset
FAKE_DKMS=0.1.0-1
: > "$inst/dev/lsw"
mkdir -p "$inst/root/0.1.0"
ln -sfn 0.1.0 "$inst/root/current"
install_run_status "a tree of make install is not the package" 0 "$inst/arch" --check --version 0.1.0
check "the package would be installed over it" said '(sudo )?pacman -U .*baijiu-0\.1\.0-<pkgrel>-x86_64\.pkg\.tar\.zst'
FAKE_DKMS=
rm -rf "$inst/root/0.1.0" "$inst/root/current"

install_reset
install_run_status "Arch Linux" 0 "$inst/archlinux" --check --version 0.1.0
check "it found pacman" said '\(pacman\)'
check "it read the distribution" said '^system: +Arch Linux \(pacman\), .*arch rolling'
check "it plans the Arch package" said '(sudo )?pacman -U .*baijiu-0\.1\.0-<pkgrel>-x86_64\.pkg\.tar\.zst'

install_reset
install_run_status "Debian 12, the two .debs" 0 "$inst/deb" --check --version 0.1.0
check "it found apt-get" said '\(apt-get\)'
check "it read the distribution" said '^system: .* \(apt-get\), .*debian 12 \(bookworm\)'
check "it would install both .debs" said '(sudo )?apt-get install .*baijiu_0\.1\.0_amd64\.deb .*baijiu-dkms_0\.1\.0_amd64\.deb'
check "the noble .debs are not planned" said_not 'baijiu.*\.noble\.deb'

install_reset
install_run_status "Debian 12 without a codename, the two .debs" 0 "$inst/deb12nc" --check --version 0.1.0
check "it found apt-get" said '\(apt-get\)'
check "the system line has no empty parentheses" said '^system: .*\(apt-get\), .*debian 12$'
check "it would install both .debs" said '(sudo )?apt-get install .*baijiu_0\.1\.0_amd64\.deb .*baijiu-dkms_0\.1\.0_amd64\.deb'
check "it does not refuse Debian 12" said_not 'is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'

install_reset
install_run_status "Debian 12 with an empty codename, the two .debs" 0 "$inst/deb12ec" --check --version 0.1.0
check "an empty codename is absent" said '^system: .*\(apt-get\), .*debian 12$'
check "it does not print empty parentheses" said_not 'debian 12 \(\)'
check "it would install both .debs" said '(sudo )?apt-get install .*baijiu_0\.1\.0_amd64\.deb .*baijiu-dkms_0\.1\.0_amd64\.deb'

install_reset
install_run_status "Debian 11 is not Debian 12" 0 "$inst/deb11" --check --version 0.1.0
check "it says why" said 'Debian GNU/Linux 11 .* \(debian 11\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "the bookworm .debs are not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "Debian 11 without a codename is not Debian 12" 0 "$inst/deb11nc" --check --version 0.1.0
check "the version alone refuses it" said 'Debian GNU/Linux 11 \(debian 11\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "the bookworm .debs are not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "Debian 13 is not Debian 12" 0 "$inst/deb13" --check --version 0.1.0
check "it says why" said 'Debian GNU/Linux 13 .* \(debian 13\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "the bookworm .debs are not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "a conflicting codename is not Debian 12" 0 "$inst/debsid" --check --version 0.1.0
check "it says why" said 'Debian GNU/Linux sid \(debian 12\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "the bookworm .debs are not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "Debian without a VERSION_ID is not Debian 12" 0 "$inst/debnov" --check --version 0.1.0
check "it says why" said 'Debian GNU/Linux \(bookworm\) \(debian\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "the bookworm .debs are not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "a derivative claiming Debian 12 is not Debian 12" 0 "$inst/raspbian" --check --version 0.1.0
check "it names its own id and version" said 'Raspbian GNU/Linux 12 .* \(raspbian 12\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "ID_LIKE does not make it Debian" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'
check "and offers --from for a matching .deb" said 'bju install --from FILE'

install_reset
install_run_status "Debian 12 with no ID is not Debian 12" 0 "$inst/debnoid" --check --version 0.1.0
check "it says why" said 'Debian GNU/Linux 12 \(bookworm\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "the bookworm .debs are not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "Debian 12 with an empty ID is not Debian 12" 0 "$inst/debemptyid" --check --version 0.1.0
check "it says why" said 'Debian GNU/Linux 12 \(bookworm\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "the bookworm .debs are not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "Debian 12 with an empty VERSION_ID is not Debian 12" 0 "$inst/debemptyver" --check --version 0.1.0
check "it says why" said 'Debian GNU/Linux 12 \(bookworm\) \(debian\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "the bookworm .debs are not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "Ubuntu 24.04, the two noble .debs" 0 "$inst/ubuntu" --check --version 0.1.0
check "it found apt-get" said '\(apt-get\)'
check "it read the distribution" said '^system: .*ubuntu 24\.04 \(noble\)'
check "it names the release" said '^plan:     download v0\.1\.0'
check "it would install the noble userspace .deb" said '(sudo )?apt-get install .*baijiu_0\.1\.0_amd64\.noble\.deb'
check "and the noble module .deb" said 'baijiu-dkms_0\.1\.0_amd64\.noble\.deb'
check "the bookworm userspace .deb is not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "nor the bookworm module .deb" said_not 'baijiu-dkms_0\.1\.0_amd64\.deb'
check "it does not refuse noble" said_not 'is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "it plans no portable bundle" said_not 'unpack .*baijiu-0\.1\.0-x86_64\.tar\.zst'
check "a check downloads nothing" ran_not '^curl '
check "and writes nothing in the cache" test ! -e "$inst/cache/lsw/install/v0.1.0"

install_reset
install_run_status "Ubuntu 24.04 without a codename, the noble .debs" 0 "$inst/ubuntunc" --check --version 0.1.0
check "a missing codename is absent" said '^system: .*ubuntu 24\.04$'
check "it would install the noble userspace .deb" said '(sudo )?apt-get install .*baijiu_0\.1\.0_amd64\.noble\.deb'
check "and the noble module .deb" said 'baijiu-dkms_0\.1\.0_amd64\.noble\.deb'

install_reset
install_run_status "Ubuntu 24.04 with an empty codename, the noble .debs" 0 "$inst/ubuntuec" --check --version 0.1.0
check "an empty codename is absent" said '^system: .*ubuntu 24\.04$'
check "it does not print empty parentheses" said_not 'ubuntu 24\.04 \(\)'
check "it would install the noble userspace .deb" said '(sudo )?apt-get install .*baijiu_0\.1\.0_amd64\.noble\.deb'
check "and the noble module .deb" said 'baijiu-dkms_0\.1\.0_amd64\.noble\.deb'

install_reset
install_run_status "Ubuntu without a VERSION_ID but noble codename, the noble .debs" 0 "$inst/ubuntunov" --check --version 0.1.0
check "it read the codename alone" said '^system: .*ubuntu \(noble\)'
check "it would install the noble userspace .deb" said '(sudo )?apt-get install .*baijiu_0\.1\.0_amd64\.noble\.deb'
check "and the noble module .deb" said 'baijiu-dkms_0\.1\.0_amd64\.noble\.deb'

install_reset
install_run_status "Ubuntu with an empty VERSION_ID but noble codename, the noble .debs" 0 "$inst/ubuntunovec" --check --version 0.1.0
check "an empty VERSION_ID is absent" said '^system: .*ubuntu \(noble\)'
check "it would install the noble userspace .deb" said '(sudo )?apt-get install .*baijiu_0\.1\.0_amd64\.noble\.deb'
check "and the noble module .deb" said 'baijiu-dkms_0\.1\.0_amd64\.noble\.deb'

install_reset
install_run_status "Ubuntu 24.04 with a conflicting codename is not noble" 0 "$inst/ubuntuconflict" --check --version 0.1.0
check "it gives the generic refusal" said 'Ubuntu 24\.04\.1 LTS \(ubuntu 24\.04\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "it plans no noble .deb" said_not 'baijiu.*\.noble\.deb'
check "the bookworm .debs are not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'
check "and offers --from for a matching .deb" said 'bju install --from FILE'

install_reset
install_run_status "Ubuntu 24.04 without an ID is not noble" 0 "$inst/ubuntunoid" --check --version 0.1.0
check "it gives the generic refusal" said 'Ubuntu 24\.04\.1 LTS is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "it plans no noble .deb" said_not 'baijiu.*\.noble\.deb'
check "the bookworm .debs are not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "Ubuntu 24.04 with an empty ID is not noble" 0 "$inst/ubuntuemptyid" --check --version 0.1.0
check "an empty ID is absent" said '^system: +Ubuntu 24\.04\.1 LTS \(apt-get\), x86_64$'
check "it gives the generic refusal" said 'Ubuntu 24\.04\.1 LTS is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "it plans no noble .deb" said_not 'baijiu.*\.noble\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "Ubuntu 24.04 with empty version and codename is not noble" 0 "$inst/ubuntuemptyfields" --check --version 0.1.0
check "it prints no empty fields" said '^system: .*ubuntu$'
check "it gives the generic refusal" said 'Ubuntu 24\.04\.1 LTS \(ubuntu\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "it plans no noble .deb" said_not 'baijiu.*\.noble\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "Ubuntu 22.04 with a noble codename is not noble" 0 "$inst/ubuntunoblewrongver" --check --version 0.1.0
check "the version has to agree" said 'Ubuntu 22\.04\.5 LTS \(ubuntu 22\.04\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "it plans no noble .deb" said_not 'baijiu.*\.noble\.deb'
check "the bookworm .debs are not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "Ubuntu 22.04 is not Ubuntu 24.04" 0 "$inst/ubuntu2204" --check --version 0.1.0
check "it gives the generic refusal" said 'Ubuntu 22\.04\.5 LTS \(ubuntu 22\.04\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "it plans no noble .deb" said_not 'baijiu.*\.noble\.deb'
check "the bookworm .debs are not planned" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "an apt derivative is not Debian 12" 0 "$inst/mint" --check --version 0.1.0
check "it names its own id and version" said 'Linux Mint 22 \(linuxmint 22\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "ID_LIKE does not make it Debian" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'
check "and offers --from for a matching .deb" said 'bju install --from FILE'

install_reset
install_run_status "an unknown apt distribution is not Debian 12" 0 "$inst/unknown" --check --version 0.1.0
check "it names its own id and version" said 'Mystery Linux 1 \(mystery 1\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "it does not plan the bookworm .debs" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "an apt machine without ID or VERSION_ID is not Debian 12" 0 "$inst/unknownnoid" --check --version 0.1.0
check "it names it without empty fields" said '^system: +Mystery Linux 1 \(apt-get\), x86_64$'
check "it gives the generic refusal" said 'Mystery Linux 1 is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "it does not plan the bookworm .debs" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "an apt machine with empty os-release fields is not Debian 12" 0 "$inst/unknownempty" --check --version 0.1.0
check "it names it without empty fields" said '^system: +Mystery Linux 1 \(apt-get\), x86_64$'
check "it gives the generic refusal" said 'Mystery Linux 1 is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "it does not plan the bookworm .debs" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "an apt machine with no os-release is not Debian 12" 0 "$inst/noosapt" --check --version 0.1.0
check "it calls the system Linux" said '^system: +Linux \(apt-get\), x86_64$'
check "it gives the generic refusal" said 'Linux is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "it does not plan the bookworm .debs" said_not 'baijiu_0\.1\.0_amd64\.deb'
check "it plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "no os-release at all" 0 "$inst/noos" --check --version 0.1.0
check "it calls the system Linux" said '^system: +Linux \(no package manager\)'
check "and still plans the portable bundle" said 'unpack .*/baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "dnf has no package of ours" 0 "$inst/dnf" --check --version 0.1.0
check "it read the distribution" said '^system: .*fedora 41'
check "so the portable bundle" said 'unpack .*baijiu-0\.1\.0-x86_64\.tar\.zst'
check "and its install.sh" said 'run .*/baijiu-0\.1\.0/install\.sh'
install_run_status "no package manager at all" 0 "$inst/none" --check --version 0.1.0
check "the same bundle" said 'unpack .*baijiu-0\.1\.0-x86_64\.tar\.zst'

install_reset
install_run_status "the releases are for x86_64" 2 "$inst/arm" --check --version 0.1.0
check "and it says so" said 'releases are for x86_64, and this machine is aarch64'

# ---- what it downloads and installs ---------------------------------

install_reset
FAKE_LOAD=1
install_run_status "the Arch packages, from the release" 0 "$inst/arch" --version 0.1.0
check "SHA256SUMS comes from the release" ran "curl .*releases/download/v0\.1\.0/SHA256SUMS"
check "so does the userspace package" ran "releases/download/v0\.1\.0/baijiu-0\.1\.0-1-x86_64\.pkg\.tar\.zst"
check "and the module" ran "releases/download/v0\.1\.0/baijiu-dkms-0\.1\.0-1-x86_64\.pkg\.tar\.zst"
check "the sums were checked" said 'is the one in SHA256SUMS'
check "pacman ran with both packages" ran "pacman -U $inst/cache/lsw/install/v0\.1\.0/baijiu-0\.1\.0-1-x86_64\.pkg\.tar\.zst $inst/cache/lsw/install/v0\.1\.0/baijiu-dkms-0\.1\.0-1-x86_64\.pkg\.tar\.zst"
check "the module is loaded" said 'is installed, and lsw\.ko is loaded'
if [ "$(id -u)" != 0 ]; then
	check "the command is shown before sudo runs it" ran '^sudo pacman -U '
	check "and the output says it runs as root" said '^root:     sudo pacman -U '
fi

install_reset
FAKE_LOAD=1
install_run_status "a second install uses the cache" 0 "$inst/arch" --version 0.1.0
check "nothing is downloaded" ran_not '^curl '
check "the archives were there" said '^have: '
FAKE_LOAD=

install_reset
FAKE_RELEASE_DIR=$inst/dl-bad
FAKE_CACHE=$inst/cache-bad
rm -rf "$inst/cache-bad"
install_run_status "a digest that is not the release's" 3 "$inst/arch" --version 0.1.0
check "it says the digests differ" said 'is not the one the release names'
check "and nothing was installed" ran_not 'pacman -U '
FAKE_RELEASE_DIR=$inst/dl
FAKE_CACHE=$inst/cache

install_reset
FAKE_LOAD=1
FAKE_RELEASE_DIR=$inst/dl-slash
FAKE_CACHE=$inst/cache-slash
rm -rf "$inst/cache-slash"
install_run_status "a name with a path is not a package of the release" 0 "$inst/arch" --version 0.1.0
check "the package the release names was installed" ran \
	"pacman -U $inst/cache-slash/lsw/install/v0\.1\.0/baijiu-0\.1\.0-1-x86_64\.pkg\.tar\.zst"
check "and it was the one in the sums" said 'baijiu-0\.1\.0-1-x86_64\.pkg\.tar\.zst is the one in SHA256SUMS'
rm -rf "$inst/cache-slash"
FAKE_RELEASE_DIR=$inst/dl
FAKE_CACHE=$inst/cache
FAKE_LOAD=

install_reset
FAKE_CACHE=$inst/cache-nofetch
rm -rf "$inst/cache-nofetch"
install_run_status "no curl or wget" 3 "$inst/nofetch" --version 0.1.0
check "it says what is needed" said 'curl or wget is needed'
FAKE_CACHE=$inst/cache

install_reset
FAKE_FAIL=1
install_run_status "a package manager that fails" 3 "$inst/arch" --version 0.1.0
check "the failure is not masked" said 'failed \(status 1\); the installation is not finished'
FAKE_FAIL=

install_reset
install_run_status "the module did not load" 8 "$inst/arch" --version 0.1.0
check "it says so" said 'but lsw\.ko did not load'
check "and where to look" said 'bju doctor, and dmesg'

install_reset
FAKE_SB=on
install_run_status "Secure Boot keeps the module out" 7 "$inst/arch" --version 0.1.0
check "it names Secure Boot" said 'did not load: Secure Boot is on'
check "and says to sign and enrol it" said 'enrol'
FAKE_SB=off

install_reset
FAKE_USER=0.1.0-1
FAKE_LOAD=1
install_run_status "the module package is added to what is there" 0 "$inst/arch" --version 0.1.0
check "only baijiu-dkms is installed" sh -c 'grep -qxF -- "$1" "$2"' sh \
	"pacman -U $inst/cache/lsw/install/v0.1.0/baijiu-dkms-0.1.0-1-x86_64.pkg.tar.zst" \
	"$inst/log"
check "the userspace is left alone" ran_not "pacman -U .*/baijiu-0\.1\.0-1-x86_64\.pkg\.tar\.zst"
FAKE_USER=
FAKE_LOAD=

install_reset
FAKE_LOAD=1
install_run_status "the two .debs, from the release" 0 "$inst/deb" --version 0.1.0
check "apt-get ran with both .debs" ran "apt-get install $inst/cache/lsw/install/v0\.1\.0/baijiu_0\.1\.0_amd64\.deb $inst/cache/lsw/install/v0\.1\.0/baijiu-dkms_0\.1\.0_amd64\.deb"
check "the bookworm userspace .deb was downloaded" ran "releases/download/v0\.1\.0/baijiu_0\.1\.0_amd64\.deb"
check "and the bookworm module .deb" ran "releases/download/v0\.1\.0/baijiu-dkms_0\.1\.0_amd64\.deb"
check "no noble .deb was downloaded for Debian 12" ran_not "releases/download/v0\.1\.0/.*\.noble\.deb"
check "the module is loaded" said 'is installed, and lsw\.ko is loaded'
FAKE_LOAD=

install_reset
FAKE_LOAD=1
FAKE_CACHE=$inst/cache-ubuntu
rm -rf "$FAKE_CACHE"
install_run_status "Ubuntu 24.04 installs the noble .debs, from the release" 0 "$inst/ubuntu" --version 0.1.0
check "SHA256SUMS comes from the release" ran "curl .*releases/download/v0\.1\.0/SHA256SUMS"
check "the noble userspace package is downloaded" ran "releases/download/v0\.1\.0/baijiu_0\.1\.0_amd64\.noble\.deb"
check "and the noble module package" ran "releases/download/v0\.1\.0/baijiu-dkms_0\.1\.0_amd64\.noble\.deb"
check "the bookworm userspace .deb is not downloaded" ran_not "releases/download/v0\.1\.0/baijiu_0\.1\.0_amd64\.deb"
check "nor the bookworm module .deb" ran_not "releases/download/v0\.1\.0/baijiu-dkms_0\.1\.0_amd64\.deb"
check "the noble userspace digest was checked" said 'baijiu_0\.1\.0_amd64\.noble\.deb is the one in SHA256SUMS'
check "the noble module digest was checked" said 'baijiu-dkms_0\.1\.0_amd64\.noble\.deb is the one in SHA256SUMS'
check "apt-get ran with both noble .debs" ran "apt-get install $inst/cache-ubuntu/lsw/install/v0\.1\.0/baijiu_0\.1\.0_amd64\.noble\.deb $inst/cache-ubuntu/lsw/install/v0\.1\.0/baijiu-dkms_0\.1\.0_amd64\.noble\.deb"
check "the cached files are the noble ones" sh -c 'test -f "$1" && test -f "$2" && test ! -e "$3"' sh \
	"$inst/cache-ubuntu/lsw/install/v0.1.0/baijiu_0.1.0_amd64.noble.deb" \
	"$inst/cache-ubuntu/lsw/install/v0.1.0/baijiu-dkms_0.1.0_amd64.noble.deb" \
	"$inst/cache-ubuntu/lsw/install/v0.1.0/baijiu_0.1.0_amd64.deb"
check "the module is loaded" said 'is installed, and lsw\.ko is loaded'
FAKE_LOAD=

install_reset
FAKE_LOAD=1
install_run_status "a second noble install uses the cache" 0 "$inst/ubuntu" --version 0.1.0
check "nothing is downloaded" ran_not '^curl '
check "the archives were there" said '^have: '
check "and apt-get got the cached noble .debs" ran "apt-get install $inst/cache-ubuntu/lsw/install/v0\.1\.0/baijiu_0\.1\.0_amd64\.noble\.deb $inst/cache-ubuntu/lsw/install/v0\.1\.0/baijiu-dkms_0\.1\.0_amd64\.noble\.deb"
FAKE_LOAD=

install_reset
FAKE_RELEASE_DIR=$inst/dl-noble-bad
FAKE_CACHE=$inst/cache-noble-bad
rm -rf "$FAKE_CACHE"
install_run_status "a noble digest that is not the release's" 3 "$inst/ubuntu" --version 0.1.0
check "it says the digests differ" said 'is not the one the release names'
check "and nothing was installed" ran_not 'apt-get install'
check "and it did not fall back to bookworm" ran_not "releases/download/v0\.1\.0/baijiu_0\.1\.0_amd64\.deb"
check "nor to the portable bundle" ran_not 'baijiu-0\.1\.0-x86_64\.tar\.zst'
FAKE_RELEASE_DIR=$inst/dl
FAKE_CACHE=$inst/cache

install_reset
FAKE_RELEASE_DIR=$inst/dl-bookworm
FAKE_CACHE=$inst/cache-noble-missing
rm -rf "$FAKE_CACHE"
install_run_status "Ubuntu 24.04 without noble assets does not fall back to bookworm" 2 "$inst/ubuntu" --version 0.1.0
check "it names the missing noble package" said 'the release of 0\.1\.0 has no baijiu_0\.1\.0_amd64\.noble\.deb'
check "the bookworm .deb is not downloaded" ran_not "releases/download/v0\.1\.0/baijiu_0\.1\.0_amd64\.deb"
check "nor is the bundle" ran_not 'baijiu-0\.1\.0-x86_64\.tar\.zst'
check "and apt-get did not run" ran_not 'apt-get install'
FAKE_RELEASE_DIR=$inst/dl
FAKE_CACHE=$inst/cache

install_reset
FAKE_LOAD=1
FAKE_CACHE=$inst/cache-noble-nh
rm -rf "$FAKE_CACHE"
FAKE_MODULES=$inst/noble-nomodules
mkdir -p "$FAKE_MODULES/$(uname -r)"
install_run_status "Ubuntu 24.04 without headers plans the userspace only" 6 "$inst/ubuntu" --check --version 0.1.0
check "the plan has the noble userspace .deb" said '(sudo )?apt-get install .*baijiu_0\.1\.0_amd64\.noble\.deb'
check "the module package is not in it" said_not 'baijiu-dkms_0\.1\.0_amd64\.noble\.deb'
check "and it says what would give headers" said 'no headers for .*install linux-headers-.* first'
install_reset
install_run_status "Ubuntu 24.04 installation without headers" 6 "$inst/ubuntu" --version 0.1.0
check "only the userspace noble .deb is installed" ran "apt-get install $inst/cache-noble-nh/lsw/install/v0\.1\.0/baijiu_0\.1\.0_amd64\.noble\.deb$"
check "the module package is not installed" ran_not 'apt-get install .*baijiu-dkms'
check "it says the module was not built" said 'no headers'
FAKE_MODULES=$inst/modules
FAKE_CACHE=$inst/cache
FAKE_LOAD=

install_reset
FAKE_CACHE=$inst/cache-ubuntu
FAKE_SB=on
install_run_status "Secure Boot keeps the noble module out" 7 "$inst/ubuntu" --version 0.1.0
check "it names Secure Boot" said 'did not load: Secure Boot is on'
check "it installed the noble .debs" ran 'apt-get install .*\.noble\.deb'
FAKE_SB=off
install_reset
install_run_status "the noble module did not load" 8 "$inst/ubuntu" --version 0.1.0
check "it says so" said 'but lsw\.ko did not load'
check "and says where to look" said 'bju doctor, and dmesg'
FAKE_CACHE=$inst/cache

rm -rf "$inst/data" "$inst/home"
mkdir -p "$inst/home"
FAKE_CACHE=$inst/cache-noid
rm -rf "$inst/cache-noid"
install_reset
install_run_status "an apt machine with no ID installs the portable bundle, not bookworm .debs" 0 \
	"$inst/debnoid" --version 0.1.0
check "it says why the .debs are not used" said 'Debian GNU/Linux 12 \(bookworm\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\)'
check "no .deb was downloaded" ran_not 'releases/download/v0\.1\.0/baijiu.*\.deb'
check "apt-get did not run" ran_not 'apt-get install'
check "the portable bundle was downloaded" ran 'releases/download/v0\.1\.0/baijiu-0\.1\.0-x86_64\.tar\.zst'
check "and installed for this user" said 'is installed for this user'
FAKE_CACHE=$inst/cache

# ---- a file instead of a release ------------------------------------

install_reset
install_run_status "a file that is the userspace package" 8 "$inst/deb" \
	--from "$inst/from/baijiu_0.1.0_amd64.deb"
check "the file was checked" said 'baijiu_0\.1\.0_amd64\.deb is the one in SHA256SUMS'
check "only the file was installed" ran "apt-get install $inst/from/baijiu_0\.1\.0_amd64\.deb$"
check "and the module package is named" said 'baijiu-dkms is a package of its own'

install_reset
FAKE_LOAD=1
install_run_status "the module package of a local file" 0 "$inst/deb" \
	--from "$inst/from/baijiu-dkms_0.1.0_amd64.deb"
check "it installs the one file" ran "apt-get install $inst/from/baijiu-dkms_0\.1\.0_amd64\.deb$"
FAKE_LOAD=

install_reset
install_run_status "a local file with a digest that is not its own" 3 "$inst/deb" \
	--from "$inst/from-bad/baijiu_0.1.0_amd64.deb"
check "it says the digests differ" said 'is not the one the release names'
check "nothing is installed" ran_not 'apt-get install'

install_reset
install_run_status "a check of a file with a digest that is not its own" 3 "$inst/deb" \
	--check --from "$inst/from-bad/baijiu_0.1.0_amd64.deb"
check "it says the digests differ, as the real run would" said 'is not the one the release names'
check "and plans nothing" said_not '^plan:'

install_reset
install_run_status "a check of a file that the sums beside it own" 0 "$inst/deb" \
	--check --from "$inst/from/baijiu_0.1.0_amd64.deb"
check "the file was checked" said 'baijiu_0\.1\.0_amd64\.deb is the one in SHA256SUMS'
check "and nothing ran as root" ran_not '^sudo '

install_reset
FAKE_LOAD=1
install_run_status "a local file with no sums beside it" 0 "$inst/deb" \
	--from "$inst/from-nosum/baijiu_0.1.0_amd64.deb"
check "it says it is unverified" said 'bju: unverified: there is no SHA256SUMS or \.sha256 beside'
FAKE_LOAD=

install_reset
FAKE_LOAD=1
install_run_status "a .sha256 that holds only the digest" 0 "$inst/deb" \
	--from "$inst/from-bare/baijiu_0.1.0_amd64.deb"
check "the digest was checked" said 'baijiu_0\.1\.0_amd64\.deb is the one in SHA256SUMS'
check "and the file was installed" ran "apt-get install $inst/from-bare/baijiu_0\.1\.0_amd64\.deb$"
FAKE_LOAD=

install_reset
FAKE_LOAD=1
install_run_status "a sha256sum that warns on stderr" 0 "$inst/warn" \
	--from "$inst/from/baijiu_0.1.0_amd64.deb"
check "the digest was still checked" said 'baijiu_0\.1\.0_amd64\.deb is the one in SHA256SUMS'
FAKE_LOAD=

install_reset
FAKE_LOAD=1
install_run_status "a .deb named with --from on Ubuntu 24.04 is installed as given" 0 \
	"$inst/ubuntu" --from "$inst/from/baijiu_0.1.0_amd64.deb"
check "it notes the automatic choice is noble" said 'note: Ubuntu 24\.04\.1 LTS \(ubuntu 24\.04\) selects the noble \.deb automatically; baijiu_0\.1\.0_amd64\.deb is installed because --from named it'
check "and installs the named file" ran "apt-get install $inst/from/baijiu_0\.1\.0_amd64\.deb$"
FAKE_LOAD=

install_reset
FAKE_LOAD=1
install_run_status "a noble .deb named with --from is checked and installed as given" 0 \
	"$inst/ubuntu" --from "$inst/from/baijiu_0.1.0_amd64.noble.deb"
check "the version was read from the noble file name" said '^install:  baijiu 0\.1\.0$'
check "it prints no mismatch note for the noble .deb on Ubuntu 24.04" said_not '^bju: note:'
check "the noble file was checked" said 'baijiu_0\.1\.0_amd64\.noble\.deb is the one in SHA256SUMS'
check "and installs the named file" ran "apt-get install $inst/from/baijiu_0\.1\.0_amd64\.noble\.deb$"
FAKE_LOAD=

install_reset
FAKE_LOAD=1
install_run_status "a noble .deb named with --from on Debian 12 is installed as given" 0 \
	"$inst/deb" --from "$inst/from/baijiu_0.1.0_amd64.noble.deb"
check "it notes the automatic choice is bookworm" said 'note: Debian GNU/Linux 12 \(bookworm\) \(debian 12\) selects the bookworm \.deb automatically; baijiu_0\.1\.0_amd64\.noble\.deb is installed because --from named it'
check "the noble file was checked" said 'baijiu_0\.1\.0_amd64\.noble\.deb is the one in SHA256SUMS'
check "and installs the named file" ran "apt-get install $inst/from/baijiu_0\.1\.0_amd64\.noble\.deb$"
FAKE_LOAD=

install_reset
FAKE_LOAD=1
install_run_status "a bookworm .deb named with --from on Debian 12 is installed as given" 0 \
	"$inst/deb" --from "$inst/from/baijiu_0.1.0_amd64.deb"
check "it prints no mismatch note for the bookworm .deb on Debian 12" said_not '^bju: note:'
check "and installs the named file" ran "apt-get install $inst/from/baijiu_0\.1\.0_amd64\.deb$"
FAKE_LOAD=

install_reset
FAKE_LOAD=1
install_run_status "a bookworm .deb named with --from on Debian 11 is installed as given" 0 \
	"$inst/deb11" --from "$inst/from/baijiu_0.1.0_amd64.deb"
check "it notes neither Debian 12 nor Ubuntu 24.04 is this machine" said 'note: Debian GNU/Linux 11 .* \(debian 11\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\); baijiu_0\.1\.0_amd64\.deb is installed because --from named it'
check "and installs the named file" ran "apt-get install $inst/from/baijiu_0\.1\.0_amd64\.deb$"
FAKE_LOAD=

install_reset
FAKE_LOAD=1
install_run_status "a bookworm .deb named with --from on an unknown apt distribution is installed as given" 0 \
	"$inst/unknown" --from "$inst/from/baijiu_0.1.0_amd64.deb"
check "it notes the machine is neither Debian 12 nor Ubuntu 24.04" said 'note: Mystery Linux 1 \(mystery 1\) is not Debian 12 \(bookworm\) or Ubuntu 24\.04 \(noble\); baijiu_0\.1\.0_amd64\.deb is installed because --from named it'
check "and installs the named file" ran "apt-get install $inst/from/baijiu_0\.1\.0_amd64\.deb$"
FAKE_LOAD=

install_reset
install_run_status "a noble file with an explicit matching --version" 0 "$inst/ubuntu" \
	--check --version 0.1.0 --from "$inst/from/baijiu_0.1.0_amd64.noble.deb"
check "the file was checked" said 'baijiu_0\.1\.0_amd64\.noble\.deb is the one in SHA256SUMS'
check "and planned as the named file" said 'apt-get install .*baijiu_0\.1\.0_amd64\.noble\.deb'
check "nothing ran as root" ran_not '^sudo '

install_reset
install_run_status "a noble file and a version of another release" 1 "$inst/ubuntu" \
	--version 0.2.0 --from "$inst/from/baijiu_0.1.0_amd64.noble.deb"
check "it says which version the file is" said 'is version 0\.1\.0, but --version says 0\.2\.0'

install_reset
install_run_status "a .deb on Arch" 2 "$inst/arch" \
	--from "$inst/from/baijiu_0.1.0_amd64.deb"
check "it says why" said 'is a Debian package, and this machine installs packages with pacman'

install_run_status "the source tarball is not an install" 2 "$inst/arch" \
	--from "$inst/from/baijiu-0.1.0.tar.gz"
check "it points at bju update" said 'bju update builds a source tree'

install_run_status "a file that is not there" 2 "$inst/arch" --from "$inst/from/nope.deb"
check "it says so" said 'there is no .*nope\.deb'

# ---- the portable bundle -------------------------------------------

rm -rf "$inst/data" "$inst/home"
mkdir -p "$inst/home"
install_reset
install_run_status "the portable bundle, for one user" 0 "$inst/none" --version 0.1.0
check "the bundle was unpacked" test -d "$inst/cache/lsw/install/v0.1.0/baijiu-0.1.0"
check "its installer ran" said 'is installed for this user'
check "and no module came with it" said 'the portable bundle has no kernel module'
check "current points at the version" sh -c '[ "$(readlink "$1")" = 0.1.0 ]' sh \
	"$inst/data/baijiu/current"
check "and the command is there" test -L "$inst/home/.local/bin/baijiu"

install_reset
install_run_status "the same bundle already installed" 4 "$inst/none" --check --version 0.1.0
check "it says so, for this user" said 'already installed for this user'
check "and does not claim a module" said_not 'lsw\.ko is loaded'

rm -rf "$inst/data" "$inst/home"
mkdir -p "$inst/home"
install_reset
install_run_status "a bundle that is a local file" 0 "$inst/none" \
	--from "$inst/from/baijiu-0.1.0-x86_64.tar.zst"
check "it was checked against what is beside it" said 'baijiu-0\.1\.0-x86_64\.tar\.zst is the one in SHA256SUMS'
check "no download was needed" ran_not '^curl '
check "and its installer ran" said 'is installed for this user'

# the command that needs root is shown, and not run, when sudo is not there
if [ "$(id -u)" = 0 ]; then
	echo "SKIP install without sudo: running as root"
else
	install_reset
	install_run_status "without sudo" 3 "$inst/nosudo" \
		--from "$inst/from/baijiu-0.1.0-1-x86_64.pkg.tar.zst"
	check "it prints the command that needs root" said 'needs root, and sudo is not installed'
	check "and does not run it" ran_not 'pacman -U '
fi

# ---- updating and rollback ------------------------------------------

upd=$tmp/update
upd_root=$upd/lsw
upd_out=$upd/out
upd_log=$upd/log
upd_envlog=$upd/envlog

update_reset() {
	rm -rf "$upd"
	mkdir -p "$upd_root" "$upd/home" "$upd/config" "$upd/run" "$upd/data"
	: > "$upd_log"
	: > "$upd_envlog"
}

update_tree() {	# version kind wineboot-kind
	local dir=$upd_root/$1 kind=${2:-good} boot=${3:-good}

	mkdir -p "$dir/bin" "$dir/share/lsw"
	printf '%s\n' "$1" > "$dir/VERSION"
	cat > "$dir/bin/wineboot" <<EOF
#!/bin/sh
echo "wineboot \$* in \$WINEPREFIX" >> "$upd_log"
case $boot in
fail) echo "wineboot failed" >&2; exit 1 ;;
warn) echo "wine: warning: failed to update prefix" >&2; exit 0 ;;
hang) echo \$\$ > "\$WINEPREFIX/boot-hang.pid"; exec sleep 1000 ;;
term) kill -TERM \$\$ ;;
sabotage) rm -f "\$LSW_TEST_CURRENT"; mkdir -p "\$LSW_TEST_CURRENT"; exit 1 ;;
esac
exit 0
EOF
	printf '#!/bin/sh\nexit 0\n' > "$dir/bin/lsw"
	if [ "$kind" = missing-wine ]; then
		chmod 755 "$dir/bin/lsw" "$dir/bin/wineboot"
		return
	fi
	cat > "$dir/bin/wine" <<EOF
#!/bin/sh
kind=$kind
echo "wine $1 \$*" >> "$upd_log"
echo "WINEPREFIX=\$WINEPREFIX WINELOADER=\$WINELOADER WINESERVER=\$WINESERVER" >> "$upd_envlog"
echo "current=\$(readlink $upd_root/current 2>/dev/null)" >> "$upd_envlog"
if [ -n "\$WINEPREFIX" ]; then
	mkdir -p "\$WINEPREFIX" 2>/dev/null && : > "\$WINEPREFIX/.smoke-touched"
fi
if [ "\$1" = --version ]; then
	case "\$kind" in
	good) echo "wine-11.0" ;;
	bad-output) echo "not-wine" ;;
	extra-output) printf 'wine-11.0\nextra\n' ;;
	fail) echo "wine failed" >&2; exit 1 ;;
	hang) echo \$\$ > "$upd/hang.pid"; exec sleep 1000 ;;
	esac
fi
exit 0
EOF
	chmod 755 "$dir/bin/lsw" "$dir/bin/wineboot" "$dir/bin/wine"
}

update_run() {	# lsw_root args...
	local lsw_root=$1

	shift
	timeout 15 env LSW_ROOT="$lsw_root/current" HOME="$upd/home" \
		XDG_DATA_HOME="$upd/data" XDG_CONFIG_HOME="$upd/config" \
		XDG_RUNTIME_DIR="$upd/run" LSW_TEST_LOG="$upd_log" \
		LSW_TEST_CURRENT="$lsw_root/current" \
		LSW_DEVICE="$upd/dev/lsw" LSW_TOOL_TIMEOUT="${UPDATE_TOOL_TIMEOUT:-10}" \
		PATH="/usr/local/bin:/usr/bin:/bin" \
		"$lsw" update "$@"
}

update_status() {	# name status pattern command...
	local name=$1 want=$2 pattern=$3 out got

	shift 3
	out=$("$@" 2>&1)
	got=$?
	printf '%s\n' "$out" > "$upd_out"
	if [ "$got" = "$want" ] && grep -qE -- "$pattern" "$upd_out"; then
		echo "PASS $name"
	else
		echo "FAIL $name (status $got, wanted $want)"
		printf '%s\n' "$out" | tail -n 20 | sed 's/^/     /'
		status=1
	fi
}

update_fake_source() {	# version
	local dir=$upd/src

	rm -rf "$dir"
	mkdir -p "$dir/scripts"
	printf '%s\n' "$1" > "$dir/VERSION"
	: > "$dir/scripts/versions.sh"
	printf 'all:\n\t@true\n' > "$dir/Makefile"
	cat > "$dir/scripts/install-user.sh" <<'EOF'
#!/bin/sh
set -e
version=$(cat "$(dirname "$0")/../VERSION")
root=$LSW_ROOT/$version
mkdir -p "$root/bin"
case ${FAKE_SMOKE:-good} in
extra) printf '#!/bin/sh\necho wine-11.0\necho extra\n' > "$root/bin/wine" ;;
fail) printf '#!/bin/sh\nexit 1\n' > "$root/bin/wine" ;;
*) printf '#!/bin/sh\necho wine-11.0\n' > "$root/bin/wine" ;;
esac
cat > "$root/bin/wineboot" <<BOOT
#!/bin/sh
echo "wineboot \$* in \$WINEPREFIX" >> "\${LSW_TEST_LOG:-/dev/null}"
case \${FAKE_WINEBOOT:-good} in
fail) echo "wineboot failed" >&2; exit 1 ;;
warn) echo "wine: warning: failed to update prefix" >&2; exit 0 ;;
hang) echo \$\$ > "\$WINEPREFIX/boot-hang.pid"; exec sleep 1000 ;;
term) kill -TERM \$\$ ;;
sabotage) rm -f "\$LSW_TEST_CURRENT"; mkdir -p "\$LSW_TEST_CURRENT"; exit 1 ;;
esac
exit 0
BOOT
printf '#!/bin/sh\nexit 0\n' > "$root/bin/lsw"
chmod 755 "$root/bin/wine" "$root/bin/wineboot" "$root/bin/lsw"
EOF
	printf '#!/bin/sh\nexit 0\n' > "$dir/scripts/install-module.sh"
	chmod 755 "$dir/scripts/install-user.sh" "$dir/scripts/install-module.sh"
}

build_update_run() {
	local bin=${UPDATE_BIN:-$lsw}

	timeout 15 env FAKE_SMOKE="${FAKE_SMOKE:-good}" \
		FAKE_WINEBOOT="${FAKE_WINEBOOT:-good}" \
		LSW_PREFIX="${UPDATE_PREFIX:-}" \
		WINEPREFIX="${UPDATE_WINEPREFIX:-}" \
		LSW_TEST_UNPRIVILEGED_UPDATE="${UPDATE_UNPRIVILEGED-1}" \
		LSW_SOURCE="$upd/src" LSW_ROOT="$upd_root/current" \
		HOME="$upd/home" XDG_DATA_HOME="${UPDATE_XDG_DATA_HOME-$upd/data}" \
		XDG_CONFIG_HOME="$upd/config" XDG_RUNTIME_DIR="$upd/run" \
		LSW_TEST_LOG="$upd_log" LSW_TEST_CURRENT="$upd_root/current" \
		LSW_DEVICE="$upd/dev/lsw" \
		LSW_TOOL_TIMEOUT="${UPDATE_TOOL_TIMEOUT:-10}" \
		PATH="/usr/local/bin:/usr/bin:/bin" \
		"$bin" update "$@"
}

build_update_from() {	# dir args...
	local dir=$1

	shift
	(cd "$dir" && build_update_run "$@")
}

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
update_tree 1.1.0 good
ln -s 1.0.0 "$upd_root/current"
check "switching to an installed version" update_run "$upd_root" --version 1.1.0
check "the switch refreshed the prefixes" grep -qF \
	"wineboot -u in $upd/data/lsw/prefixes/work" "$upd_log"
check "current moved" test "$(readlink "$upd_root/current")" = 1.1.0
check "the new version was smoked before the switch" grep -q '^current=1\.0\.0$' "$upd_envlog"
check "the smoke test ran the new wine" grep -q '^wine 1\.1\.0 --version$' "$upd_log"
check "the old version stays after a switch" test -d "$upd_root/1.0.0"
check "the smoke test used the new tree" grep -qE \
	"^WINEPREFIX=$upd_root/\.smoke-[^ ]* WINELOADER=$upd_root/1\.1\.0/bin/wine WINESERVER=$upd_root/1\.1\.0/bin/wineserver$" \
	"$upd_envlog"
check "the smoke test cleaned its scratch prefix" sh -c \
	'! find "$1" -maxdepth 1 -name ".smoke-*" | grep .' sh "$upd_root"

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
update_tree 1.1.0 fail
ln -s 1.0.0 "$upd_root/current"
update_status "a version whose wine --version fails is not activated" 3 \
	'1\.1\.0 failed its smoke test: .*exited with status 1; 1\.0\.0 is still the one in use' \
	update_run "$upd_root" --version 1.1.0
check "current still points at the old version" test "$(readlink "$upd_root/current")" = 1.0.0
check "the old version tree is kept" test -f "$upd_root/1.0.0/bin/wine"
check "the failed target tree is left alone" test -f "$upd_root/1.1.0/bin/wine"
check "the failed smoke did not refresh prefixes" sh -c \
	'! grep -q "^wineboot " "$1"' sh "$upd_log"
check "the failed smoke wrote nothing in the prefix" test ! -e "$upd/data/lsw/prefixes/work/.smoke-touched"
check "the failed smoke used a scratch prefix" grep -q \
	"WINEPREFIX=$upd_root/\.smoke-" "$upd_envlog"
check "the failed smoke cleaned its scratch prefix" sh -c \
	'! find "$1" -maxdepth 1 -name ".smoke-*" | grep .' sh "$upd_root"

update_reset
update_tree 1.0.0 good
update_tree 1.1.0 hang
ln -s 1.0.0 "$upd_root/current"
UPDATE_TOOL_TIMEOUT=1 update_status "a hanging wine --version times out and is not activated" 3 \
	'1\.1\.0 failed its smoke test: .*did not answer within 1 s; 1\.0\.0 is still the one in use' \
	update_run "$upd_root" --version 1.1.0
check "current still points at the old version after a hang" test "$(readlink "$upd_root/current")" = 1.0.0
check "the old version tree is kept after a hang" test -f "$upd_root/1.0.0/bin/wine"
check "the target tree is kept after a hang" test -f "$upd_root/1.1.0/bin/wine"
check "the hanging wine was killed" sh -c \
	'test -s "$1" && ! kill -0 "$(cat "$1")" 2>/dev/null' sh "$upd/hang.pid"

update_reset
update_tree 1.0.0 good
update_tree 1.1.0 bad-output
ln -s 1.0.0 "$upd_root/current"
update_status "a version whose wine prints something else is not activated" 3 \
	"1\\.1\\.0 failed its smoke test: .*printed 'not-wine' instead of wine-<version>; 1\\.0\\.0 is still the one in use" \
	update_run "$upd_root" --version 1.1.0
check "current still points at the old version after bad output" test "$(readlink "$upd_root/current")" = 1.0.0
check "the old version tree is kept after bad output" test -f "$upd_root/1.0.0/bin/wine"

update_reset
update_tree 1.0.0 good
update_tree 1.1.0 missing-wine
ln -s 1.0.0 "$upd_root/current"
update_status "a version without bin/wine is not activated" 3 \
	'1\.1\.0 failed its smoke test: .*bin/wine is missing or not executable; 1\.0\.0 is still the one in use' \
	update_run "$upd_root" --version 1.1.0
check "current still points at the old version without bin/wine" test "$(readlink "$upd_root/current")" = 1.0.0
check "the old version tree is kept without bin/wine" test -f "$upd_root/1.0.0/bin/wine"
check "the target tree is kept without bin/wine" test -f "$upd_root/1.1.0/bin/lsw"

update_reset
update_tree 1.0.0 good
update_tree 1.1.0 extra-output
ln -s 1.0.0 "$upd_root/current"
update_status "extra smoke output names the extra line" 3 \
	"1\\.1\\.0 failed its smoke test: .*printed 'wine-11\\.0' and also 'extra' instead of wine-<version>; 1\\.0\\.0 is still the one in use" \
	update_run "$upd_root" --version 1.1.0
check "current is unchanged after extra smoke output" test "$(readlink "$upd_root/current")" = 1.0.0

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
update_tree 1.1.0 good fail
ln -s 1.0.0 "$upd_root/current"
update_status "a failed wineboot rolls a switch back" 3 \
	'the prefix refresh failed; 1\.0\.0 is still the one in use' \
	update_run "$upd_root" --version 1.1.0
check "the failed wineboot in a switch is named" grep -qE \
	'wineboot -u failed in .*prefixes/work \(status 1\)' "$upd_out"
check "the switch kept the old current after wineboot failure" test \
	"$(readlink "$upd_root/current")" = 1.0.0
check "both installed trees stay after wineboot failure" test \
	-f "$upd_root/1.1.0/bin/wine"
check "wineboot ran in the prefix before rolling back" grep -qF \
	"wineboot -u in $upd/data/lsw/prefixes/work" "$upd_log"

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
update_tree 1.1.0 good warn
ln -s 1.0.0 "$upd_root/current"
check "a wineboot warning does not roll a switch back" \
	update_run "$upd_root" --version 1.1.0
check "current moved despite a wineboot warning" test \
	"$(readlink "$upd_root/current")" = 1.1.0
check "the warning still ran wineboot in the prefix" grep -qF \
	"wineboot -u in $upd/data/lsw/prefixes/work" "$upd_log"

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
update_fake_source 2.0.0
update_status "a source update succeeds" 0 '2\.0\.0 is in use now' build_update_run
check "the source update moved current" test "$(readlink "$upd_root/current")" = 2.0.0
check "the source update installed the new tree" test -x "$upd_root/2.0.0/bin/wine"
check "the source update refreshed the prefix" grep -qF \
	"wineboot -u in $upd/data/lsw/prefixes/work" "$upd_log"
check "the source update removed the unused old tree" test ! -e "$upd_root/1.0.0"
check "no staging is left after a source update" sh -c \
	'! find "$1" -maxdepth 1 -name ".staging-*" | grep .' sh "$upd_root"
check "no previous tree is left after a source update" sh -c \
	'! find "$1" -maxdepth 1 -name ".previous-*" | grep .' sh "$upd_root"

update_fake_source 2.0.1
FAKE_WINEBOOT=warn update_status "a wineboot warning does not roll a source update back" 0 \
	'2\.0\.1 is in use now' build_update_run
check "the warned source update moved current" test "$(readlink "$upd_root/current")" = 2.0.1
check "the warned source update removed the old tree" test ! -e "$upd_root/2.0.0"

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
update_fake_source 2.0.0
FAKE_WINEBOOT=fail update_status "a failed wineboot rolls a source update back" 3 \
	'the prefix refresh failed; 1\.0\.0 is still the one in use' build_update_run
check "the failed source-update wineboot is named" grep -qE \
	'wineboot -u failed in .*prefixes/work \(status 1\)' "$upd_out"
check "current is back after a source-update wineboot failure" test \
	"$(readlink "$upd_root/current")" = 1.0.0
check "the old tree is kept after a failed source update" test \
	-f "$upd_root/1.0.0/bin/wine"
check "the new tree is removed after a failed source update" test ! -e "$upd_root/2.0.0"
check "no staging is left after a failed source update" sh -c \
	'! find "$1" -maxdepth 1 -name ".staging-*" | grep .' sh "$upd_root"
check "no previous tree is left after a failed source update" sh -c \
	'! find "$1" -maxdepth 1 -name ".previous-*" | grep .' sh "$upd_root"

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
echo old > "$upd_root/1.0.0/marker"
ln -s 1.0.0 "$upd_root/current"
update_fake_source 1.0.0
FAKE_WINEBOOT=fail update_status "a failed wineboot restores a replaced tree" 3 \
	'the prefix refresh failed; 1\.0\.0 is still the one in use' build_update_run
check "the replaced tree kept its previous contents" grep -qx old \
	"$upd_root/1.0.0/marker"
check "no previous tree is left after a rollback" sh -c \
	'! find "$1" -maxdepth 1 -name ".previous-*" | grep .' sh "$upd_root"

update_reset
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
update_fake_source 2.0.0
FAKE_SMOKE=extra update_status "extra smoke output from a source build names the line" 3 \
	"2\\.0\\.0 failed its smoke test: .*printed 'wine-11\\.0' and also 'extra' instead of wine-<version>; 1\\.0\\.0 is still the one in use" \
	build_update_run
check "the failed source smoke left current alone" test \
	"$(readlink "$upd_root/current")" = 1.0.0
check "the failed source smoke installed nothing" test ! -e "$upd_root/2.0.0"

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c" \
	"$upd/data/lsw/prefixes/work/dosdevices"
update_tree 1.0.0 good
ln -s "../../../../../lsw/1.0.0" \
	"$upd/data/lsw/prefixes/work/dosdevices/d:"
ln -s 1.0.0 "$upd_root/current"
update_fake_source 2.0.0
update_status "a version linked by a relative dosdevices symlink is kept" 0 \
	'1\.0\.0 stays: something still uses it' build_update_run
check "current moved with a linked old version" test \
	"$(readlink "$upd_root/current")" = 2.0.0
check "the old tree is kept while a dosdevices link names it" test \
	-d "$upd_root/1.0.0"

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c" \
	"$upd/data/lsw/prefixes/work/dosdevices" "$upd_root/1.0.0-other"
update_tree 1.0.0 good
ln -s "$upd_root/1.0.0-other" \
	"$upd/data/lsw/prefixes/work/dosdevices/d:"
ln -s 1.0.0 "$upd_root/current"
update_fake_source 2.0.0
update_status "a link into a similarly named tree does not keep the old version" 0 \
	'1\.0\.0 is gone' build_update_run
check "the old tree is removed despite a similar name" test \
	! -e "$upd_root/1.0.0"
check "the other tree remains" test -d "$upd_root/1.0.0-other"

update_reset
ext=$upd/external-prefix
mkdir -p "$ext/drive_c" "$ext/dosdevices"
update_tree 1.0.0 good
ln -s "$upd_root/1.0.0" "$ext/dosdevices/d:"
ln -s 1.0.0 "$upd_root/current"
update_fake_source 2.0.0
UPDATE_PREFIX=$ext update_status "a version linked by LSW_PREFIX is kept" 0 \
	'1\.0\.0 stays: something still uses it' build_update_run
check "the LSW_PREFIX-linked old tree is kept" test -d "$upd_root/1.0.0"

update_reset
mkdir -p "$upd/data/lsw/prefix/drive_c" "$upd/data/lsw/prefix/dosdevices"
update_tree 1.0.0 good
ln -s "$upd_root/1.0.0" "$upd/data/lsw/prefix/dosdevices/d:"
ln -s 1.0.0 "$upd_root/current"
update_fake_source 2.0.0
update_status "a version linked by a legacy prefix is kept" 0 \
	'1\.0\.0 stays: something still uses it' build_update_run
check "the legacy-prefix-linked old tree is kept" test -d "$upd_root/1.0.0"

update_reset
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
cp /bin/sleep "$upd_root/1.0.0/holder"
bash -c 'exec -a holder "$1" 120' sh "$upd_root/1.0.0/holder" &
hold_pid=$!
pids+=("$hold_pid")
for i in 1 2 3 4 5 6 7 8 9 10; do
	[ -e "/proc/$hold_pid/exe" ] && break
	sleep 0.1
done
update_fake_source 2.0.0
update_status "a version a process runs from is kept" 0 \
	'1\.0\.0 stays: something still uses it' build_update_run
check "the old tree of a running process is kept" test -d "$upd_root/1.0.0"
kill "$hold_pid" 2>/dev/null
wait "$hold_pid" 2>/dev/null

update_reset
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
python3 -c 'import time; time.sleep(120)' "$upd_root/1.0.0/held" &
hold_pid=$!
pids+=("$hold_pid")
for i in 1 2 3 4 5 6 7 8 9 10; do
	[ -e "/proc/$hold_pid/exe" ] && break
	sleep 0.1
done
update_fake_source 2.0.0
update_status "a version a process names in its arguments is kept" 0 \
	'1\.0\.0 stays: something still uses it' build_update_run
check "the old tree named by a process is kept" test -d "$upd_root/1.0.0"
kill "$hold_pid" 2>/dev/null
wait "$hold_pid" 2>/dev/null

update_reset
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
python3 -c 'import time; time.sleep(120)' "[\"$upd_root/1.0.0\"]" &
hold_pid=$!
pids+=("$hold_pid")
for i in 1 2 3 4 5 6 7 8 9 10; do
	[ -e "/proc/$hold_pid/exe" ] && break
	sleep 0.1
done
update_fake_source 2.0.0
update_status "a version in a bracketed quoted argument is kept" 0 \
	'1\.0\.0 stays: something still uses it' build_update_run
check "the old tree in a quoted bracketed argument is kept" test -d "$upd_root/1.0.0"
kill "$hold_pid" 2>/dev/null
wait "$hold_pid" 2>/dev/null

update_reset
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
python3 -c 'import time; time.sleep(120)' "--dirs=/a,$upd_root/1.0.0" &
hold_pid=$!
pids+=("$hold_pid")
for i in 1 2 3 4 5 6 7 8 9 10; do
	[ -e "/proc/$hold_pid/exe" ] && break
	sleep 0.1
done
update_fake_source 2.0.0
update_status "a version after a comma-separated argument is kept" 0 \
	'1\.0\.0 stays: something still uses it' build_update_run
check "the old tree after a comma-separated argument is kept" test -d "$upd_root/1.0.0"
kill "$hold_pid" 2>/dev/null
wait "$hold_pid" 2>/dev/null

update_reset
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
python3 -c 'import time; time.sleep(120)' "--dirs=/a;$upd_root/1.0.0" &
hold_pid=$!
pids+=("$hold_pid")
for i in 1 2 3 4 5 6 7 8 9 10; do
	[ -e "/proc/$hold_pid/exe" ] && break
	sleep 0.1
done
update_fake_source 2.0.0
update_status "a version after a semicolon-separated argument is kept" 0 \
	'1\.0\.0 stays: something still uses it' build_update_run
check "the old tree after a semicolon-separated argument is kept" test -d "$upd_root/1.0.0"
kill "$hold_pid" 2>/dev/null
wait "$hold_pid" 2>/dev/null

update_reset
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
ext=$upd/winprefix
mkdir -p "$ext/drive_c" "$ext/dosdevices"
ln -s "$upd_root/1.0.0" "$ext/dosdevices/d:"
update_fake_source 2.0.0
UPDATE_WINEPREFIX=$ext update_status "a version linked by WINEPREFIX is kept" 0 \
	'1\.0\.0 stays: something still uses it' build_update_run
check "the WINEPREFIX-linked old tree is kept" test -d "$upd_root/1.0.0"

update_reset
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
ext=$upd/relprefix
mkdir -p "$ext/drive_c" "$ext/dosdevices"
ln -s "$upd_root/1.0.0" "$ext/dosdevices/d:"
update_fake_source 2.0.0
UPDATE_PREFIX=relprefix update_status "a relative LSW_PREFIX keeps the linked version" 0 \
	'1\.0\.0 stays: something still uses it' build_update_from "$upd"
check "the relative-LSW_PREFIX-linked old tree is kept" test -d "$upd_root/1.0.0"

update_reset
fallback=$upd/home/.local/share/lsw/prefixes/work
mkdir -p "$fallback/drive_c" "$fallback/dosdevices"
update_tree 1.0.0 good
ln -s "$upd_root/1.0.0" "$fallback/dosdevices/d:"
ln -s 1.0.0 "$upd_root/current"
update_fake_source 2.0.0
UPDATE_XDG_DATA_HOME= update_status "an empty XDG_DATA_HOME falls back to HOME and keeps the version" 0 \
	'1\.0\.0 stays: something still uses it' build_update_run
check "the fallback-home-linked old tree is kept" test -d "$upd_root/1.0.0"
check "wineboot ran in the fallback prefix" grep -qF \
	"wineboot -u in $fallback" "$upd_log"

update_reset
upd_root="$upd/root with spaces"
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
printf 'x' > "$upd_root/1.0.0/mapped file"
LSW_TEST_MAP="$upd_root/1.0.0/mapped file" python3 -c \
	'import mmap, os, time; f=open(os.environ["LSW_TEST_MAP"], "rb"); m=mmap.mmap(f.fileno(), 1, access=mmap.ACCESS_READ); time.sleep(120)' &
hold_pid=$!
pids+=("$hold_pid")
for i in 1 2 3 4 5 6 7 8 9 10; do
	[ -s "/proc/$hold_pid/maps" ] && grep -q 'mapped' "/proc/$hold_pid/maps" && break
	sleep 0.1
done
# newer kernels print the spaces, older ones escape them as \040; either way
check "the held process maps the file in the spaced root" grep -qF \
	'1.0.0/mapped' "/proc/$hold_pid/maps"
update_fake_source 2.0.0
update_status "a version with spaces mapped by a process is kept" 0 \
	'1\.0\.0 stays: something still uses it' build_update_run
check "the spaced old tree mapped by a process is kept" test -d "$upd_root/1.0.0"
kill "$hold_pid" 2>/dev/null
wait "$hold_pid" 2>/dev/null

update_reset
upd_root="$upd/root with"$'\n'"newline"
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
printf 'x' > "$upd_root/1.0.0/mapped file"
LSW_TEST_MAP="$upd_root/1.0.0/mapped file" python3 -c \
	'import mmap, os, time; f=open(os.environ["LSW_TEST_MAP"], "rb"); m=mmap.mmap(f.fileno(), 1, access=mmap.ACCESS_READ); time.sleep(120)' &
hold_pid=$!
pids+=("$hold_pid")
for i in 1 2 3 4 5 6 7 8 9 10; do
	[ -s "/proc/$hold_pid/maps" ] && grep -qF '\012' "/proc/$hold_pid/maps" && break
	sleep 0.1
done
check "the maps entry escapes the newline in the root" grep -qF '\012' "/proc/$hold_pid/maps"
update_fake_source 2.0.0
update_status "a version with a newline in its root mapped by a process is kept" 0 \
	'1\.0\.0 stays: something still uses it' build_update_run
check "the newline-rooted old tree mapped by a process is kept" test -d "$upd_root/1.0.0"
kill "$hold_pid" 2>/dev/null
wait "$hold_pid" 2>/dev/null
upd_root=$upd/lsw

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
update_fake_source 2.0.0
FAKE_WINEBOOT=hang UPDATE_TOOL_TIMEOUT=1 update_status \
	"a hanging wineboot times out and rolls a source update back" 3 \
	'the prefix refresh failed; 1\.0\.0 is still the one in use' build_update_run
check "the hanging wineboot timeout is named" grep -qE \
	'wineboot -u in .*prefixes/work did not finish within 1 s' "$upd_out"
check "current is back after a hanging wineboot" test \
	"$(readlink "$upd_root/current")" = 1.0.0
check "the new tree is removed after a hanging wineboot" test ! -e "$upd_root/2.0.0"
check "the hanging wineboot was killed with its group" sh -c \
	'test -s "$1" && ! kill -0 "$(cat "$1")" 2>/dev/null' sh \
	"$upd/data/lsw/prefixes/work/boot-hang.pid"

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
update_fake_source 2.0.0
FAKE_WINEBOOT=term update_status \
	"a SIGTERM-killed wineboot rolls a source update back" 3 \
	'the prefix refresh failed; 1\.0\.0 is still the one in use' build_update_run
check "the killed wineboot is named with its signal" grep -qE \
	'wineboot -u in .*prefixes/work was killed by signal 15' "$upd_out"
check "current is back after a killed wineboot" test \
	"$(readlink "$upd_root/current")" = 1.0.0
check "the new tree is removed after a killed wineboot" test ! -e "$upd_root/2.0.0"

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
update_tree 1.1.0 good sabotage
ln -s 1.0.0 "$upd_root/current"
update_status "a failed rollback after a switch is reported and exits nonzero" 3 \
	'the prefix refresh failed; rollback failed' update_run "$upd_root" --version 1.1.0
check "a failed switch rollback does not claim the old version is in use" sh -c \
	'! grep -q "1\.0\.0 is still the one in use" "$1"' sh "$upd_out"

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
update_fake_source 2.0.0
FAKE_WINEBOOT=sabotage update_status \
	"a failed rollback after a source update is reported and exits nonzero" 3 \
	'the prefix refresh failed; rollback failed' build_update_run
check "a failed source-update rollback does not claim the old version is in use" sh -c \
	'! grep -q "1\.0\.0 is still the one in use" "$1"' sh "$upd_out"
check "the old tree remains after a failed source-update rollback" test \
	-d "$upd_root/1.0.0"

update_reset
update_tree 1.0.0 good
update_tree 1.1.0 good
ln -s 1.0.0 "$upd_root/current"
if [ "$(id -u)" = 0 ]; then
	echo "SKIP read-only prefix switch: running as root"
else
	# the smoke test can make its scratch directory, then the target's wine
	# takes away write access before current is switched
	cat > "$upd_root/1.1.0/bin/wine" <<EOF
#!/bin/sh
chmod a-w "$upd_root"
echo wine-11.0
EOF
	chmod 755 "$upd_root/1.1.0/bin/wine"
	update_status \
		"a switch in a read-only prefix fails without claiming a rollback failed" 3 \
		'cannot point .*current at 1\.1\.0: Permission denied' \
		update_run "$upd_root" --version 1.1.0
	chmod u+w "$upd_root"
	check "the read-only switch left current at the old version" test \
		"$(readlink "$upd_root/current")" = 1.0.0
	check "the read-only switch did not claim a rollback failed" sh -c \
		'! grep -q "rolling back" "$1"' sh "$upd_out"
	check "the read-only switch did not claim the old version is in use" sh -c \
		'! grep -q "1\.0\.0 is still the one in use" "$1"' sh "$upd_out"
fi

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
ln -s 1.0.0 "$upd_root/current"
update_fake_source 2.0.0
if [ "$(id -u)" = 0 ]; then
	echo "SKIP source update root gate: running as root"
else
	UPDATE_UNPRIVILEGED=0 update_status \
		"a source update as a user without the test hook needs root" 3 \
		"updating $upd_root needs root" build_update_run
	check "the refused update built nothing" test ! -e "$upd_root/2.0.0"
	check "the refused update left current alone" test \
		"$(readlink "$upd_root/current")" = 1.0.0
	check "the refused update left no staging" sh -c \
		'! find "$1" -maxdepth 1 -name ".staging-*" | grep .' sh "$upd_root"
fi

update_reset
mkdir -p "$upd/data/lsw/prefixes/work/drive_c"
update_tree 1.0.0 good
cp "$lsw" "$upd_root/1.0.0/bin/bju"
ln -s 1.0.0 "$upd_root/current"
ln -s "$upd_root/current/bin/bju" "$upd/usr-bin-bju"
update_fake_source 2.0.0
UPDATE_BIN="$upd/usr-bin-bju" update_status \
	"an updater running from the old tree removes it" 0 \
	'2\.0\.0 is in use now' build_update_run
check "the updater moved current" test "$(readlink "$upd_root/current")" = 2.0.0
check "the old tree of the running updater is removed" test ! -e "$upd_root/1.0.0"
check "the old tree of the running updater is reported gone" grep -qF \
	"$upd_root/1.0.0 is gone" "$upd_out"

# ---- what was there before ------------------------------------------

# without the module, status says so and exits 1
check_status "status still works" 1 "$lsw" status
check_status "version of the launcher" 0 "$lsw" --version
check_status "usage" 2 "$lsw"

exit $status
