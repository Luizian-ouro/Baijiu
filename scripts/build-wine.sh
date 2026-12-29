#!/bin/sh
# Build Proton's Wine with the LSW patches.  Arguments are passed to configure.
set -e
. "$(dirname "$0")/versions.sh"

# Proton's use of FFmpeg depends on internals of the copy it bundles; without it,
# media goes through GStreamer.
mkdir -p "$OBJ/wine"
cd "$OBJ/wine"

# configure looks for the OpenCL headers, but not for the library
if echo 'int main(void) { return 0; }' | "${CC:-cc}" -x c - -lOpenCL -o /dev/null 2>/dev/null; then
	export OPENCL_LIBS=-lOpenCL
else
	set -- --without-opencl "$@"
fi

[ -f Makefile ] ||
	"$SRC/wine/configure" --prefix="$PREFIX/current" --enable-archs=i386,x86_64 --disable-tests --without-ffmpeg \
		CFLAGS="${CFLAGS:--O2 -g}" CROSSCFLAGS="${CROSSCFLAGS:--O2 -g}" "$@"
make -j "$JOBS"

# Wine leaves out what it does not find the libraries for
if grep -q "won't be supported" config.log; then
	echo "Built without:"
	sed -n "s/^configure:[0-9]*: \\(.*won't be supported.*\\)/  \\1/p" config.log
fi
