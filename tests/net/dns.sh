#!/bin/bash
# The name servers that network drivers set: which mechanism bju-net picks,
# the arguments it gives it, and what it does when none of them can be used.
#
# Nothing here needs root: the tools are faked through LSW_NET_RESOLVECTL,
# LSW_NET_RESOLVCONF and LSW_NET_RESOLV_CONF, which a setcap bju-net ignores.
# The adapter comes from LSW_NET_IFACE instead of a tun file descriptor 3.
top=$(cd "$(dirname "$0")/../.." && pwd)
bin=${BIN:-$top/build/tools}
bju=$bin/bju
net=$bin/bju-net
status=0
tmp=$(mktemp -d)

cleanup()
{
	chmod -R u+rwX "$tmp" 2>/dev/null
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

check_line() {	# name line file
	local name=$1 line=$2 file=$3

	if grep -qxF -- "$line" "$file" 2>/dev/null; then
		echo "PASS $name"
	else
		echo "FAIL $name (no line '$line' in ${file##*/})"
		status=1
	fi
}

check_text() {	# name text file
	local name=$1 text=$2 file=$3

	if grep -qF -- "$text" "$file" 2>/dev/null; then
		echo "PASS $name"
	else
		echo "FAIL $name ('$text' is not in ${file##*/})"
		status=1
	fi
}

check_no_text() {	# name text file
	local name=$1 text=$2 file=$3

	if grep -qF -- "$text" "$file" 2>/dev/null; then
		echo "FAIL $name ('$text' is in ${file##*/})"
		status=1
	else
		echo "PASS $name"
	fi
}

check_count() {	# name count line file
	local name=$1 want=$2 line=$3 file=$4 got

	got=$(grep -cxF -- "$line" "$file" 2>/dev/null || true)
	if [ "$got" = "$want" ]; then
		echo "PASS $name"
	else
		echo "FAIL $name ($got lines '$line', wanted $want)"
		status=1
	fi
}

[ -x "$bju" ] && [ -x "$net" ] || { echo "run make tools" >&2; exit 2; }

export LSW_NET_STATE_DIR=$tmp/state
export LSW_NET_TEST_LOG=$tmp/log
export LSW_NET_RESOLV_CONF=$tmp/resolv.conf
mkdir -p "$tmp/state"

# The tools say what they were given, and can be told to fail.
cat > "$tmp/resolvectl" <<'EOF'
#!/bin/sh
{
	echo resolvectl
	for arg in "$@"; do printf '[%s]\n' "$arg"; done
} >> "$LSW_NET_TEST_LOG"
rc=$LSW_NET_TEST_LOG.resolvectl.rc
if [ "$1" = domain ]; then rc=$LSW_NET_TEST_LOG.domain.rc; fi
[ ! -f "$rc" ] || exit "$(cat "$rc")"
exit 0
EOF
cat > "$tmp/resolvconf" <<'EOF'
#!/bin/sh
{
	echo resolvconf
	for arg in "$@"; do printf '[%s]\n' "$arg"; done
	echo '--input--'
	cat
} >> "$LSW_NET_TEST_LOG"
rc=$LSW_NET_TEST_LOG.resolvconf.rc
[ ! -f "$rc" ] || exit "$(cat "$rc")"
exit 0
EOF
chmod 755 "$tmp/resolvectl" "$tmp/resolvconf"

reset() {
	rm -rf "$tmp/state" "$tmp/log" "$tmp/log.resolvectl.rc" "$tmp/log.resolvconf.rc" \
		"$tmp/log.domain.rc"
	mkdir -p "$tmp/state"
	printf '# the resolver of the system\nnameserver 9.9.9.9\noptions edns0\n' \
		> "$tmp/resolv.conf"
	export LSW_NET_IFACE=lsw0 LSW_NET_RESOLV_CONF=$tmp/resolv.conf
	export LSW_NET_RESOLVECTL=$tmp/resolvectl LSW_NET_RESOLVCONF=$tmp/resolvconf
}

resolvectl_ok() { export LSW_NET_RESOLVECTL=$tmp/resolvectl; rm -f "$tmp/log.resolvectl.rc"; }
resolvectl_fail() { export LSW_NET_RESOLVECTL=$tmp/resolvectl; echo 1 > "$tmp/log.resolvectl.rc"; }
resolvectl_gone() { export LSW_NET_RESOLVECTL=$tmp/no-resolvectl; }
resolvconf_ok() { export LSW_NET_RESOLVCONF=$tmp/resolvconf; rm -f "$tmp/log.resolvconf.rc"; }
resolvconf_fail() { export LSW_NET_RESOLVCONF=$tmp/resolvconf; echo 1 > "$tmp/log.resolvconf.rc"; }
resolvconf_gone() { export LSW_NET_RESOLVCONF=$tmp/no-resolvconf; }

# ---- the first mechanism: systemd-resolved ---------------------------

reset
resolvectl_ok
check_status "resolvectl takes IPv4 and IPv6" 0 "$net" dns 1.1.1.1 2001:0db8::1 \
	search corp.example '~.'
check_line "the servers are canonical" '[2001:db8::1]' "$tmp/log"
check_line "the interface" '[lsw0]' "$tmp/log"
check_line "the command" '[dns]' "$tmp/log"
check_line "the search list" '[corp.example]' "$tmp/log"
check_line "the routing domain" '[~.]' "$tmp/log"
check_line "the domain command" '[domain]' "$tmp/log"
check_no_text "resolvconf was not needed" 'resolvconf' "$tmp/log"
check_line "the record names the mechanism" 'mechanism=resolvectl' "$tmp/state/if-lsw0"
check_line "and says it was applied" 'applied=1' "$tmp/state/if-lsw0"
check_line "with both servers" 'servers=1.1.1.1 2001:db8::1' "$tmp/state/if-lsw0"

check "net status runs" "$bju" net status
"$bju" net status > "$tmp/status" 2>&1
check_text "status names systemd-resolved" 'resolver: systemd-resolved' "$tmp/status"
check_text "status lists the adapter" 'lsw0: 1.1.1.1 2001:db8::1' "$tmp/status"
check_text "and the mechanism it used" 'via systemd-resolved (resolvectl)' "$tmp/status"

: > "$tmp/log"
check_status "a second call is idempotent" 0 "$net" dns 1.1.1.1 2001:0db8::1 \
	search corp.example '~.'
check_count "the same command, not more" 1 '[dns]' "$tmp/log"
check_count "the record has one servers line" 1 'servers=1.1.1.1 2001:db8::1' \
	"$tmp/state/if-lsw0"

: > "$tmp/log"
check_status "removal takes them back" 0 "$net" dns
check_count "an empty list resets both" 2 '[]' "$tmp/log"
check_line "the dns reset" '[dns]' "$tmp/log"
check_line "the domain reset" '[domain]' "$tmp/log"
check "the record is gone" test ! -e "$tmp/state/if-lsw0"

# A search list that could not be applied does not undo the servers, and the
# note about it stays in the record.
reset
resolvectl_ok
echo 1 > "$tmp/log.domain.rc"
check_status "the servers apply even when the domains do not" 0 "$net" dns 1.1.1.1 \
	search corp.example
check_text "the record keeps the note" 'the search list is not' "$tmp/state/if-lsw0"
"$bju" net status > "$tmp/status" 2>&1
check_text "status still calls it applied" 'via systemd-resolved (resolvectl);' "$tmp/status"
check_text "and gives the note" 'the search list is not' "$tmp/status"

# ---- the second: openresolv ------------------------------------------

reset
resolvectl_fail
resolvconf_ok
check_status "resolvconf applies when resolved is down" 0 "$net" dns 10.0.0.53 \
	2001:db8::2 search a.example '~.'
check_line "resolvconf was given the adapter" '[-a]' "$tmp/log"
check_line "under its own name" '[lsw.lsw0]' "$tmp/log"
check_line "the IPv4 server" 'nameserver 10.0.0.53' "$tmp/log"
check_line "the IPv6 server" 'nameserver 2001:db8::2' "$tmp/log"
check_line "the search list" 'search a.example' "$tmp/log"
check_no_text "the routing domain is not a search domain" '~.' "$tmp/log"
check_line "the record names resolvconf" 'mechanism=resolvconf' "$tmp/state/if-lsw0"

export LSW_NET_IFACE=lsw1
check_status "a second adapter is separate" 0 "$net" dns 192.0.2.53
check_line "with its own key" '[lsw.lsw1]' "$tmp/log"
check_line "and its own server" 'nameserver 192.0.2.53' "$tmp/log"

"$bju" net status > "$tmp/status" 2>&1
check_text "status names openresolv" 'resolver in use: openresolv (resolvconf)' "$tmp/status"
check_text "and both adapters" 'lsw0: 10.0.0.53 2001:db8::2' "$tmp/status"
check_text "the second one" 'lsw1: 192.0.2.53' "$tmp/status"

export LSW_NET_IFACE=lsw0
: > "$tmp/log"
check_status "removing one adapter" 0 "$net" dns
check_line "asks resolvconf to delete it" '[-d]' "$tmp/log"
check_line "with its key" '[lsw.lsw0]' "$tmp/log"
check "only that record is gone" test ! -e "$tmp/state/if-lsw0"
check "the other stays" test -e "$tmp/state/if-lsw1"

export LSW_NET_IFACE=lsw1
check_status "removing the last one" 0 "$net" dns
check "no records are left" test ! -e "$tmp/state/if-lsw1"

# ---- the third: a marked block in /etc/resolv.conf -------------------

reset
resolvectl_fail
resolvconf_fail
cp "$tmp/resolv.conf" "$tmp/original"
check_status "the marked block is the last resort" 0 "$net" dns 1.1.1.1 2001:0db8::1 \
	search corp.example '~.'
check_line "the block begins" '# BEGIN lsw (managed by bju-net; do not edit)' \
	"$tmp/resolv.conf"
check_line "with the IPv4 server" 'nameserver 1.1.1.1' "$tmp/resolv.conf"
check_line "and the canonical IPv6 one" 'nameserver 2001:db8::1' "$tmp/resolv.conf"
check_line "and the search list" 'search corp.example' "$tmp/resolv.conf"
check_no_text "but no routing domain" '~.' "$tmp/resolv.conf"
check_line "the block ends" '# END lsw' "$tmp/resolv.conf"
check_line "the original comment is kept" '# the resolver of the system' "$tmp/resolv.conf"
check "the block comes first" sh -c 'head -n 1 "$1" | grep -qx "^# BEGIN lsw (managed by bju-net; do not edit)$"' \
	sh "$tmp/resolv.conf"
check "the original is backed up" cmp "$tmp/original" "$tmp/state/resolv.conf.orig"
check_line "the record names the block" 'mechanism=resolv.conf' "$tmp/state/if-lsw0"

"$bju" net status > "$tmp/status" 2>&1
check_text "status says a marked block is in use" 'resolver in use: /etc/resolv.conf (a marked block)' \
	"$tmp/status"
check_text "and shows the adapter" 'lsw0: 1.1.1.1 2001:db8::1' "$tmp/status"
check_no_text "status does not warn while an adapter owns the block" \
	'marked block that no adapter owns' "$tmp/status"

export LSW_NET_IFACE=lsw1
check_status "a second adapter joins the block" 0 "$net" dns 192.0.2.53
check_line "its server is there" 'nameserver 192.0.2.53' "$tmp/resolv.conf"
check_count "the original appears once" 1 '# the resolver of the system' "$tmp/resolv.conf"
check_count "the block appears once" 1 '# BEGIN lsw (managed by bju-net; do not edit)' \
	"$tmp/resolv.conf"

export LSW_NET_IFACE=lsw0
: > "$tmp/log"
check_status "the same set again does not duplicate" 0 "$net" dns 1.1.1.1 2001:0db8::1 \
	search corp.example '~.'
check_count "one block" 1 '# BEGIN lsw (managed by bju-net; do not edit)' "$tmp/resolv.conf"
check_count "one IPv4 server" 1 'nameserver 1.1.1.1' "$tmp/resolv.conf"
check_count "the original is still once" 1 'options edns0' "$tmp/resolv.conf"

check_status "removing the first adapter" 0 "$net" dns
check_no_text "drops its server" 'nameserver 1.1.1.1' "$tmp/resolv.conf"
check_line "the other stays" 'nameserver 192.0.2.53' "$tmp/resolv.conf"

export LSW_NET_IFACE=lsw1
check_status "removing the last adapter" 0 "$net" dns
check "the original is restored exactly" cmp "$tmp/original" "$tmp/resolv.conf"
check "the backup is gone" test ! -e "$tmp/state/resolv.conf.orig"

# ---- a block that outlives its records -------------------------------
#
# The records are under /run and go away with a reboot; the block is in
# /etc/resolv.conf and does not.  A change that does not use the block must
# still take it back, or the servers of a VPN that is no longer there stay
# in front of the ones that were just applied, and status claims the wrong
# mechanism.

reset
cp "$tmp/resolv.conf" "$tmp/original"
resolvectl_gone
resolvconf_gone
check_status "a block is applied" 0 "$net" dns 10.1.1.1
check_line "and is in the file" 'nameserver 10.1.1.1' "$tmp/resolv.conf"
rm -rf "$tmp/state"		# as a reboot takes the volatile records
mkdir -p "$tmp/state"
resolvectl_ok
resolvconf_gone
check_status "then resolvectl applies the servers of the same adapter" 0 "$net" dns 10.2.2.2
check_no_text "the block of the earlier run is gone" 'nameserver 10.1.1.1' "$tmp/resolv.conf"
check "the file is the original again" cmp "$tmp/original" "$tmp/resolv.conf"
"$bju" net status > "$tmp/status" 2>&1
check_text "status shows the mechanism that is applied now" \
	'lsw0: 10.2.2.2 via systemd-resolved (resolvectl)' "$tmp/status"
check_no_text "and no warning about a block" 'marked block that no adapter owns' "$tmp/status"

# A block with no record at all (the state directory was wiped after the
# block was written) is the same hazard, without a previous record.
reset
resolvectl_ok
resolvconf_gone
printf '# BEGIN lsw (managed by bju-net; do not edit)\nnameserver 10.1.1.1\n# END lsw\n' \
	>> "$tmp/resolv.conf"
"$bju" net status > "$tmp/status" 2>&1
check_text "status warns about a block that no adapter owns" \
	'marked block that no adapter owns' "$tmp/status"
check_text "and names the file it is in" "$tmp/resolv.conf" "$tmp/status"
check_status "an apply through resolvectl takes the stale block back" 0 "$net" dns 10.2.2.2
check_no_text "the stale server is gone" 'nameserver 10.1.1.1' "$tmp/resolv.conf"
check "the file is the original again" cmp "$tmp/original" "$tmp/resolv.conf"
"$bju" net status > "$tmp/status" 2>&1
check_text "status names the mechanism the record has" \
	'lsw0: 10.2.2.2 via systemd-resolved (resolvectl)' "$tmp/status"
check_no_text "and no longer warns" 'marked block that no adapter owns' "$tmp/status"

# ---- a boot reconcile of a block whose records are gone ---------------
#
# The block outlives a reboot while the records under /run do not.  A boot
# unit calls "bju-net dns --reconcile": it removes only a complete block of
# the exact markers from a regular file, leaves live records alone, and never
# rewrites a file that has nothing of ours in it.

reset
resolvectl_gone
resolvconf_gone
printf '# the resolver of the system\nnameserver 9.9.9.9\noptions edns0\n' > "$tmp/plain.conf"
cp "$tmp/plain.conf" "$tmp/resolv.conf"
printf '# BEGIN lsw (managed by bju-net; do not edit)\nnameserver 10.1.1.1\n# END lsw\n' \
	>> "$tmp/resolv.conf"
rm -rf "$tmp/state"
mkdir -p "$tmp/state"
check_status "the boot reconcile removes a stale block without records" 0 \
	"$net" dns --reconcile
check "and leaves the rest of the file exactly" cmp "$tmp/plain.conf" "$tmp/resolv.conf"

# another program's markers are not ours, even if they use our words
reset
resolvectl_gone
resolvconf_gone
printf 'search example\n# BEGIN lsw-something-else\nnameserver 10.4.4.4\n# END lsw\n# BEGIN lsw (managed by bju-net; do not edit)\nnameserver 10.5.5.5\n# END lsw\noptions edns0\n' \
	> "$tmp/foreign-boot.conf"
printf 'search example\n# BEGIN lsw-something-else\nnameserver 10.4.4.4\n# END lsw\noptions edns0\n' \
	> "$tmp/foreign-boot.want"
export LSW_NET_RESOLV_CONF=$tmp/foreign-boot.conf
check_status "the boot reconcile removes only the block of our markers" 0 \
	"$net" dns --reconcile
check "and keeps another program's block" cmp "$tmp/foreign-boot.want" \
	"$tmp/foreign-boot.conf"

# a file with only another program's markers is not rewritten at all
resolvectl_gone
resolvconf_gone
printf '# BEGIN lsw-something-else\nnameserver 10.4.4.4\n# END lsw\n' > "$tmp/foreign-only.conf"
cp "$tmp/foreign-only.conf" "$tmp/foreign-only.want"
ino=$(stat -c %i "$tmp/foreign-only.conf")
export LSW_NET_RESOLV_CONF=$tmp/foreign-only.conf
check_status "the boot reconcile leaves a file of another program untouched" 0 \
	"$net" dns --reconcile
check "not even replaced by a copy" test "$(stat -c %i "$tmp/foreign-only.conf")" = "$ino"
check "and unchanged byte for byte" cmp "$tmp/foreign-only.want" "$tmp/foreign-only.conf"

# live records mean the adapters of this boot own the block
reset
resolvectl_ok
resolvconf_gone
check_status "an adapter applies through resolvectl" 0 "$net" dns 10.2.2.2
printf '# BEGIN lsw (managed by bju-net; do not edit)\nnameserver 10.9.9.9\n# END lsw\n' \
	>> "$tmp/resolv.conf"
cp "$tmp/resolv.conf" "$tmp/live.want"
check_status "the boot reconcile skips while records are live" 0 "$net" dns --reconcile
check "and leaves the block where it is" cmp "$tmp/live.want" "$tmp/resolv.conf"

# a file with no block of ours must not be rewritten, even without records
reset
resolvectl_gone
resolvconf_gone
printf '# another resolver\nnameserver 9.9.9.9\n' > "$tmp/no-block.conf"
ino=$(stat -c %i "$tmp/no-block.conf")
export LSW_NET_RESOLV_CONF=$tmp/no-block.conf
check_status "the boot reconcile has nothing to do without a block" 0 \
	"$net" dns --reconcile
check "so it does not rewrite the file" test "$(stat -c %i "$tmp/no-block.conf")" = "$ino"

reset
resolvectl_gone
resolvconf_gone
printf '# BEGIN lsw (managed by bju-net; do not edit)\nnameserver 10.1.1.1\n# END lsw\n' \
	> "$tmp/boot-target"
cp "$tmp/boot-target" "$tmp/boot-target.orig"
ln -s "$tmp/boot-target" "$tmp/boot-link.conf"
export LSW_NET_RESOLV_CONF=$tmp/boot-link.conf
check_status "the boot reconcile refuses a symbolic link" 95 \
	"$net" dns --reconcile
check "the link is still a link" test -L "$tmp/boot-link.conf"
check "and its target is untouched" cmp "$tmp/boot-target.orig" "$tmp/boot-target"

printf '# BEGIN lsw (managed by bju-net; do not edit)\nnameserver 10.1.1.1\n' \
	> "$tmp/boot-damaged.conf"
cp "$tmp/boot-damaged.conf" "$tmp/boot-damaged.want"
export LSW_NET_RESOLV_CONF=$tmp/boot-damaged.conf
check_status "the boot reconcile refuses an incomplete block" 22 \
	"$net" dns --reconcile
check "and leaves the damaged file unchanged" cmp "$tmp/boot-damaged.want" "$tmp/boot-damaged.conf"
export LSW_NET_RESOLV_CONF=$tmp/resolv.conf

# ---- a hostile or broken state directory is uncertainty --------------
#
# The boot cleanup runs as root and reads state under paths controlled by
# users.  A FIFO must not block it, a symbolic link to /dev/zero must not
# stream for ever, a huge file must not be read, and an empty, partial or
# non-regular record must not make it treat the block as unowned: with any
# if-* state that cannot be trusted, it leaves the block where it is.

for case in fifo zero huge empty partial mechanism-none writable; do
	reset
	resolvectl_gone
	resolvconf_gone
	printf '# BEGIN lsw (managed by bju-net; do not edit)\nnameserver 10.1.1.1\n# END lsw\n' \
		>> "$tmp/resolv.conf"
	cp "$tmp/resolv.conf" "$tmp/unsafe.want"
	case $case in
	fifo) mkfifo "$tmp/state/if-lsw0" ;;
	zero) ln -s /dev/zero "$tmp/state/if-lsw0" ;;
	huge) dd if=/dev/zero of="$tmp/state/if-lsw0" bs=1024 count=64 2>/dev/null
		chmod 0600 "$tmp/state/if-lsw0" ;;
	empty) : > "$tmp/state/if-lsw0" ;;
	partial) printf 'applied=1\nservers=1.1.1.1\n' > "$tmp/state/if-lsw0" ;;
	mechanism-none) printf 'mechanism=none\napplied=0\nservers=\nsearch=\nreason=none\n' \
		> "$tmp/state/if-lsw0" ;;
	writable)
		printf 'mechanism=resolvectl\napplied=1\nservers=1.1.1.1\nsearch=\nreason=\n' \
			> "$tmp/state/if-lsw0"
		chmod 0666 "$tmp/state/if-lsw0" ;;
	esac
	start=$(date +%s%N)
	check_status "the boot reconcile leaves the block for $case state" 0 \
		timeout 5 "$net" dns --reconcile
	elapsed_ms=$(( ($(date +%s%N) - start) / 1000000 ))
	check "and does not wait for $case state" test "$elapsed_ms" -lt 3000
	check "and leaves the file alone for $case state" cmp "$tmp/unsafe.want" "$tmp/resolv.conf"
