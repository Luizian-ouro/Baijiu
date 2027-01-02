#!/bin/sh
# Install lsw.ko for the running kernel (and, with DKMS, for later ones), have
# it loaded at boot, and install the lsw command into its version.  As root.
set -e
. "$(dirname "$0")/versions.sh"
bindir=$DESTDIR$PREFIX/$version/bin

src=$DESTDIR/usr/src/lsw-$version
mkdir -p "$src/kernel" "$src/include/uapi"
cp "$top"/kernel/*.[ch] "$top/kernel/Kbuild" "$top/kernel/Makefile" "$src/kernel/"
cp "$top"/include/uapi/*.h "$src/include/uapi/"
sed "s/@VERSION@/$version/" "$top/packaging/dkms.conf.in" > "$src/dkms.conf"

# The commands follow LSW_TARGET/current -- $PREFIX/current unless an update is
# building into a staging directory -- so that they are the ones of the version
# that is in use, whichever that is.
# the root and the version are compiled in, and make cannot see that they changed
rm -f "$OBJ/tools/bju" "$OBJ/tools/bju-session" "$OBJ/tools/lsw" "$OBJ/tools/lsw-session"
make -C "$top/tools" O="$OBJ/tools" LSW_ROOT="${LSW_TARGET:-$PREFIX}/current" LSW_VERSION="$version"
install -D -m 755 "$OBJ/tools/bju" "$bindir/bju"
install -D -m 755 "$OBJ/tools/bju-session" "$bindir/bju-session"
ln -sfn bju "$bindir/lsw"
ln -sfn bju-session "$bindir/lsw-session"
# an update runs the old launcher, which made only the lsw links
if [ -n "$LSW_TARGET" ]; then
	mkdir -p "$DESTDIR/usr/bin"
	ln -sfn "$PREFIX/current/bin/bju" "$DESTDIR/usr/bin/bju"
	ln -sfn "$PREFIX/current/bin/bju-session" "$DESTDIR/usr/bin/bju-session"
	ln -sfn "$PREFIX/current/bin/lsw" "$DESTDIR/usr/bin/lsw"
	ln -sfn "$PREFIX/current/bin/lsw-session" "$DESTDIR/usr/bin/lsw-session"
fi
install -D -m 644 "$top/packaging/lsw-session@.service" "$DESTDIR/usr/lib/systemd/user/lsw-session@.service"
install -D -m 644 "$top/packaging/lsw-net-reconcile.service" "$DESTDIR/usr/lib/systemd/system/lsw-net-reconcile.service"
install -d "$DESTDIR/usr/lib/systemd/system/sysinit.target.wants"
ln -sfn ../lsw-net-reconcile.service "$DESTDIR/usr/lib/systemd/system/sysinit.target.wants/lsw-net-reconcile.service"
install -D -m 644 "$top/packaging/modules-load.conf" "$DESTDIR/usr/lib/modules-load.d/lsw.conf"
install -D -m 644 "$top/packaging/bju.desktop" "$DESTDIR/usr/share/applications/bju.desktop"
# Steam looks there for compatibility tools
env -u LSW_ROOT "$OBJ/tools/bju" steam install "$DESTDIR/usr/share/steam/compatibilitytools.d" /usr/bin/bju >/dev/null
chmod 755 "$DESTDIR/usr/share/steam/compatibilitytools.d/lsw" 2>/dev/null || true

# when building a package, that is all; its scripts do the rest
if [ -n "$DESTDIR" ]; then
	point_current
	exit 0
fi

kernel=${KVER:-$(uname -r)}
if command -v dkms >/dev/null; then
	dkms remove "lsw/$version" --all >/dev/null 2>&1 || true
	dkms add "lsw/$version"
	dkms install "lsw/$version" -k "$kernel"
else
	echo "DKMS is not installed: lsw.ko will have to be rebuilt after kernel updates" >&2
	# the kernel may have been built with clang, which dkms would have noticed
	make -C "$src/kernel" KVER="$kernel" $(kernel_cc_args "$kernel") modules_install
	make -C "$src/kernel" KVER="$kernel" clean
fi

# last, so that a failure above leaves the version that was in use
point_current
if [ "$kernel" = "$(uname -r)" ]; then
	modprobe -r lsw 2>/dev/null || true
	modprobe lsw
	lsw status
fi
