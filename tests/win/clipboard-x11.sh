#!/bin/bash
# The clipboard through Wine's X11 driver: an X11 client reads what a Windows
# program put there, and the program reads what the client put there.  The Win32
# side is tests/win/clipboard.c, which run.sh runs first without a display; this
# part needs a display and xclip or xsel, and exits 2 without them.
#
# Text is tested with either xclip or xsel.  PNG, HTML Format and CF_HDROP file
# lists need xclip (xsel has no target types) and are skipped when only xsel is
# present.
#
#   clipboard-x11.sh 64|32
top=$(cd "$(dirname "$0")/../.." && pwd)
bin=$top/build/win
arch=${1:-64}
exe=$bin/clipboard$arch.exe
fail=0
serve_log=
serve_pid=
put_pid=
work=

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
work=$(mktemp -d /tmp/lsw-clipboard-x11.XXXXXX) || exit 2
serve_log=$work/serve.log

cleanup()
{
	[ -n "$serve_pid" ] && kill "$serve_pid" 2>/dev/null
	[ -n "$put_pid" ] && kill "$put_pid" 2>/dev/null
	[ -n "$work" ] && rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 124' TERM INT

fail_msg() { echo "FAIL $*"; fail=$((fail + 1)); }

get_text()
{
	if [ "$clip" = xclip ]; then
		timeout 10 xclip -selection clipboard -o 2>/dev/null
	else
		timeout 10 xsel --clipboard --output 2>/dev/null
	fi
}
put_text()
{
	if [ "$clip" = xclip ]; then
		xclip -selection clipboard -i
	else
		xsel --clipboard --input
	fi
}

xclip_get()
{
	timeout 10 xclip -selection clipboard -t "$1" -o 2>/dev/null
}

start_serve()
{
	: > "$serve_log"
	"$exe" "$@" 120000 > "$serve_log" 2>&1 &
	serve_pid=$!
	for _ in $(seq 120); do
		grep -q '^ready' "$serve_log" 2>/dev/null && return 0
		kill -0 "$serve_pid" 2>/dev/null || break
		sleep 1
	done
	cat "$serve_log" >&2
	kill "$serve_pid" 2>/dev/null
	wait "$serve_pid" 2>/dev/null
	serve_pid=
	fail_msg "the program did not put its data on the clipboard"
	return 1
}

stop_serve()
{
	[ -n "$serve_pid" ] || return 0
	kill "$serve_pid" 2>/dev/null
	wait "$serve_pid" 2>/dev/null
	serve_pid=
}

uri_encode()
{
	local s=$1 i c out=file:///
	for ((i = 1; i < ${#s}; i++)); do
		c=${s:i:1}
		printf -v out '%s%%%02x' "$out" "'$c"
	done
	printf '%s' "$out"
}

from_x11="lsw clipboard $arch from X11"
to_x11="lsw clipboard $arch to X11"

# an X11 client owns the clipboard, and the Windows program reads it
printf '%s' "$from_x11" | put_text &
put_pid=$!
for _ in $(seq 60); do
	[ "$(get_text)" = "$from_x11" ] && break
	sleep 1
done
if [ "$(get_text)" = "$from_x11" ]; then
	if got=$("$exe" read "$from_x11" 2>&1); then
		echo "ok   the program read the text of $clip"
	else
		fail_msg "the program read [$got] instead of [$from_x11]"
	fi
else
	fail_msg "$clip did not take the clipboard"
fi

# the Windows program owns it, and the X11 client reads it
if start_serve serve "$to_x11"; then
	got=
	for _ in $(seq 60); do
		got=$(get_text)
		[ "$got" = "$to_x11" ] && break
		sleep 1
	done
	if [ "$got" = "$to_x11" ]; then
		echo "ok   $clip read the text of the program"
	else
		fail_msg "$clip read [$got] instead of [$to_x11]"
	fi
	stop_serve
fi

if [ "$clip" = xclip ]; then
	printf '<b>lsw clipboard %s html</b>' "$arch" > "$work/fragment.html"
	printf '\211PNG\r\n\032\nlsw clipboard %s png' "$arch" > "$work/image.png"
	one=$work/one.txt
	two=$work/two.txt
	printf 'one\n' > "$one"
	printf 'two\n' > "$two"
	html='<b>lsw clipboard '$arch' html</b>'

	# PNG: an X11 client owns the clipboard, and the Windows program reads it
	xclip -selection clipboard -t image/png -i < "$work/image.png" &
	put_pid=$!
	ok=
	for _ in $(seq 60); do
		if xclip_get image/png > "$work/out.png" &&
		   cmp -s "$work/out.png" "$work/image.png"; then
			ok=1
			break
		fi
		sleep 1
	done
	if [ "$ok" ]; then
		if out=$("$exe" read-png "$work/image.png" 2>&1); then
			echo "ok   the program read the PNG of xclip"
		else
			fail_msg "the program did not read the PNG of xclip [$out]"
		fi
	else
		fail_msg "xclip did not take the PNG clipboard"
	fi

	# and the other way
	if start_serve serve-png "$work/image.png"; then
		ok=
		for _ in $(seq 60); do
			if xclip_get image/png > "$work/out.png" &&
			   cmp -s "$work/out.png" "$work/image.png"; then
				ok=1
				break
			fi
			sleep 1
		done
		if [ "$ok" ]; then
			echo "ok   xclip read the PNG of the program"
		else
			fail_msg "xclip did not read the PNG of the program"
		fi
		stop_serve
	fi

	# HTML Format: an X11 client owns text/html, and the Windows program reads it
	printf '%s' "$html" | xclip -selection clipboard -t text/html -i &
	put_pid=$!
	ok=
	for _ in $(seq 60); do
		if [ "$(xclip_get text/html)" = "$html" ]; then
			ok=1
			break
		fi
		sleep 1
	done
	if [ "$ok" ]; then
		if out=$("$exe" read-html "$work/fragment.html" 2>&1); then
			echo "ok   the program read the HTML of xclip"
		else
			fail_msg "the program did not read the HTML of xclip [$out]"
		fi
	else
		fail_msg "xclip did not take the text/html clipboard"
	fi

	# and the other way
	if start_serve serve-html "$work/fragment.html"; then
		got=
		for _ in $(seq 60); do
			got=$(xclip_get text/html)
			[ "$got" = "$html" ] && break
			sleep 1
		done
		if [ "$got" = "$html" ]; then
			echo "ok   xclip read the HTML of the program"
		else
			fail_msg "xclip read [$got] instead of [$html]"
		fi
		stop_serve
	fi

	# file list: an X11 client owns text/uri-list, and the Windows program reads it
	{
		printf 'file://%s\r\n' "$one"
		printf 'file://%s\r\n' "$two"
	} > "$work/uris.in"
	xclip -selection clipboard -t text/uri-list -i < "$work/uris.in" &
	put_pid=$!
	ok=
	for _ in $(seq 60); do
		if xclip_get text/uri-list > "$work/uris.out" &&
		   cmp -s "$work/uris.out" "$work/uris.in"; then
			ok=1
			break
		fi
		sleep 1
	done
	if [ "$ok" ]; then
		if out=$("$exe" read-files "$one" "$two" 2>&1); then
			echo "ok   the program read the file list of xclip"
		else
			fail_msg "the program did not read the file list of xclip [$out]"
		fi
	else
		fail_msg "xclip did not take the text/uri-list clipboard"
	fi

	# and the other way: Wine's export_hdrop percent-encodes every byte after
	# the leading slash of the Unix path
	if start_serve serve-files "$one" "$two"; then
		{
			printf '%s\r\n' "$(uri_encode "$one")"
			printf '%s\r\n' "$(uri_encode "$two")"
		} > "$work/uris.expected"
		ok=
		for _ in $(seq 60); do
			if xclip_get text/uri-list > "$work/uris.out" &&
			   cmp -s "$work/uris.out" "$work/uris.expected"; then
				ok=1
				break
			fi
			sleep 1
		done
		if [ "$ok" ]; then
			echo "ok   xclip read the file list of the program"
		else
			fail_msg "xclip read [$(cat "$work/uris.out" 2>/dev/null)] instead of [$(cat "$work/uris.expected")]"
		fi
		stop_serve
	fi
else
	echo "SKIP clipboard formats through X11: no xclip"
fi

echo "clipboard X11 ($arch-bit): $fail failures"
[ "$fail" -le 125 ] && exit "$fail"
exit 125
