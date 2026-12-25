#!/bin/sh
# Install Wine, DXVK, vkd3d-proton and the .NET and HTML packages to $LSW_ROOT
# (/opt/lsw).
set -e
. "$(dirname "$0")/versions.sh"
root=$DESTDIR$PREFIX

# STRIP=1 leaves the debugging information out
make -C "$OBJ/wine" install-lib DESTDIR="$DESTDIR" ${STRIP:+INSTALL_PROGRAM_FLAGS=-s} >/dev/null

# next to Wine's own DLLs; the patched loader prefers these
for arch in x86_64 i386; do
	mkdir -p "$root/lib/wine/dxvk/$arch-windows"
	for f in "$OBJ/d3d/dxvk-$arch"/out/bin/*.dll "$OBJ/d3d/vkd3d-proton-$arch"/out/bin/*.dll; do
		[ -f "$f" ] || continue
		cp "$f" "$root/lib/wine/dxvk/$arch-windows/"
		# only DLLs with this mark are looked up outside the prefix
		"$OBJ/wine/tools/winebuild/winebuild" --builtin \
			"$root/lib/wine/dxvk/$arch-windows/${f##*/}"
	done
done

# without these, programs that need .NET or show HTML do not run
unpack() {	# file directory
	[ -f "$SRC/dl/$1" ] || return 0
	mkdir -p "$root/share/wine/$2"
	tar -xf "$SRC/dl/$1" -C "$root/share/wine/$2" --no-same-owner
}
unpack "${MONO##*/}" mono
unpack "${GECKO32##*/}" gecko
unpack "${GECKO64##*/}" gecko
