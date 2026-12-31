#!/bin/bash
# The clipboard through Wine's X11 driver: an X11 client reads what a Windows
# program put there, and the program reads what the client put there.  The Win32
# side is tests/win/clipboard.c, which run.sh runs first without a display; this
# part needs a display and xclip or xsel, and exits 2 without them.
#
#   clipboard-x11.sh 64|32
top=$(cd "$(dirname "$0")/../.." && pwd)
bin=$top/build/win
arch=${1:-64}
exe=$bin/clipboard$arch.exe
fail=0

[ -x "$exe" ] || { echo "no $exe, run make -C tests/win" >&2; exit 2; }
[ "$DISPLAY" ] || { echo "no DISPLAY" >&2; exit 2; }
if command -v xclip >/dev/null; then
	clip=xclip
elif command -v xsel >/dev/null; then
	clip=xsel
else
	echo "no xclip or xsel" >&2
	exit 2
fi

get()
{
	if [ "$clip" = xclip ]; then
		timeout 10 xclip -selection clipboard -o 2>/dev/null
	else
		timeout 10 xsel --clipboard --output 2>/dev/null
	fi
}
put()
{
	if [ "$clip" = xclip ]; then
		xclip -selection clipboard -i
	else
		xsel --clipboard --input
	fi
}

fail_msg() { echo "FAIL $*"; fail=$((fail + 1)); }

from_x11="lsw clipboard $arch from X11"
to_x11="lsw clipboard $arch to X11"
serve_log=/tmp/lsw-clipboard-serve.$$
serve_pid=
put_pid=

cleanup()
{
	[ -n "$serve_pid" ] && kill "$serve_pid" 2>/dev/null
	[ -n "$put_pid" ] && kill "$put_pid" 2>/dev/null
	rm -f "$serve_log"
}
trap cleanup EXIT
trap 'exit 124' TERM INT

# an X11 client owns the clipboard, and the Windows program reads it
printf '%s' "$from_x11" | put &
put_pid=$!
for _ in $(seq 60); do
	[ "$(get)" = "$from_x11" ] && break
	sleep 1
done
if [ "$(get)" = "$from_x11" ]; then
	if got=$("$exe" read "$from_x11" 2>&1); then
		echo "ok   the program read the text of $clip"
	else
		fail_msg "the program read [$got] instead of [$from_x11]"
	fi
else
	fail_msg "$clip did not take the clipboard"
fi

# the Windows program owns it, and the X11 client reads it
"$exe" serve "$to_x11" 120000 > "$serve_log" 2>&1 &
serve_pid=$!
for _ in $(seq 120); do
	grep -q '^ready' "$serve_log" 2>/dev/null && break
	kill -0 "$serve_pid" 2>/dev/null || break
	sleep 1
done
if grep -q '^ready' "$serve_log" 2>/dev/null; then
	got=
	for _ in $(seq 60); do
		got=$(get)
		[ "$got" = "$to_x11" ] && break
		sleep 1
	done
	if [ "$got" = "$to_x11" ]; then
		echo "ok   $clip read the text of the program"
	else
		fail_msg "$clip read [$got] instead of [$to_x11]"
	fi
else
	cat "$serve_log" >&2
	fail_msg "the program did not put its text on the clipboard"
fi
kill "$serve_pid" 2>/dev/null
wait "$serve_pid" 2>/dev/null
serve_pid=

echo "clipboard X11 ($arch-bit): $fail failures"
[ "$fail" -le 125 ] && exit "$fail"
exit 125