done

# The refusal is reported, not silent: an unsafe state file is uncertainty,
# not a valid live record and not an empty directory.
reset
resolvectl_gone
resolvconf_gone
printf '# BEGIN lsw (managed by bju-net; do not edit)\nnameserver 10.1.1.1\n# END lsw\n' \
	>> "$tmp/resolv.conf"
cp "$tmp/resolv.conf" "$tmp/unsafe-report.want"
printf 'mechanism=resolvectl\napplied=1\nservers=1.1.1.1\nsearch=\nreason=\n' \
	> "$tmp/state/if-lsw0"
chmod 0666 "$tmp/state/if-lsw0"
out=$(timeout 5 "$net" dns --reconcile 2>&1)
rc=$?
check "the boot reconcile does not trust a writable state record" test "$rc" = 0
check "and says why it left the block" sh -c '
	printf "%s\n" "$1" | grep -qF "unreadable, malformed or unsafe"' sh "$out"
check "and leaves the block alone" cmp "$tmp/unsafe-report.want" "$tmp/resolv.conf"

# A state directory itself that another user can write is also uncertain.
reset
resolvectl_gone
resolvconf_gone
printf '# BEGIN lsw (managed by bju-net; do not edit)\nnameserver 10.1.1.1\n# END lsw\n' \
	>> "$tmp/resolv.conf"
