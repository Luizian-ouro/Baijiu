#!/bin/sh
# Download the CCADB certificate lists and build the store of roots that vouch
# for signed programs, src/dl/signing-roots.sst.  This is not an addon: it is
# fetched even with LSW_NO_ADDONS set.
set -e
. "$(dirname "$0")/versions.sh"
mkdir -p "$SRC/dl"

# the roots that vouch for signed programs; nobody keeps old versions of this list,
# so don't give up without it
if [ "$SRC/dl/signing-roots.sst" -nt "$top/scripts/signing-roots.txt" ]; then
	exit 0
fi
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
if (for decade in $CCADB_DECADES; do
	curl -fsSL -o "$tmp/$decade.csv" "$CCADB?NotBeforeDecade=$decade" || exit 1
done) && python3 -I "$top/scripts/signing-roots.py" build "$top/scripts/signing-roots.txt" \
	"$SRC/dl/signing-roots.sst" "$tmp"/*.csv; then
	:
else
	echo "warning: no list of roots for signed programs, many will count as untrusted" >&2
fi
