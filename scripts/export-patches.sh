#!/bin/sh
# For developers: turn the commits on branch "lsw" of a Wine checkout into
# patches/wine.  Commits that only hold generated files are left out, and so is
# libs/vkd3d, which update-vkd3d.sh makes.
#
#   export-patches.sh [checkout]
set -e
. "$(dirname "$0")/versions.sh"
wine=${1:-$SRC/wine}
# only delete the old ones when there are new ones
commits=$(git -C "$wine" rev-list --reverse "$WINE_REV..HEAD") && [ -n "$commits" ] || {
	echo "usage: export-patches.sh [checkout]; $wine has no commits on top of $WINE_REV" >&2
	exit 1
}
rm -f "$top"/patches/wine/*.patch
n=1
for c in $commits; do
	case $(git -C "$wine" log -1 --format=%s "$c") in
	"generated files"*) continue ;;
	esac
	git -C "$wine" format-patch -q --zero-commit -N -1 --start-number "$n" \
		-o "$top/patches/wine" "$c" -- . ':(exclude)libs/vkd3d'
	n=$((n + 1))
done
cmp "$wine/include/wine/lsw.h" "$top/include/uapi/lsw.h"
cmp "$wine/include/wine/lsw_hw.h" "$top/include/uapi/lsw_hw.h"
cmp "$wine/include/wine/lsw_fast.h" "$top/lib/lsw_fast.h"
ls "$top/patches/wine"
