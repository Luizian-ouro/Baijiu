# shellcheck shell=bash
# Sourced by the test scripts: an X server, and a Windows desktop on it.

xserver() {
	command -v Xvfb >/dev/null || return
	mkdir -p /tmp/.X11-unix
	Xvfb :5 -screen 0 1024x768x24 >/dev/null 2>&1 &
	xvfb=$!
	export DISPLAY=:5
}

# Wine gives the desktop 10 seconds to appear, which is not enough for an
# emulated CPU.  Have it there before a test that needs it; it stays for as
# long as notepad does.
desktop() {	# [environment...]
	local i pid
	[ "$DISPLAY" ] || return
	for ((i = 0; i < 300; i++)); do
		# it ends at once if there is no desktop yet
		if ! kill -0 "$pid" 2>/dev/null; then
			env "$@" "$top/build/tools/lsw" wine notepad >/dev/null 2>&1 &
			pid=$!
		fi
		xwininfo -root -tree 2>/dev/null | grep -qi notepad && return
		sleep 1
	done
	echo "no desktop"
}
