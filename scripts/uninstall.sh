#!/bin/sh
# Undo install-module.sh and build-wine.sh.  Prefixes, with the programs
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
rm -f /usr/bin/lsw /usr/lib/modules-load.d/lsw.conf /usr/share/applications/lsw.desktop
if [ -d "/usr/src/lsw-$version" ]; then
	rm -r "/usr/src/lsw-$version"
fi
if [ -x "$PREFIX/bin/wineserver" ]; then
	rm -r "$PREFIX/bin" "$PREFIX/lib/wine" "$PREFIX/share/wine"
	rmdir "$PREFIX/lib" "$PREFIX/share" "$PREFIX" 2>/dev/null || true
fi
