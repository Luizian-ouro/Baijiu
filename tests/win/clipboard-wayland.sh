#!/bin/bash
# The clipboard through Wine's Wayland driver: a Wayland client reads what a
# Windows program put there, and the program reads what the client put there.
# The Win32 side is tests/win/clipboard.c; this part starts a headless sway
# compositor (with wlr-data-control) in a private XDG_RUNTIME_DIR, uses
# wl-clipboard, and gives Wine a private prefix with WAYLAND_DISPLAY set and
# DISPLAY unset.  It needs sway, wl-copy and wl-paste, and exits 2 without them.
# Wine must have been built with its Wayland driver (winewayland.drv); without
# it the test fails rather than skipping.
#
# Text and PNG are tested.  winewayland.drv has no HTML Format or
# text/uri-list/CF_HDROP mapping, so those are tested through X11 only in
# clipboard-x11.sh.
#
#   clipboard-wayland.sh 64|32
top=$(cd "$(dirname "$0")/../.." && pwd)
bin=$top/build/win
arch=${1:-64}
exe=$bin/clipboard$arch.exe
fail=0
tmp=
runtime=
prefix=
comp_pid=
serve_pid=
copy_pid=
serve_log=

[ -x "$exe" ] || { echo "no $exe, run make -C tests/win" >&2; exit 2; }
for tool in sway wl-copy wl-paste; do
	command -v "$tool" >/dev/null || { echo "no $tool" >&2; exit 2; }
done
wine_root=${LSW_ROOT:-/opt/lsw/current}
if [ ! -f "$wine_root/lib/wine/x86_64-unix/winewayland.so" ]; then
	echo "FAIL $wine_root was built without Wine's Wayland driver;" \
		"install libxkbregistry-dev, libxkbcommon-dev and libwayland-dev and rebuild" >&2
	exit 1
fi

tmp=$(mktemp -d /tmp/lsw-clipboard-wayland.XXXXXX) || exit 2
runtime=$tmp/run
prefix=$tmp/prefix
serve_log=$tmp/serve.log
mkdir -p "$runtime" "$tmp/home" "$tmp/config" "$tmp/data"
chmod 700 "$runtime"
export HOME=$tmp/home
export XDG_RUNTIME_DIR=$runtime
export XDG_CONFIG_HOME=$tmp/config
export XDG_DATA_HOME=$tmp/data
export WINEPREFIX=$prefix
export LSW_PREFIX=$prefix
unset DISPLAY WAYLAND_DISPLAY

cleanup()
{
	if [ -n "$serve_pid" ]; then
		kill "$serve_pid" 2>/dev/null
		wait "$serve_pid" 2>/dev/null
	fi
	if [ -n "$copy_pid" ]; then
		kill "$copy_pid" 2>/dev/null
		wait "$copy_pid" 2>/dev/null
	fi
	if [ -n "$prefix" ]; then
		if [ -x "$top/build/tools/lsw" ]; then
			timeout 30 env LSW_PREFIX="$prefix" HOME="$HOME" XDG_RUNTIME_DIR="$XDG_RUNTIME_DIR" \
				"$top/build/tools/lsw" kill >/dev/null 2>&1
		elif [ -x "${LSW_ROOT:-/opt/lsw/current}/bin/wineserver" ]; then
			timeout 30 env WINEPREFIX="$prefix" "${LSW_ROOT:-/opt/lsw/current}/bin/wineserver" -k \
				>/dev/null 2>&1
		fi
		if [ -x "${LSW_ROOT:-/opt/lsw/current}/bin/wineserver" ]; then
			timeout 30 env WINEPREFIX="$prefix" "${LSW_ROOT:-/opt/lsw/current}/bin/wineserver" -w \
				>/dev/null 2>&1
		fi
	fi
	if [ -n "$comp_pid" ]; then
		kill "$comp_pid" 2>/dev/null
		wait "$comp_pid" 2>/dev/null
	fi
	[ -n "$tmp" ] && rm -rf "$tmp"
}
trap cleanup EXIT
trap 'exit 124' TERM INT

fail_msg() { echo "FAIL $*"; fail=$((fail + 1)); }

cat > "$tmp/sway.conf" <<'EOF'
xwayland disable
EOF
WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1 \
	sway -c "$tmp/sway.conf" > "$tmp/sway.log" 2>&1 &
