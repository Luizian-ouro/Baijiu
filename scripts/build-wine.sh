#!/bin/sh
# Build Proton's Wine with the LSW patches.  Arguments are passed to configure.
set -e
. "$(dirname "$0")/versions.sh"

mkdir -p "$OBJ/wine"
cd "$OBJ/wine"
[ -f Makefile ] ||
	"$SRC/wine/configure" --prefix="$PREFIX" --enable-archs=i386,x86_64 --disable-tests \
		CFLAGS="${CFLAGS:--O2 -g}" CROSSCFLAGS="${CROSSCFLAGS:--O2 -g}" "$@"
make -j "$JOBS"

# Wine leaves out what it does not find the libraries for
if grep -q "won't be supported" config.log; then
	echo "Built without:"
	sed -n "s/^configure:[0-9]*: \\(.*won't be supported.*\\)/  \\1/p" config.log
fi
