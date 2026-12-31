#!/bin/bash
# The portable bundle: package an installed tree, install it for one user, run
# a program through the installed command, and uninstall it again.
#
# Needs a built Wine and an installed tree; without one it exits 2, as the
# other suites do.  It copies the tree twice, so it runs on a machine with
# disk, not inside the emulator (whose /tmp is memory).
top=$(cd "$(dirname "$0")/.." && pwd)
version=$(cat "$top/VERSION")
stage=${LSW_STAGE:-}

if [ -z "$stage" ]; then
	for s in "$top/build/stage3/opt/lsw/current" "$top/build/wineroot/opt/lsw/current" \
	         /opt/lsw/current; do
		[ -x "$s/bin/lsw" ] && { stage=$s; break; }
	done
fi
[ -n "$stage" ] || { echo "SKIP: no installed Baijiu tree; set LSW_STAGE"; exit 2; }

t=$(mktemp -d "${TMPDIR:-/tmp}/baijiu-package.XXXXXX")
cleanup()
{
	if [ -d "$t/data/baijiu/current" ]; then
		WINEPREFIX="$t/prefix" "$t/data/baijiu/current/bin/wineserver" -k >/dev/null 2>&1
	fi
	rm -rf "$t"
}
trap cleanup EXIT
status=0

check() {	# name command...
	local name=$1

	shift
	if "$@" >/dev/null 2>&1; then
		echo "PASS $name"
	else
		echo "FAIL $name"
		status=1
	fi
}

out=$t/bundle
if ! "$top/scripts/package-portable.sh" --stage "$stage" --out "$out" --no-tar >"$t/package.log" 2>&1; then
	echo "FAIL package"
	tail -n 10 "$t/package.log" | sed 's/^/     /'
	exit 1
fi
check "the launcher is there" test -x "$out/baijiu-$version/bin/baijiu"
check "and install.sh" test -x "$out/baijiu-$version/install.sh"
check "and Wine" test -x "$out/baijiu-$version/bin/wine"
check "and the licences" test -f "$out/baijiu-$version/LICENSES/Wine-LGPL-2.1"
check "and the sources list" test -f "$out/baijiu-$version/LICENSES/SOURCES.txt"

export HOME=$t/home
mkdir -p "$HOME"
if ! env -u XDG_DATA_HOME -u XDG_CONFIG_HOME "$out/baijiu-$version/install.sh" \
	--prefix "$t/data/baijiu" --bin "$t/bin" --no-session >"$t/install.log" 2>&1; then
	echo "FAIL install"
	tail -n 10 "$t/install.log" | sed 's/^/     /'
	exit 1
fi
check "the version is in place" test -d "$t/data/baijiu/$version"
check "the command is a link into it" test "$(readlink "$t/bin/baijiu")" = "$t/data/baijiu/current/bin/baijiu"
check "the desktop file runs the command" grep -q "Exec=$t/data/baijiu/current/bin/baijiu %f" \
	"$HOME/.local/share/applications/baijiu.desktop"

# the session unit must have the name lsw looks for, and the install's prefixes
mkdir -p "$t/fakebin"
printf '#!/bin/sh\nexit 0\n' > "$t/fakebin/systemctl"
chmod +x "$t/fakebin/systemctl"
if PATH="$t/fakebin:$PATH" env -u XDG_DATA_HOME -u XDG_CONFIG_HOME "$out/baijiu-$version/install.sh" \
	--prefix "$t/data2/baijiu" --bin "$t/bin2" >"$t/install2.log" 2>&1; then
	check "the session unit is named for lsw" test -f "$HOME/.config/systemd/user/lsw-session@.service"
	check "and starts the installed session" grep -q \
		"ExecStart=$t/data2/baijiu/current/bin/lsw-session --prefix $HOME/.local/share/lsw/prefixes/%i" \
		"$HOME/.config/systemd/user/lsw-session@.service"
else
	echo "FAIL install with the session"
	tail -n 10 "$t/install2.log" | sed 's/^/     /'
	status=1
fi

if HOME=$HOME WINEPREFIX=$t/prefix timeout 180 "$t/bin/baijiu" wine cmd /c exit >"$t/run.log" 2>&1; then
	echo "PASS a program runs through the installed command"
else
	echo "FAIL a program runs through the installed command"
	tail -n 10 "$t/run.log" | sed 's/^/     /'
	status=1
fi
WINEPREFIX=$t/prefix "$t/data/baijiu/current/bin/wineserver" -k >/dev/null 2>&1

if ! env -u XDG_DATA_HOME -u XDG_CONFIG_HOME "$t/data/baijiu/$version/install.sh" \
	--prefix "$t/data/baijiu" --bin "$t/bin" --uninstall >"$t/uninstall.log" 2>&1; then
	echo "FAIL uninstall"
	tail -n 10 "$t/uninstall.log" | sed 's/^/     /'
	status=1
fi
check "uninstall removed the version" test ! -e "$t/data/baijiu/$version"
check "and the command" test ! -e "$t/bin/baijiu"
check "and the desktop file" test ! -e "$HOME/.local/share/applications/baijiu.desktop"

exit $status