cp "$tmp/resolv.conf" "$tmp/unsafe-dir.want"
chmod 0777 "$tmp/state"
check_status "the boot reconcile leaves the block for a writable state directory" 0 \
	timeout 5 "$net" dns --reconcile
check "and leaves the file alone" cmp "$tmp/unsafe-dir.want" "$tmp/resolv.conf"
chmod 0755 "$tmp/state"

# The resolver file itself must be a regular file of a size it can read, and
# its errors are a refusal rather than a hang.
reset
resolvectl_gone
resolvconf_gone
mkfifo "$tmp/fifo.conf"
export LSW_NET_RESOLV_CONF=$tmp/fifo.conf
start=$(date +%s%N)
check_status "the boot reconcile refuses a FIFO resolver file" 95 \
	timeout 5 "$net" dns --reconcile
elapsed_ms=$(( ($(date +%s%N) - start) / 1000000 ))
check "and does not wait on it" test "$elapsed_ms" -lt 3000
check "and it is still a FIFO" test -p "$tmp/fifo.conf"

reset
resolvectl_gone
resolvconf_gone
ln -s /dev/zero "$tmp/zero-link.conf"
export LSW_NET_RESOLV_CONF=$tmp/zero-link.conf
start=$(date +%s%N)
check_status "the boot reconcile refuses a resolver link to /dev/zero" 95 \
	timeout 5 "$net" dns --reconcile
