#!/bin/sh
# Build Proton's Wine with the LSW patches.
set -e
. "$(dirname "$0")/versions.sh"

mkdir -p "$OBJ/wine"
cd "$OBJ/wine"
[ -f Makefile ] ||
	"$SRC/wine/configure" --prefix="$PREFIX" --enable-archs=i386,x86_64 --disable-tests \
		--without-capi --without-cups --without-gphoto --without-krb5 --without-netapi \
		--without-opencl --without-oss --without-pcap --without-pcsclite --without-sane \
		--without-v4l2 CFLAGS="${CFLAGS:--O2 -g}" CROSSCFLAGS="${CROSSCFLAGS:--O2 -g}" "$@"
make -j "$JOBS"
