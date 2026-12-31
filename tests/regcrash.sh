#!/bin/sh
# Kill the server while the registry is being changed, and see that nothing has been lost or damaged.
#
# regcrash.sh <regcrash.exe> [rounds]; LSW_PREFIX, LSW_ROOT and LSW (the lsw program) as usual

exe=$1
rounds=${2:-10}
lsw=${LSW:-lsw}
prefix=${LSW_PREFIX:-${WINEPREFIX:-$HOME/.local/share/lsw/prefixes/default}}
dir=$(mktemp -d)
failed=0
bound=$("$lsw" status 2>/dev/null | grep "bound processes")

own_ns() {	# <pid>: with others' mounts, the same names are other files
	[ "$(readlink "/proc/$1/ns/mnt" 2>/dev/null)" = "$(readlink /proc/self/ns/mnt)" ]
}

server() {	# the server of the prefix runs in a directory with the number of its file
	id=$(stat -c '%d %i' "$prefix" | { read -r dev ino; printf 'server-%x-%x' "$dev" "$ino"; })
	for p in /proc/[0-9]*; do
		[ "$(cat "$p/comm" 2>/dev/null)" = wineserver ] || continue
		own_ns "${p#/proc/}" || continue
		case $(readlink "$p/cwd") in */"$id") echo "${p#/proc/}";; esac
	done
}

# With the module, everything that belongs to the server ends together with it. Otherwise programs that only wait don't
# notice that it's gone. End those of this prefix, and no others: in the same mount namespace, with the same prefix, and
# only as long as there's no new server that they could belong to. The first thread of a process may have ended already,
# so this looks at all of them.
end_orphans() {
	[ -z "$(server)" ] || return
	for p in /proc/[0-9]*/task/[0-9]*; do
		own_ns "${p#/proc/}" || continue
		case $(readlink "$p/exe" 2>/dev/null) in */wine-preloader|*/wine|*/wine64) ;; *) continue;; esac
		[ "$(tr '\0' '\n' 2>/dev/null <"$p/environ" | sed -n 's/^WINEPREFIX=//p')" -ef "$prefix" ] || continue
		p=${p#/proc/}
		[ "$bound" ] && { failed=1; echo "FAIL: process ${p%%/*} is left"; }
		kill -9 "${p%%/*}" 2>/dev/null
	done
}

check() {	# <what>
	if ! "$lsw" "$exe" check "$(tail -n 1 "$dir/steps" | tr -dc 0-9)" </dev/null >"$dir/out" 2>&1; then
		failed=1
		echo "FAIL: $1:"
		head -n 20 "$dir/out"
	fi
}

"$lsw" "$exe" clean </dev/null >/dev/null 2>&1
i=0
while [ $i -lt "$rounds" ]; do
	i=$((i + 1))
	"$lsw" kill
	"$lsw" "$exe" clean </dev/null >/dev/null 2>&1
	"$lsw" "$exe" write </dev/null >"$dir/steps" 2>/dev/null &
	writer=$!
	n=0		# under emulation it takes a while until something happens
	while [ $n -lt 240 ] && { [ ! -s "$dir/steps" ] || [ -z "$(server)" ]; }; do
		sleep 0.5
		n=$((n + 1))
	done
	sleep "$((i % 3 + 1)).$((i * 37 % 10))"
	kill -9 $(server)
	sleep 0.5
	kill -9 $writer 2>/dev/null
	wait
	end_orphans
	ls "$prefix" | grep -q '\.log$' || { failed=1; echo "FAIL: round $i: there is no journal"; }
	[ $((i % 4)) = 0 ] && for log in "$prefix"/user.reg.*.log; do
		[ -e "$log" ] && printf 'the last record is not complete' >>"$log"	# like after a power cut
	done
	check "round $i: $(wc -l <"$dir/steps") steps, server killed"
	"$lsw" kill
	ls "$prefix" | grep '\.log$' && { failed=1; echo "FAIL: round $i: journals left after the end"; }
	check "round $i: server ended"
done
"$lsw" "$exe" clean </dev/null >/dev/null 2>&1
"$lsw" kill
rm -r "$dir"
[ $failed = 0 ] && echo "regcrash: ok, $rounds rounds"
exit $failed
