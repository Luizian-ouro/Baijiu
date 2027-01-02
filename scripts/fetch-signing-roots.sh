#!/bin/sh
# Download the CCADB certificate lists and build the store of roots that vouch
# for signed programs, src/dl/signing-roots.sst.  This is not an addon: it is
# fetched even with LSW_NO_ADDONS set.
#
# A successful build downloads and builds in a temporary directory, replaces the
# store atomically and writes a stamp with the SHA-256 of scripts/signing-roots.txt
# beside it.  While the stamp matches the list, the network is not used.  A
# failed download or build warns and leaves no store: an outdated store and its
# stamp are removed rather than kept silently.
set -e
. "$(dirname "$0")/versions.sh"
mkdir -p "$SRC/dl"
store=$SRC/dl/signing-roots.sst
stamp=$SRC/dl/signing-roots.sst.sha256
list=$top/scripts/signing-roots.txt
hash=$(sha256sum "$list" | cut -d' ' -f1)

# the roots that vouch for signed programs; nobody keeps old versions of this list,
# so don't give up without it
if [ -f "$store" ] && [ -f "$stamp" ] && [ "$(cat "$stamp")" = "$hash" ]; then
	exit 0
fi
had_store=
if [ -e "$store" ] || [ -e "$stamp" ]; then
	had_store=1
fi
tmp=$(mktemp -d "$SRC/dl/.signing-roots.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
if (for decade in $CCADB_DECADES; do
	curl -fsSL -o "$tmp/$decade.csv" "$CCADB?NotBeforeDecade=$decade" || exit 1
done) && python3 -I "$top/scripts/signing-roots.py" build "$list" \
	"$tmp/signing-roots.sst" "$tmp"/*.csv &&
   mv "$tmp/signing-roots.sst" "$store" &&
   printf '%s\n' "$hash" > "$tmp/stamp" &&
   mv "$tmp/stamp" "$stamp"; then
	:
else
	rm -f "$store" "$stamp" "$store.new"
	echo "warning: no list of roots for signed programs, many will count as untrusted" >&2
	[ -z "$had_store" ] ||
		echo "warning: removed the outdated list of roots for signed programs" >&2
fi