comp_pid=$!
sock=
for _ in $(seq 300); do
	for f in "$runtime"/wayland-*; do
		[ -S "$f" ] && { sock=$f; break; }
	done
	[ -n "$sock" ] && break
	kill -0 "$comp_pid" 2>/dev/null || break
	sleep 0.2
done
if [ -z "$sock" ]; then
	echo "sway did not start a Wayland socket" >&2
	cat "$tmp/sway.log" >&2
	exit 1
fi
export WAYLAND_DISPLAY=${sock##*/}

wl_get_text()
{
	timeout 10 wl-paste --no-newline --type "text/plain;charset=utf-8" 2>/dev/null
}

wl_get_png()
{
	timeout 10 wl-paste --no-newline --type image/png 2>/dev/null
}

stop_copy()
{
	[ -n "$copy_pid" ] || return 0
	kill "$copy_pid" 2>/dev/null
	wait "$copy_pid" 2>/dev/null
	copy_pid=
}

start_text_copy()
{
	printf '%s' "$1" > "$tmp/text.in"
	stop_copy
	wl-copy --foreground --type "text/plain;charset=utf-8" < "$tmp/text.in" >/dev/null 2>&1 &
	copy_pid=$!
}

start_png_copy()
{
	stop_copy
	wl-copy --foreground --type image/png < "$1" >/dev/null 2>&1 &
	copy_pid=$!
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

from_wayland="lsw clipboard $arch from Wayland"
to_wayland="lsw clipboard $arch to Wayland"

# a Wayland client owns the clipboard, and the Windows program reads it
start_text_copy "$from_wayland"
ok=
for _ in $(seq 60); do
	[ "$(wl_get_text)" = "$from_wayland" ] && { ok=1; break; }
	sleep 1
done
if [ "$ok" ]; then
	if got=$("$exe" read "$from_wayland" 2>&1); then
		echo "ok   the program read the text of wl-copy"
	else
		fail_msg "the program read [$got] instead of [$from_wayland]"
	fi
else
	fail_msg "wl-copy did not take the clipboard"
fi
stop_copy

# the Windows program owns it, and the Wayland client reads it
if start_serve serve "$to_wayland"; then
	got=
	for _ in $(seq 60); do
		got=$(wl_get_text)
		[ "$got" = "$to_wayland" ] && break
		sleep 1
	done
	if [ "$got" = "$to_wayland" ]; then
		echo "ok   wl-paste read the text of the program"
	else
		fail_msg "wl-paste read [$got] instead of [$to_wayland]"
	fi
	stop_serve
fi

printf '\211PNG\r\n\032\nlsw clipboard %s png' "$arch" > "$tmp/image.png"

# PNG: a Wayland client owns the clipboard, and the Windows program reads it
start_png_copy "$tmp/image.png"
ok=
for _ in $(seq 60); do
	if wl_get_png > "$tmp/out.png" && cmp -s "$tmp/out.png" "$tmp/image.png"; then
		ok=1
		break
	fi
	sleep 1
done
if [ "$ok" ]; then
	if out=$("$exe" read-png "$tmp/image.png" 2>&1); then
		echo "ok   the program read the PNG of wl-copy"
	else
		fail_msg "the program did not read the PNG of wl-copy [$out]"
	fi
else
	fail_msg "wl-copy did not take the PNG clipboard"
fi
stop_copy

# and the other way
if start_serve serve-png "$tmp/image.png"; then
	ok=
	for _ in $(seq 60); do
		if wl_get_png > "$tmp/out.png" && cmp -s "$tmp/out.png" "$tmp/image.png"; then
			ok=1
			break
		fi
		sleep 1
	done
	if [ "$ok" ]; then
		echo "ok   wl-paste read the PNG of the program"
	else
		fail_msg "wl-paste did not read the PNG of the program"
	fi
	stop_serve
fi

echo "clipboard Wayland ($arch-bit): $fail failures"
# 124 and 125 are run.sh's timeout and dead-guest statuses, and 256 failures
# would wrap around to success: keep the failing status in 1..123.
[ "$fail" -eq 0 ] && exit 0
[ "$fail" -lt 124 ] && exit "$fail"
exit 123
