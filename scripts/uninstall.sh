#!/bin/sh
# Undo install-module.sh and install-user.sh.  Prefixes, with the programs
# installed in them, stay.
set -e
. "$(dirname "$0")/versions.sh"
version=$(cat "$top/VERSION")
modprobe -r lsw 2>/dev/null || echo "lsw.ko is in use or not loaded" >&2
if command -v dkms >/dev/null; then
	dkms remove "lsw/$version" --all || true
else
	find /lib/modules -name 'lsw.ko*' -delete
	depmod -a
fi
rm -f /usr/bin/lsw /usr/bin/lsw-session /usr/lib/modules-load.d/lsw.conf \
	/usr/share/applications/lsw.desktop /usr/lib/systemd/user/lsw-session@.service
if [ -d "/usr/src/lsw-$version" ]; then
	rm -r "/usr/src/lsw-$version"
fi
# only what install-user.sh made, which is never a directory shared with others
if [ -f "$PREFIX/.lsw-install" ]; then
	rm -r "$PREFIX/bin" "$PREFIX/lib" "$PREFIX/share" "$PREFIX/.lsw-install"
	rmdir "$PREFIX" 2>/dev/null || echo "$PREFIX has other files, keeping those" >&2
fi
