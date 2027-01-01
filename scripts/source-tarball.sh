#!/bin/sh
# The source tarball of a release: a git archive of one commit, with a fixed
# top-level directory, the commit's own timestamps and no gzip timestamp, so
# that the same commit makes the same bytes with the same git and gzip.
#
#   source-tarball.sh [--out DIR] [REF]
#
# REF defaults to the tag of this version (v$version) when it exists, and HEAD
# otherwise.  The output is DIR/baijiu-<version>.tar.gz and a .sha256 next to
# it, named the way package-portable.sh names its own.
set -e
. "$(dirname "$0")/versions.sh"
out=${LSW_BUNDLE_OUT:-$OBJ/dist}
ref=

while [ $# -gt 0 ]; do
	case $1 in
	--out) out=$2; shift 2 ;;
	--out=*) out=${1#*=}; shift ;;
	-h|--help)
		echo "usage: $0 [--out DIR] [REF]" >&2
		echo "the source tarball of Baijiu $version, from REF (default: tag v$version, else HEAD)" >&2
		exit 0 ;;
	-*) echo "$0: unknown argument: $1" >&2; exit 2 ;;
	*) ref=$1; shift ;;
	esac
done

if [ -z "$ref" ]; then
	if git -C "$top" rev-parse -q --verify "refs/tags/v$version" >/dev/null; then
		ref=v$version
	else
		ref=HEAD
	fi
fi
git -C "$top" rev-parse -q --verify "$ref^{commit}" >/dev/null 2>&1 || {
	echo "$0: no such revision: $ref" >&2
	exit 2
}
# gzip reads its options from the environment too, and those would show in the bytes
unset GZIP

name=baijiu-$version
mkdir -p "$out"
file=$out/$name.tar.gz
git -C "$top" archive --format=tar --prefix="$name/" "$ref" | gzip -n -9 > "$file"

# the tarball is named for VERSION, so what is inside has to be that version
got=$(tar -xzOf "$file" "$name/VERSION")
if [ "$got" != "$version" ]; then
	echo "$0: $ref has VERSION $got, not $version" >&2
	rm -f "$file"
	exit 1
fi

( cd "$out" && sha256sum "$name.tar.gz" > "$name.tar.gz.sha256" )
echo "source: $file ($(git -C "$top" rev-parse --short "$ref"))"
