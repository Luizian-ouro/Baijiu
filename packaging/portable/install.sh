#!/bin/sh
# Install a Baijiu bundle for one user: no root, no system paths.
#
#   ./install.sh [--prefix DIR] [--bin DIR] [--no-desktop] [--no-session]
#   ./install.sh --uninstall
#
# The bundle is copied to $prefix/<version>, $prefix/current points at it, and
# $bin/baijiu is a link to its launcher.  The .desktop file makes .exe files
# open with it; the user unit keeps a prefix up, if systemd --user is there.
set -e

here=$(cd "$(dirname "$0")" && pwd -P)
version=@VERSION@
prefix=${XDG_DATA_HOME:-$HOME/.local/share}/baijiu
bindir=$HOME/.local/bin
desktop=1
session=1
uninstall=0

usage() {
	cat <<EOF
usage: $0 [--prefix DIR] [--bin DIR] [--no-desktop] [--no-session]
       $0 --uninstall

  --prefix DIR    where the versions live (default: ~/.local/share/baijiu)
  --bin DIR       where to put the baijiu command (default: ~/.local/bin)
  --no-desktop    do not install the .desktop file or the .exe association
  --no-session    do not install the systemd --user unit for lsw-session
  --uninstall     remove this version, its command and its desktop file
EOF
}

while [ $# -gt 0 ]; do
	case $1 in
	--prefix) prefix=$2; shift 2 ;;
	--prefix=*) prefix=${1#*=}; shift ;;
	--bin) bindir=$2; shift 2 ;;
	--bin=*) bindir=${1#*=}; shift ;;
	--no-desktop) desktop=0; shift ;;
	--no-session) session=0; shift ;;
	--uninstall) uninstall=1; shift ;;
	-h|--help) usage; exit 0 ;;
	*) echo "$0: unknown argument: $1" >&2; usage >&2; exit 2 ;;
	esac
done

apps=${XDG_DATA_HOME:-$HOME/.local/share}/applications
unitdir=${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user
unit=lsw-session@.service
desktop_file=$apps/baijiu.desktop
mimes="application/x-ms-dos-executable application/x-msdownload application/vnd.microsoft.portable-executable"

if [ "$uninstall" = 1 ]; then
	if command -v systemctl >/dev/null 2>&1; then
		systemctl --user disable --now lsw-session@default >/dev/null 2>&1 || true
	fi
	rm -f "$unitdir/$unit" "$desktop_file"
	if [ -L "$bindir/baijiu" ] &&
	   [ "$(readlink "$bindir/baijiu")" = "$prefix/current/bin/baijiu" ]; then
		rm -f "$bindir/baijiu"
	fi
	[ "$(readlink "$prefix/current" 2>/dev/null)" = "$version" ] &&
		rm -f "$prefix/current"
	rm -rf "$prefix/$version"
	command -v update-desktop-database >/dev/null 2>&1 &&
		update-desktop-database "$apps" >/dev/null 2>&1 || true
	if command -v systemctl >/dev/null 2>&1; then
		systemctl --user daemon-reload >/dev/null 2>&1 || true
	fi
	echo "removed Baijiu $version from $prefix (prefixes in ~/.local/share/lsw were kept)"
	exit 0
fi

[ -x "$here/bin/bju" ] || { echo "$0: $here/bin/bju is missing; unpack the bundle completely" >&2; exit 2; }
[ -x "$here/bin/baijiu" ] || { echo "$0: $here/bin/baijiu is missing" >&2; exit 2; }

mkdir -p "$prefix" "$bindir"
# a version that is installed already is replaced; prefixes are not touched
if [ -e "$prefix/$version" ]; then
	mv "$prefix/$version" "$prefix/.$version.old.$$"
fi
cp -a "$here" "$prefix/$version"
rm -rf "$prefix/.$version.old.$$"
ln -sfn "$version" "$prefix/current"
ln -sfn "$prefix/current/bin/baijiu" "$bindir/baijiu"
echo "installed $prefix/$version; the command is $bindir/baijiu"

if [ "$desktop" = 1 ]; then
	mkdir -p "$apps"
	sed "s|@EXEC@|$prefix/current/bin/baijiu|g" "$here/baijiu.desktop.in" > "$desktop_file"
	command -v update-desktop-database >/dev/null 2>&1 &&
		update-desktop-database "$apps" >/dev/null 2>&1 || true
	if command -v xdg-mime >/dev/null 2>&1; then
		for m in $mimes; do
			xdg-mime default baijiu.desktop "$m" >/dev/null 2>&1 || true
		done
	fi
	echo "Windows programs open with $prefix/current/bin/baijiu (double click, or $bindir/baijiu program.exe)"
fi

if [ "$session" = 1 ] && command -v systemctl >/dev/null 2>&1; then
	mkdir -p "$unitdir"
	prefixes=${XDG_DATA_HOME:-$HOME/.local/share}/lsw/prefixes
	sed -e "s|@ROOT@|$prefix/current|g" \
	    -e "s|@EXEC@|$prefix/current/bin/bju-session|g" \
	    -e "s|@PREFIXES@|$prefixes|g" \
		"$here/lsw-session@.service.in" > "$unitdir/$unit"
	if systemctl --user daemon-reload >/dev/null 2>&1 &&
	   systemctl --user enable lsw-session@default >/dev/null 2>&1; then
		echo "a session will start with your login (systemctl --user status lsw-session@default)"
	else
		echo "could not enable the user unit; run: $prefix/current/bin/bju-session --prefix ~/.local/share/lsw/prefixes/default --idle-timeout 600 --foreground &"
	fi
fi

if [ ! -e "$prefix/current/bin/wineserver" ]; then
	echo "warning: this bundle has no Wine; only the launcher and session are here" >&2
fi
