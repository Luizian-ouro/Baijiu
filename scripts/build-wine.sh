#!/bin/sh
# Build Proton's Wine with the LSW patches and install it to $LSW_ROOT.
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
make install-lib DESTDIR="$DESTDIR" ${STRIP:+STRIP=true} >/dev/null

# .NET (wine-mono) and HTML (wine-gecko); without them those programs do not run
share=$DESTDIR$PREFIX/share/wine
fetch() {
	file=$SRC/dl/${1##*/}
	mkdir -p "$SRC/dl" "$3"
	[ -f "$file" ] || curl -fL -o "$file" "$WINEHQ/$1"
	echo "$2  $file" | sha256sum -c -
	tar -xf "$file" -C "$3" --no-same-owner
}
if [ -z "$LSW_NO_ADDONS" ]; then
	fetch "$MONO" "$MONO_SHA" "$share/mono"
	fetch "$GECKO32" "$GECKO32_SHA" "$share/gecko"
	fetch "$GECKO64" "$GECKO64_SHA" "$share/gecko"
fi