elapsed_ms=$(( ($(date +%s%N) - start) / 1000000 ))
check "and does not read the stream" test "$elapsed_ms" -lt 3000
check "and the link is still a link" test -L "$tmp/zero-link.conf"

reset
resolvectl_gone
resolvconf_gone
truncate -s 4194305 "$tmp/huge.conf"
export LSW_NET_RESOLV_CONF=$tmp/huge.conf
start=$(date +%s%N)
check_status "the boot reconcile refuses an oversized resolver file" 27 \
	timeout 5 "$net" dns --reconcile
elapsed_ms=$(( ($(date +%s%N) - start) / 1000000 ))
check "and does not read it" test "$elapsed_ms" -lt 3000
check "and leaves its size" test "$(stat -c %s "$tmp/huge.conf")" = 4194305
export LSW_NET_RESOLV_CONF=$tmp/resolv.conf

# A resolver file that another user can write, or that sits in a directory
# another user can write, is refused before any change.
reset
resolvectl_gone
resolvconf_gone
printf 'nameserver 9.9.9.9\n' > "$tmp/world-file.conf"
chmod 0666 "$tmp/world-file.conf"
cp "$tmp/world-file.conf" "$tmp/world-file.want"
export LSW_NET_RESOLV_CONF=$tmp/world-file.conf
check_status "a world-writable resolver file is refused" 13 "$net" dns 1.1.1.1
check "and left unchanged" cmp "$tmp/world-file.want" "$tmp/world-file.conf"
chmod 0644 "$tmp/world-file.conf"

