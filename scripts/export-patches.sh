#!/bin/sh
# For developers: turn the commits on branch "lsw" of a Wine checkout into
# patches/wine.  Files that autogen.sh generates are left out.  update-vkd3d.sh
# makes libs/vkd3d, so commits that only change that go into patches/vkd3d.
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
rm -f "$top"/patches/wine/*.patch "$top"/patches/vkd3d/*.patch
generated="libs/vkd3d configure include/config.h.in include/wine/server_protocol.h server/request_handlers.h
	server/request_trace.h dlls/ntdll/ntsyscalls.h dlls/win32u/win32syscalls.h include/wine/vulkan.h
	dlls/vulkan-1/vulkan-1.spec dlls/winevulkan/loader_thunks.[ch] dlls/winevulkan/vulkan_thunks.[ch]
	dlls/winevulkan/winevulkan.json dlls/winevulkan/winevulkan.spec"
set -f	# the patterns are for git
set -- .
for f in $generated; do set -- "$@" ":(exclude)$f"; done
set +f

n=1 v=1
for c in $commits; do
	case $(git -C "$wine" log -1 --format=%s "$c") in
	"generated files"* | "configure: Update generated files"*) continue ;;
	esac
	if ! git -C "$wine" diff-tree --no-commit-id --name-only -r "$c" | grep -qv '^libs/vkd3d/'; then
		git -C "$wine" format-patch -q --zero-commit -N -1 --start-number "$v" -o "$top/patches/vkd3d" "$c"
		v=$((v + 1))
		continue
	fi
	git -C "$wine" format-patch -q --zero-commit -N -1 --start-number "$n" \
		-o "$top/patches/wine" "$c" -- "$@"
	n=$((n + 1))
done

# They have to apply, and to make the same files
GIT_INDEX_FILE=$(mktemp) && export GIT_INDEX_FILE
git -C "$wine" read-tree "$WINE_REV"
for p in "$top"/patches/wine/*.patch; do
	git -C "$wine" apply --cached --whitespace=nowarn "$p" || { echo "$p doesn't apply" >&2; exit 1; }
done
others=$(git -C "$wine" diff-index --cached --name-only HEAD -- "$@")
rm "$GIT_INDEX_FILE"
unset GIT_INDEX_FILE
[ -z "$others" ] || { echo "missing in the patches: $others" >&2; exit 1; }

cmp "$wine/include/wine/lsw.h" "$top/include/uapi/lsw.h"
cmp "$wine/include/wine/lsw_hw.h" "$top/include/uapi/lsw_hw.h"
cmp "$wine/include/wine/lsw_fast.h" "$top/lib/lsw_fast.h"
ls "$top/patches/wine"
