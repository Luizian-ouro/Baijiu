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
check "doctor has one line per check" test "$("$lsw" doctor | wc -l)" = 13
check "every line starts with ok, warn or fail" sh -c '"$1" doctor | awk "\$1 != \"ok\" && \$1 != \"warn\" && \$1 != \"fail\" { exit 1 }"' sh "$lsw"
check "doctor names every check" sh -c '
	"$1" doctor | sed "s/^[a-z]* *//; s/:.*//" | sort > "$2/got"
	printf "%s\n" kernel module signing ftrace dkms hw net vulkan fonts prefix session wineserver dmesg | sort > "$2/want"
	diff -u "$2/want" "$2/got"' sh "$lsw" "$tmp"
check "doctor finds what works" sh -c '"$1" doctor | grep -qx "ok   vulkan: Vulkan 1.3"' sh "$lsw"
check "and what does not" sh -c '"$1" doctor | grep -qF "fail module: no $2:"' sh "$lsw" "$LSW_DEVICE"
check_status "doctor --json" 2 "$lsw" doctor --json
check "the JSON has every check" test "$("$lsw" doctor --json | grep -o '"name"' | wc -l)" = 13
check "the JSON is one line" test "$("$lsw" doctor --json | wc -l)" = 1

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
	[ "$(printf "%s\n" "$out" | wc -l)" = 13 ] || exit 1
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
	[ "$(printf "%s\n" "$out" | wc -l)" = 13 ] || exit 1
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
# ---- the devices of another machine ---------------------------------

# vhci-hcd is not loaded and usbip is not run for real; a directory that looks
# like the controller and a fake usbip stand in, so that the arguments and the
# errors can be checked without root or a device.
mkdir -p "$tmp/vhci" "$tmp/empty"
: > "$tmp/vhci/attach"
: > "$tmp/vhci/detach"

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

# the checks before usbip runs, so that nothing can fail silently
check_status "usb without the tool" 3 env PATH="$tmp/empty" LSW_USB_VHCI="$tmp/vhci" "$lsw" usb attach goodhost 1-1
check "and it says what to install" sh -c 'PATH=$2 LSW_USB_VHCI=$3 "$1" usb list 2>&1 | grep -q "usbip is not installed"' sh "$lsw" "$tmp/empty" "$tmp/vhci"
check_status "without vhci-hcd" 3 env LSW_USB_VHCI="$tmp/nope" "$lsw" usb list
check "and it says to load the module" sh -c 'LSW_USB_VHCI=$2 "$1" usb attach goodhost 1-1 2>&1 | grep -q "sudo modprobe vhci-hcd"' sh "$lsw" "$tmp/nope"

# as root every file is writable, so this path can only be seen from a user
mkdir -p "$tmp/vhci-ro"
: > "$tmp/vhci-ro/attach"
chmod 0444 "$tmp/vhci-ro/attach"
if [ "$(id -u)" = 0 ]; then
	echo "SKIP usb attach without root: running as root"
else
	check_status "attach without root" 3 env LSW_USB_VHCI="$tmp/vhci-ro" "$lsw" usb attach goodhost 1-1
	check "and it names the command" sh -c 'LSW_USB_VHCI=$2 "$1" usb attach goodhost 1-1 2>&1 | grep -q "sudo bju usb attach goodhost 1-1"' sh "$lsw" "$tmp/vhci-ro"
fi

# and the usage names the other side
check_status "no usb subcommand" 1 "$lsw" usb
check_status "an unknown usb subcommand" 1 "$lsw" usb nope
check_status "attach without a busid" 1 "$lsw" usb attach goodhost
check_status "detach without a port" 1 "$lsw" usb detach
check "the usage explains the export side" sh -c '"$1" usb 2>&1 | grep -q "usbipd -D"' sh "$lsw"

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

# ---- what was there before ------------------------------------------

# without the module, status says so and exits 1
check_status "status still works" 1 "$lsw" status
check_status "version of the launcher" 0 "$lsw" --version
check_status "usage" 2 "$lsw"

exit $status
