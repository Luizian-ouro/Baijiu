#!/bin/sh
# Get the sources that LSW is built from: Wine, DXVK, vkd3d-proton, dxvk-nvapi
# and the driver framework, at the versions that versions.sh pins, with our
# patches applied.
#
#   fetch-sources.sh [-f]
#
# A tarball whose SHA-256 is not the one in versions.sh is not used: the
# digests are what was tested, and -f does not change that.  DXVK,
# vkd3d-proton and dxvk-nvapi have submodules, so theirs is a clone, and what
# is checked is the commit that it is at.
set -e
force=$1
. "$(dirname "$0")/versions.sh"
me=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$SRC/dl"

# The Wine patches are applied with git am, which makes commits; a CI runner
# has no identity of its own.  An identity that the caller set is kept.
export GIT_AUTHOR_NAME=${GIT_AUTHOR_NAME:-lsw}
export GIT_AUTHOR_EMAIL=${GIT_AUTHOR_EMAIL:-lsw@localhost}
export GIT_COMMITTER_NAME=${GIT_COMMITTER_NAME:-lsw}
export GIT_COMMITTER_EMAIL=${GIT_COMMITTER_EMAIL:-lsw@localhost}

# A download that is not what was pinned stops everything, with both digests.
verify() {	# file sha256
	got=$(sha256sum "$1" | cut -d' ' -f1)
	if [ "$got" != "$2" ]; then
		rm -f "$1"
		echo "$1 is not what was pinned:" >&2
		echo "  expected $2" >&2
		echo "  got      $got" >&2
		exit 3
	fi
}

