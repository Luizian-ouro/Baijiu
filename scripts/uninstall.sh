#!/bin/sh
# Undo install-module.sh and install-user.sh.  Prefixes, with the programs
# installed in them, stay.
#
#   uninstall.sh [--force]
#
# While a session of a prefix runs, it refuses to do anything: programs would
# be left without the Wine that they were started from.  --force ends them.
set -e
. "$(dirname "$0")/versions.sh"
force=
case $1 in
--force) force=1 ;;
"") ;;
*) echo "usage: uninstall.sh [--force]" >&2; exit 1 ;;
esac

if [ -z "$force" ] && { pgrep -x bju-session >/dev/null 2>&1 || pgrep -x lsw-session >/dev/null 2>&1; }; then
	echo "a session of a prefix is running; use --force to end it" >&2
	exit 2
fi
if [ -n "$force" ]; then
	pkill -x bju-session 2>/dev/null || true
	pkill -x lsw-session 2>/dev/null || true
fi

if command -v dkms >/dev/null; then
	dkms remove "lsw/$version" --all >/dev/null 2>&1 || dkms remove "lsw/$version" --all || true
fi
modprobe -r lsw 2>/dev/null || echo "lsw.ko is in use or not loaded" >&2

# every version, and the link that says which one was in use
for d in "$DESTDIR$PREFIX"/*; do
	[ -e "$d" ] || [ -L "$d" ] || continue
	rm -rf "$d"
done
rmdir "$DESTDIR$PREFIX" 2>/dev/null || true

rm -rf "$DESTDIR/usr/share/steam/compatibilitytools.d/lsw"
rm -f "$DESTDIR/usr/bin/bju" "$DESTDIR/usr/bin/bju-session" \
	"$DESTDIR/usr/bin/lsw" "$DESTDIR/usr/bin/lsw-session" \
	"$DESTDIR/usr/lib/modules-load.d/lsw.conf" \
	"$DESTDIR/usr/share/applications/bju.desktop" "$DESTDIR/usr/share/applications/lsw.desktop" \
	"$DESTDIR/usr/lib/systemd/user/lsw-session@.service" \
	"$DESTDIR/usr/lib/systemd/system/lsw-net-reconcile.service" \
	"$DESTDIR/usr/lib/systemd/system/sysinit.target.wants/lsw-net-reconcile.service" \
	"$DESTDIR/etc/modprobe.d/lsw.conf" \
	"$DESTDIR/etc/udev/rules.d/70-lsw.rules"
rmdir "$DESTDIR/usr/lib/systemd/system/sysinit.target.wants" 2>/dev/null || true
rm -rf "$DESTDIR/usr/src"/lsw-*
if [ -z "$DESTDIR" ]; then
	find /lib/modules -name 'lsw.ko*' -delete 2>/dev/null || true
	depmod -a 2>/dev/null || true
fi
if [ -d "$DESTDIR$PREFIX" ] && [ -n "$(ls -A "$DESTDIR$PREFIX" 2>/dev/null)" ]; then
	echo "$DESTDIR$PREFIX has files that this script does not remove:" >&2
	ls -A "$DESTDIR$PREFIX" >&2
fi