reset
resolvectl_gone
resolvconf_gone
mkdir -p "$tmp/world-dir"
printf 'nameserver 9.9.9.9\n' > "$tmp/world-dir/resolv.conf"
cp "$tmp/world-dir/resolv.conf" "$tmp/world-dir.want"
chmod 0777 "$tmp/world-dir"
export LSW_NET_RESOLV_CONF=$tmp/world-dir/resolv.conf
check_status "a resolver file in a world-writable directory is refused" 13 \
	"$net" dns 1.1.1.1
check "and left unchanged" cmp "$tmp/world-dir.want" "$tmp/world-dir/resolv.conf"
chmod 0755 "$tmp/world-dir"
export LSW_NET_RESOLV_CONF=$tmp/resolv.conf

# A direct apply to a FIFO is refused as well, without blocking.
reset
resolvectl_gone
resolvconf_gone
mkfifo "$tmp/apply-fifo.conf"
export LSW_NET_RESOLV_CONF=$tmp/apply-fifo.conf
check_status "an apply refuses a FIFO resolver file" 95 \
	timeout 5 "$net" dns 1.1.1.1
check "and the FIFO is still a FIFO" test -p "$tmp/apply-fifo.conf"
export LSW_NET_RESOLV_CONF=$tmp/resolv.conf

