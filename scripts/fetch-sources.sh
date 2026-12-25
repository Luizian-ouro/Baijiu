#!/bin/sh
# Check out Proton's Wine, DXVK and vkd3d-proton at the versions LSW is tested
# with, and apply our patches to Wine.
set -e
. "$(dirname "$0")/versions.sh"

checkout() {	# name url rev
	dir=$SRC/$1
	if [ ! -d "$dir/.git" ]; then
		git init -q "$dir"
		git -C "$dir" remote add origin "$2"
	fi
	git -C "$dir" cat-file -e "$3^{commit}" 2>/dev/null ||
		git -C "$dir" fetch -q --depth 1 origin "$3"
}

# .NET (wine-mono) and HTML (wine-gecko) support
fetch() {	# path sha256
	file=$SRC/dl/${1##*/}
	[ -f "$file" ] || curl -fL -o "$file" "$WINEHQ/$1"
	echo "$2  $file" | sha256sum -c --quiet - || { rm -f "$file"; exit 1; }
}

mkdir -p "$SRC/dl"
if [ -z "$LSW_NO_ADDONS" ]; then
	fetch "$MONO" "$MONO_SHA"
	fetch "$GECKO32" "$GECKO32_SHA"
	fetch "$GECKO64" "$GECKO64_SHA"
fi
for p in "dxvk $DXVK_URL $DXVK_REV" "vkd3d-proton $VKD3D_URL $VKD3D_REV"; do
	# shellcheck disable=SC2086
	set -- $p
	checkout "$@"
	git -C "$SRC/$1" checkout -q "$3"
	git -C "$SRC/$1" submodule update --init --recursive --depth 1
done

checkout wine "$WINE_URL" "$WINE_REV"
cd "$SRC/wine"
if [ -n "$(git status --porcelain --untracked-files=no)" ] && [ "$1" != -f ]; then
	echo "$SRC/wine has local changes, not touching it" >&2
	exit 1
fi
git checkout -q -B lsw "$WINE_REV"
git -c user.name=lsw -c user.email=lsw@localhost am -q "$top"/patches/wine/*.patch
cmp include/wine/lsw.h "$top/include/uapi/lsw.h"
cmp include/wine/lsw_fast.h "$top/lib/lsw_fast.h"
"$top/scripts/update-vkd3d.sh" "$SRC/wine"
./autogen.sh	# files that Wine generates and Proton does not commit