# .NET (wine-mono), HTML (wine-gecko) and Unicode (ICU) support, and fonts
addon() {	# url sha256 [file]
	file=$SRC/dl/${3:-${1##*/}}
	[ -f "$file" ] || curl -fsSL -o "$file" "$1"
	verify "$file" "$2"
}

# The tarball of a commit, which is a git archive of its tree.
tarball() {	# name url rev sha256
	file=$SRC/dl/$1-$3.tar.gz
	[ -f "$file" ] || curl -fsSL -o "$file" "${2%.git}/archive/$3.tar.gz"
	verify "$file" "$4"
	echo "$file"
}

if [ -z "$LSW_NO_ADDONS" ]; then
	addon "$WINEHQ/$MONO" "$MONO_SHA"
	addon "$WINEHQ/$GECKO32" "$GECKO32_SHA"
	addon "$WINEHQ/$GECKO64" "$GECKO64_SHA"
	addon "$PROTON_RAW/$ICU32" "$ICU32_SHA"
	addon "$PROTON_RAW/$ICU64" "$ICU64_SHA"
	addon "$LIBERATION" "$LIBERATION_SHA"
	addon "$ICONS_RAW/$ICONS" "$ICONS_SHA"
	addon "$ICONS_RAW/LICENSE.md" "$ICONS_LICENSE_SHA" LICENSE.uno-fonts

	# the roots that vouch for signed programs; nobody keeps old versions of this list,
	# so don't give up without it
	if [ ! "$SRC/dl/signing-roots.sst" -nt "$top/scripts/signing-roots.txt" ]; then
		tmp=$(mktemp -d)
		trap 'rm -rf "$tmp"' EXIT
		(for decade in $CCADB_DECADES; do
			curl -fsSL -o "$tmp/$decade.csv" "$CCADB?NotBeforeDecade=$decade" || exit 1
		done) && python3 -I "$top/scripts/signing-roots.py" build "$top/scripts/signing-roots.txt" \
			"$SRC/dl/signing-roots.sst" "$tmp"/*.csv ||
			echo "warning: no list of roots for signed programs, many will count as untrusted" >&2
		rm -r "$tmp"
	fi
fi

# What a tree of ours is: the pins and the patches, and nothing else.
series() {	# tarball patches
	{ echo "$1"; cat "$2"/*.patch 2>/dev/null; } | sha256sum | cut -d' ' -f1
}

patched() {	# name rev tarball patches
	[ -f "$SRC/$1/.lsw-patched" ] && [ "$(cat "$SRC/$1/.lsw-patched")" = "$(series "$3" "$4")" ]
}

# Is a clone one that this script left behind?  Then the difference from HEAD is
# what it wrote into .git/lsw.diff, or there is none.
ours_clone() {	# name
	dir=$SRC/$1
	[ -d "$dir/.git" ] || return 0
	if git -C "$dir" diff HEAD 2>/dev/null | cmp -s - "$dir/.git/lsw.diff" ||
	   git -C "$dir" diff --quiet HEAD 2>/dev/null ||
	   ! git -C "$dir" rev-parse -q --verify HEAD >/dev/null || [ "$force" = -f ]; then
		return 0
	fi
	echo "$dir has local changes; use -f to discard them" >&2
	return 1
}

# And is an unpacked tarball one that this script left?  It says so in a ref.
ours_tree() {	# name
	dir=$SRC/$1
	[ -d "$dir/.git" ] || return 0
	[ -z "$(git -C "$dir" status --porcelain --untracked-files=no 2>/dev/null)" ] &&
		[ "$(git -C "$dir" rev-parse -q --verify HEAD 2>/dev/null)" = \
		  "$(git -C "$dir" rev-parse -q --verify refs/lsw/fetched 2>/dev/null)" ] &&
		[ -n "$(git -C "$dir" rev-parse -q --verify refs/lsw/fetched 2>/dev/null)" ] && return 0
	[ "$force" = -f ] && return 0
	echo "$dir has changes that this script did not make; use -f to discard them" >&2
	return 1
}

unpack() {	# name rev tarball
	rm -rf "$SRC/$1"
	mkdir -p "$SRC/$1"
	tar -xzf "$3" -C "$SRC/$1" --strip-components=1 --no-same-owner
	git -C "$SRC/$1" init -q
	git -C "$SRC/$1" add -A
	git -C "$SRC/$1" -c user.name=lsw -c user.email=lsw@localhost \
		commit -q -m "$1 at $2"
	git -C "$SRC/$1" update-ref refs/lsw/fetched HEAD
}

# DXVK, vkd3d-proton and dxvk-nvapi: a clone, because of their submodules.
for p in "dxvk $DXVK_URL $DXVK_REV" "vkd3d-proton $VKD3D_URL $VKD3D_REV" \
	 "dxvk-nvapi $NVAPI_URL $NVAPI_REV"; do
	# shellcheck disable=SC2086
	set -- $p
	dir=$SRC/$1
	if [ ! -d "$dir/.git" ]; then
		git init -q "$dir"
		git -C "$dir" remote add origin "$2"
	fi
	git -C "$dir" cat-file -e "$3^{commit}" 2>/dev/null ||
		git -C "$dir" fetch -q --depth 1 origin "$3"
	ours_clone "$1" || exit 1
	git -C "$dir" reset -q --hard
	git -C "$dir" checkout -q -f "$3"
	git -C "$dir" submodule update --init --recursive --depth 1
	# $3 may name a tag, and then the commit that it stands for is what is wanted
	[ "$(git -C "$dir" rev-parse -q --verify HEAD)" = "$(git -C "$dir" rev-parse -q --verify "$3^{commit}")" ] || {
		echo "$dir is not at $3" >&2
		echo "  it is at $(git -C "$dir" rev-parse -q --verify HEAD)" >&2
		exit 3
	}
	for p in "$me/../patches/$1"/*.patch; do
		[ -f "$p" ] || continue
		echo "applying ${p##*/}"
		git -C "$dir" apply --index "$p"
	done
	git -C "$dir" diff HEAD > "$dir/.git/lsw.diff"
done

# The driver framework: a tarball too.  Its patches are for the copy that
# scripts/build-kmdf.sh makes of it, not for the sources themselves.
kmdf=$(tarball kmdf "$KMDF_URL" "$KMDF_REV" "$SHA256_KMDF")
if [ ! -f "$SRC/kmdf/src/publicinc/wdf/kmdf/1.33/wdfdevice.h" ]; then
	ours_tree kmdf || exit 1
	unpack kmdf "$KMDF_REV" "$kmdf"
fi

# Wine: a tarball of the commit, then the patches, then what Wine generates.
wine=$(tarball wine "$WINE_URL" "$WINE_REV" "$SHA256_WINE")
if ! patched wine "$WINE_REV" "$wine" "$me/../patches/wine"; then
	ours_tree wine || exit 1
	unpack wine "$WINE_REV" "$wine"
	git -C "$SRC/wine" am -q "$me"/../patches/wine/*.patch
	cd "$SRC/wine"
	cmp include/wine/lsw.h "$me/../include/uapi/lsw.h"
	cmp include/wine/lsw_hw.h "$me/../include/uapi/lsw_hw.h"
	cmp include/wine/lsw_fast.h "$me/../lib/lsw_fast.h"
	"$me/update-vkd3d.sh" "$SRC/wine"
	./autogen.sh	# files that Wine generates and Proton does not commit
	git add -A
	git -c user.name=lsw -c user.email=lsw@localhost commit -q -m "generated files"
	git update-ref refs/lsw/fetched HEAD
	series "$wine" "$me/../patches/wine" > "$SRC/wine/.lsw-patched"
fi