if [ "$(id -u)" = 0 ]; then
	reset
	resolvectl_gone
	resolvconf_gone
	printf 'nameserver 9.9.9.9\n' > "$tmp/foreign-owner.conf"
	chown 65534 "$tmp/foreign-owner.conf"
	cp "$tmp/foreign-owner.conf" "$tmp/foreign-owner.want"
	export LSW_NET_RESOLV_CONF=$tmp/foreign-owner.conf
	check_status "a resolver file owned by another user is refused" 13 \
		"$net" dns 1.1.1.1
	check "and left unchanged" cmp "$tmp/foreign-owner.want" "$tmp/foreign-owner.conf"
	export LSW_NET_RESOLV_CONF=$tmp/resolv.conf

	reset
	resolvectl_gone
	resolvconf_gone
	printf '# BEGIN lsw (managed by bju-net; do not edit)\nnameserver 10.1.1.1\n# END lsw\n' \
		>> "$tmp/resolv.conf"
	cp "$tmp/resolv.conf" "$tmp/foreign-state.want"
	printf 'mechanism=resolvectl\napplied=1\nservers=1.1.1.1\nsearch=\nreason=\n' \
		> "$tmp/state/if-lsw0"
	chown 65534 "$tmp/state/if-lsw0"
	check_status "the boot reconcile leaves the block for a foreign-owned record" 0 \
		timeout 5 "$net" dns --reconcile
	check "and leaves the file alone" cmp "$tmp/foreign-state.want" "$tmp/resolv.conf"
else
	echo "SKIP ownership by another user: needs root"
fi

# ---- lines that only look like the markers of the block ---------------
#
# The block is the exact lines that this program writes.  Another program may
# have a line that starts with one of them ("# BEGIN lsw-something-else"), or
# one of ours with a blank after it: neither is the beginning of our block, and
# the entries under them are not ours to delete.  A file whose own lines end in
# CRLF was saved elsewhere, and that one "\r" is the end of the line, not part
# of the marker, so a block of ours in such a file is still ours.

reset
resolvectl_gone
resolvconf_gone
printf '# the resolver of another program\n# BEGIN lsw-something-else\nnameserver 10.4.4.4\nsearch corp.example\n# END lsw\n# BEGIN lsw \nnameserver 10.5.5.5\n# END lsw\noptions edns0\n' \
	> "$tmp/foreign.conf"
cp "$tmp/foreign.conf" "$tmp/foreign.orig"
export LSW_NET_RESOLV_CONF=$tmp/foreign.conf
"$bju" net status > "$tmp/status" 2>&1
check_no_text "status does not take a block of another program for ours" \
	'marked block that no adapter owns' "$tmp/status"
check_status "an apply keeps what another program has in the file" 0 "$net" dns 10.6.6.6
check_text "its server" 'nameserver 10.4.4.4' "$tmp/foreign.conf"
check_text "its search list" 'search corp.example' "$tmp/foreign.conf"
check_text "and the entry under a marker of its own" 'nameserver 10.5.5.5' "$tmp/foreign.conf"
check_count "the file has one block, and it is ours" 1 \
	'# BEGIN lsw (managed by bju-net; do not edit)' "$tmp/foreign.conf"
check_status "a removal does not touch them either" 0 "$net" dns
check "and the file is its own again, byte for byte" cmp "$tmp/foreign.orig" \
	"$tmp/foreign.conf"

printf '# the resolver of another program\r\n# BEGIN lsw (managed by bju-net; do not edit)\r\nnameserver 10.7.7.7\r\n# END lsw\r\n' \
	> "$tmp/foreign.conf"
check_status "a block whose lines end in CRLF is still a block of ours" 0 "$net" dns 10.6.6.6
check_no_text "so the server of the earlier run is taken back" 'nameserver 10.7.7.7' \
	"$tmp/foreign.conf"
check_count "and it is replaced, not added to" 1 \
	'# BEGIN lsw (managed by bju-net; do not edit)' "$tmp/foreign.conf"
check_status "the removal of it leaves the rest" 0 "$net" dns
check_text "with the line of the other program" '# the resolver of another program' \
	"$tmp/foreign.conf"
