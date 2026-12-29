#!/bin/sh
# Install lsw.ko for the running kernel (and, with DKMS, for later ones), have
# it loaded at boot, and install the lsw command.  As root.
set -e
. "$(dirname "$0")/versions.sh"
version=$(cat "$top/VERSION")
bindir=$DESTDIR/usr/bin

src=$DESTDIR/usr/src/lsw-$version
mkdir -p "$src/kernel" "$src/include/uapi"
cp "$top"/kernel/*.[ch] "$top/kernel/Kbuild" "$top/kernel/Makefile" "$src/kernel/"
cp "$top"/include/uapi/*.h "$src/include/uapi/"
sed "s/@VERSION@/$version/" "$top/packaging/dkms.conf.in" > "$src/dkms.conf"

make -C "$top/tools" O="$OBJ/tools" LSW_ROOT="$PREFIX" LSW_VERSION="$version"
install -D -m 755 "$OBJ/tools/lsw" "$bindir/lsw"
install -D -m 755 "$OBJ/tools/lsw-session" "$bindir/lsw-session"
install -D -m 644 "$top/packaging/lsw-session@.service" "$DESTDIR/usr/lib/systemd/user/lsw-session@.service"
install -D -m 644 "$top/packaging/modules-load.conf" "$DESTDIR/usr/lib/modules-load.d/lsw.conf"
install -D -m 644 "$top/packaging/lsw.desktop" "$DESTDIR/usr/share/applications/lsw.desktop"

# when building a package, that is all; its scripts do the rest
[ -z "$DESTDIR" ] || exit 0

kernel=${KVER:-$(uname -r)}
if command -v dkms >/dev/null; then
	dkms remove "lsw/$version" --all >/dev/null 2>&1 || true
	dkms add "lsw/$version"
	dkms install "lsw/$version" -k "$kernel"
else
	echo "DKMS is not installed: lsw.ko will have to be rebuilt after kernel updates" >&2
	make -C "$src/kernel" KVER="$kernel" modules_install
	make -C "$src/kernel" KVER="$kernel" clean
fi
if [ "$kernel" = "$(uname -r)" ]; then
	modprobe -r lsw 2>/dev/null || true
	modprobe lsw
	lsw status
fi
