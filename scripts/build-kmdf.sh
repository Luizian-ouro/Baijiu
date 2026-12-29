#!/bin/sh
# Build Microsoft's Kernel-Mode Driver Framework, Wdf01000.sys, for both
# architectures.  It also serves drivers for UMDF 2, see wudfx02000.dll of
# LSW's Wine.  Needs a finished Wine build for its tools.
set -e
. "$(dirname "$0")/versions.sh"
[ -x "$OBJ/wine/tools/winebuild/winebuild" ] || { echo "build Wine first (scripts/build-wine.sh)" >&2; exit 1; }

# The sources are written for Windows: file names in #include lines are not in
# the case that the files have, and some have backslashes.  The files that a
# trace preprocessor would make do not exist.
#
# Every version of the sources and patches gets a directory of its own.
id=$({ echo "$KMDF_REV"; cat "$0" "$top"/patches/kmdf/*.patch; } | sha256sum | cut -c1-12)
src=$OBJ/kmdf/src-$id
if [ ! -d "$src" ]; then
	mkdir -p "$OBJ/kmdf"
	new=$(mktemp -d "$OBJ/kmdf/new.XXXXXX")
	# the sources of the commit that fetch-sources.sh unpacked, which is why
	# this is a copy and not a git archive: a tarball has no commit to name
	tar -c -C "$SRC/kmdf/src" framework/kmdf framework/shared publicinc/wdf/kmdf \
		publicinc/wdf/umdf/2.33 | tar -x -C "$new"
	find "$new" -depth -mindepth 1 -name '*[A-Z]*' | while read -r f; do
		mv "$f" "${f%/*}/$(echo "${f##*/}" | tr '[:upper:]' '[:lower:]')"
	done
	grep -rlZE '^[[:space:]]*#[[:space:]]*include' "$new" | xargs -0 sed -i -E \
		'/^[[:space:]]*#[[:space:]]*include/{
			s/([<"])([^>"]*)([>"])/\1\L\2\E\3/
			:a
			s,(include[[:space:]]*[<"][^>"]*)\\,\1/,
			ta
			s,^.*\.tmh[">],// &,
		}'
	for p in "$top"/patches/kmdf/*.patch; do
		patch -s -d "$new" -p1 < "$p"
	done
	touch "$new/prepared"	# newer than what was built from other versions
	chmod 755 "$new"
	mv "$new" "$src"
fi
ln -sfn "src-$id" "$OBJ/kmdf/src"	# for the tests
make -C "$top/kmdf" -j "$JOBS" O="$OBJ/kmdf" SRC="$src" WINE="$OBJ/wine" WINESRC="$SRC/wine"