export LSW_NET_RESOLV_CONF=$tmp/resolv.conf

# ---- a helper that does not finish -----------------------------------
#
# A wedged resolver must not hold the driver for ever: the wait is bounded
# (LSW_NET_TOOL_TIMEOUT lowers the bound for the test), the helper is
# killed, and the next mechanism gets its turn.

reset
resolvectl_gone
resolvconf_gone
cat > "$tmp/slow-resolvectl" <<'EOF'
#!/bin/sh
exec sleep 30
EOF
chmod 755 "$tmp/slow-resolvectl"
export LSW_NET_RESOLVECTL=$tmp/slow-resolvectl
check_status "a resolver that hangs is given up on" 0 \
	env LSW_NET_TOOL_TIMEOUT=1 "$net" dns 10.3.3.3
check_line "and the marked block takes the server" 'nameserver 10.3.3.3' "$tmp/resolv.conf"

reset
resolvconf_gone
printf '# another resolver\n' > "$tmp/slow-target"
ln -s "$tmp/slow-target" "$tmp/slow-link.conf"
export LSW_NET_RESOLVECTL=$tmp/slow-resolvectl LSW_NET_RESOLV_CONF=$tmp/slow-link.conf
check_status "a resolver that hangs and no block is an error" 95 \
	env LSW_NET_TOOL_TIMEOUT=1 "$net" dns 10.3.3.3
check_text "the record says how long it waited" 'did not finish within 1 s' \
	"$tmp/state/if-lsw0"
check "and the link is left alone" test -L "$tmp/slow-link.conf"
export LSW_NET_RESOLV_CONF=$tmp/resolv.conf

# ---- one deadline for all the helpers of a change --------------------
#
# The wait is for the whole dns change, not for each helper start: a second
# mechanism or the domain of resolvectl gets only the time that is left.  The
# helpers are killed with their process group, and the file fallback still
# runs after the deadline.

reset
resolvectl_gone
resolvconf_gone
cp "$tmp/resolv.conf" "$tmp/original"
cat > "$tmp/slow-both-resolvectl" <<'EOF'
#!/bin/sh
sleep 30 </dev/null >/dev/null 2>&1 &
echo $! >> "$LSW_NET_TEST_LOG.slow.pids"
wait
EOF
cat > "$tmp/slow-both-resolvconf" <<'EOF'
#!/bin/sh
sleep 30 </dev/null >/dev/null 2>&1 &
echo $! >> "$LSW_NET_TEST_LOG.slow.pids"
wait
EOF
chmod 755 "$tmp/slow-both-resolvectl" "$tmp/slow-both-resolvconf"
: > "$tmp/log.slow.pids"
start=$(date +%s%N)
check_status "two hung helpers share one deadline" 0 \
	env LSW_NET_TOOL_TIMEOUT=2 LSW_NET_RESOLVECTL="$tmp/slow-both-resolvectl" \
	LSW_NET_RESOLVCONF="$tmp/slow-both-resolvconf" "$net" dns 10.3.3.3
elapsed_ms=$(( ($(date +%s%N) - start) / 1000000 ))
check "the total is near the deadline, not one per helper" test "$elapsed_ms" -lt 3500
check_line "and the marked block still takes the server" 'nameserver 10.3.3.3' "$tmp/resolv.conf"
check "the helpers were killed, not left behind" sh -c '
	for p in $(cat "$1"); do
		kill -0 "$p" 2>/dev/null && exit 1
	done
	exit 0' sh "$tmp/log.slow.pids"

# resolvectl's dns and domain commands share the same deadline: a slow dns
# succeeds, and the domain that hangs afterwards only gets what is left.
reset
resolvectl_gone
resolvconf_gone
cat > "$tmp/slow-domain-resolvectl" <<'EOF'
#!/bin/sh
if [ "$1" = dns ]; then
	sleep 1.5
	exit 0
fi
if [ "$1" = domain ]; then
	sleep 30 </dev/null >/dev/null 2>&1 &
	echo $! >> "$LSW_NET_TEST_LOG.domain.pids"
	wait
fi
exit 1
EOF
chmod 755 "$tmp/slow-domain-resolvectl"
: > "$tmp/log.domain.pids"
start=$(date +%s%N)
check_status "resolvectl dns and domain share the deadline" 0 \
	env LSW_NET_TOOL_TIMEOUT=2 LSW_NET_RESOLVECTL="$tmp/slow-domain-resolvectl" \
	LSW_NET_RESOLVCONF=$tmp/no-resolvconf "$net" dns 10.10.10.10 search example.test
elapsed_ms=$(( ($(date +%s%N) - start) / 1000000 ))
check "and the whole change stays near the deadline" test "$elapsed_ms" -lt 3000
check_line "the servers were applied through resolvectl" 'mechanism=resolvectl' \
	"$tmp/state/if-lsw0"
check_text "the search list note says the domain timed out" \
	'resolvectl did not finish within 2 s' "$tmp/state/if-lsw0"
check "the hung domain helper was killed" sh -c '
	for p in $(cat "$1"); do
		kill -0 "$p" 2>/dev/null && exit 1
	done
	exit 0' sh "$tmp/log.domain.pids"

# ---- a clear that has no record to go by -----------------------------
#
# The records are volatile, so an adapter can be removed after they are
# gone.  Neither tool has an entry of it then, and their refusal of one that
# is not there is not an error: a clear that changes nothing succeeds.

reset
resolvectl_fail
resolvconf_fail
check_status "a clear without a record succeeds" 0 "$net" dns
check "and applies nothing" test ! -e "$tmp/state/if-lsw0"
check_count "the file keeps its server" 1 'nameserver 9.9.9.9' "$tmp/resolv.conf"
check_no_text "and no block was written" '# BEGIN lsw' "$tmp/resolv.conf"

# ---- what it must not touch ------------------------------------------

reset
resolvectl_fail
resolvconf_fail
printf '# a file of another resolver\nnameserver 9.9.9.9\n' > "$tmp/target"
cp "$tmp/target" "$tmp/target.orig"
ln -s "$tmp/target" "$tmp/link.conf"
export LSW_NET_RESOLV_CONF=$tmp/link.conf
check_status "a symbolic link is left to its owner" 95 "$net" dns 1.1.1.1
check "the link is still a link" test -L "$tmp/link.conf"
check "and the target is untouched" cmp "$tmp/target.orig" "$tmp/target"

export LSW_NET_RESOLV_CONF=$tmp/resolv.conf
printf '# BEGIN lsw (managed by bju-net; do not edit)\nnameserver 1.1.1.1\n' \
	> "$tmp/resolv.conf"
cp "$tmp/resolv.conf" "$tmp/damaged"
check_status "a block without its end is not touched" 22 "$net" dns 8.8.8.8
check "the damaged file is unchanged" cmp "$tmp/damaged" "$tmp/resolv.conf"

# ---- a mechanism that worked before is taken back when it changes ----

reset
resolvectl_gone
resolvconf_gone
check_status "first through the block" 0 "$net" dns 1.1.1.1
check_line "the block is there" 'nameserver 1.1.1.1' "$tmp/resolv.conf"
resolvectl_ok
check_status "then through resolvectl" 0 "$net" dns 8.8.8.8
check_no_text "the block is gone" 'nameserver 1.1.1.1' "$tmp/resolv.conf"
check "the file is back to the original" cmp "$tmp/original" "$tmp/resolv.conf"
check_line "the record switched" 'mechanism=resolvectl' "$tmp/state/if-lsw0"

# ---- a removal reconciles the block as well --------------------------
#
# Every change of the resolver reconciles the block, and taking an adapter out
# through resolvectl or openresolv is one.  A block that appeared after the last
# apply -- one of an earlier run, before the records were wiped -- would
# otherwise outlive every removal and stay in front of the name servers left.

reset
cp "$tmp/resolv.conf" "$tmp/plain.conf"
resolvectl_ok
resolvconf_gone
check_status "an adapter through resolvectl" 0 "$net" dns 10.8.8.8
printf '# BEGIN lsw (managed by bju-net; do not edit)\nnameserver 10.9.9.9\n# END lsw\n' \
	>> "$tmp/resolv.conf"
"$bju" net status > "$tmp/status" 2>&1
check_text "status warns about the block that no adapter owns" \
	'marked block that no adapter owns' "$tmp/status"
check_status "removing the adapter takes the block back" 0 "$net" dns
check_no_text "the server of the earlier run is gone" 'nameserver 10.9.9.9' "$tmp/resolv.conf"
check "and the file is the plain one again" cmp "$tmp/plain.conf" "$tmp/resolv.conf"

# ---- the failure that an unprivileged helper has ---------------------

if [ "$(id -u)" != 0 ]; then
	reset
	resolvectl_gone
	resolvconf_gone
	mkdir -p "$tmp/read-only"
	cp "$tmp/resolv.conf" "$tmp/read-only/resolv.conf"
	chmod 0555 "$tmp/read-only"
	export LSW_NET_RESOLV_CONF=$tmp/read-only/resolv.conf
	check_status "an unwritable file is reported" 13 "$net" dns 1.1.1.1
	check_line "the record says not applied" 'applied=0' "$tmp/state/if-lsw0"
	check_text "and why" 'not writable' "$tmp/state/if-lsw0"
	"$bju" net status > "$tmp/status" 2>&1
	check_text "status agrees" 'lsw0: 1.1.1.1 not applied:' "$tmp/status"
	check_text "and says nothing can be written" 'cannot be written' "$tmp/status"
	chmod 0755 "$tmp/read-only"
	export LSW_NET_RESOLV_CONF=$tmp/resolv.conf
else
	echo "SKIP the unprivileged failure: running as root"
fi

# ---- what comes from a driver is sanitized ---------------------------

reset
resolvectl_ok
: > "$tmp/log"
check_status "a path in an interface name is refused" 22 env LSW_NET_IFACE=../evil \
	"$net" dns 1.1.1.1
check_status "an interface with a space is refused" 22 env 'LSW_NET_IFACE=lsw 0' \
	"$net" dns 1.1.1.1
check_status "an address with a command in it is refused" 22 "$net" dns \
	"1.1.1.1;touch $tmp/pwn"
check_status "a domain with a slash is refused" 22 "$net" dns 1.1.1.1 search bad/domain
check "nothing was executed" test ! -s "$tmp/log"
check "no file was made" test ! -e "$tmp/pwn"
check "no record was written" sh -c '! ls "$1"/if-* >/dev/null 2>&1' sh "$tmp/state"

[ "$status" = 0 ] || exit 1
exit 0
