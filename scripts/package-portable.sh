#!/bin/sh
# Build a relocatable bundle of an installed Baijiu tree, for one user and no
# root: bin/, lib/ and share/ of a version, the launcher and the session, and
# an install.sh that puts it under ~/.local/share/baijiu.
#
#   package-portable.sh [--stage DIR] [--out DIR] [--no-tar]
#
# --stage is an installed version directory (one with bin/lsw), for example
# build/stage3/opt/lsw/current or /opt/lsw/current.  Without it, this runs
# "make install" into a temporary directory, which needs a built Wine.
set -e
. "$(dirname "$0")/versions.sh"
me=$(cd "$(dirname "$0")" && pwd)
out=${LSW_BUNDLE_OUT:-$OBJ/bundle}
stage=
tar=1

while [ $# -gt 0 ]; do
	case $1 in
	--stage) stage=$2; shift 2 ;;
	--stage=*) stage=${1#*=}; shift ;;
	--out) out=$2; shift 2 ;;
	--out=*) out=${1#*=}; shift ;;
	--no-tar) tar=0; shift ;;
	-h|--help)
		echo "usage: $0 [--stage DIR] [--out DIR] [--no-tar]" >&2
		exit 0 ;;
	*) echo "$0: unknown argument: $1" >&2; exit 2 ;;
	esac
done

mkdir -p "$out"
auto=
if [ -z "$stage" ]; then
	[ -x "$OBJ/wine/loader/wine" ] || {
		echo "$0: no built Wine in $OBJ/wine; build it or pass --stage" >&2
		exit 2
	}
	auto=$out/.stage.$$
	stage=$auto
	DESTDIR="$stage" make -C "$top" install >/dev/null
fi

tree=
for d in "$stage" "$stage/opt/lsw/current" "$stage$PREFIX/current" "$stage$PREFIX/$version"; do
	if [ -x "$d/bin/lsw" ]; then
		tree=$d
		break
	fi
done
[ -n "$tree" ] || { echo "$0: no installed Baijiu tree under $stage" >&2; exit 2; }

work=$out/.baijiu-$version.$$
rm -rf "$work"
mkdir -p "$work"
cp -a "$tree/." "$work/"
rmdir "$work/opt" 2>/dev/null || true	# left by install_versioned

install -m 755 "$top/packaging/portable/baijiu" "$work/bin/baijiu"
sed "s|@VERSION@|$version|g" "$top/packaging/portable/install.sh" > "$work/install.sh"
chmod 755 "$work/install.sh"
install -m 644 "$top/packaging/portable/baijiu.desktop.in" "$work/baijiu.desktop.in"
install -m 644 "$top/packaging/portable/baijiu-session@.service.in" "$work/baijiu-session@.service.in"
sed "s|@VERSION@|$version|g" "$top/packaging/portable/README" > "$work/README"

mkdir -p "$work/LICENSES"
for pair in \
	"LICENSE.GPL-2.0:Baijiu-GPL-2.0" \
	"LICENSE.LGPL-2.1:Baijiu-LGPL-2.1" \
	"src/wine/COPYING.LIB:Wine-LGPL-2.1" \
	"src/dxvk/LICENSE:DXVK" \
	"src/vkd3d-proton/LICENSE:vkd3d-proton" \
	"src/dxvk-nvapi/LICENSE:dxvk-nvapi" \
	"src/kmdf/LICENSE:KMDF"
do
	src=${pair%%:*}
	dst=${pair#*:}
	[ -f "$top/$src" ] && cp "$top/$src" "$work/LICENSES/$dst"
done
for f in "$work"/share/wine/fonts/LICENSE.*; do
	[ -f "$f" ] && cp "$f" "$work/LICENSES/${f##*/}"
done

rm -rf "$out/baijiu-$version"
mv "$work" "$out/baijiu-$version"
[ -n "$auto" ] && rm -rf "$auto"

if [ "$tar" = 1 ]; then
	( cd "$out" && tar --zstd -cf "baijiu-$version-x86_64.tar.zst" "baijiu-$version" )
	( cd "$out" && sha256sum "baijiu-$version-x86_64.tar.zst" > "baijiu-$version-x86_64.tar.zst.sha256" )
fi

echo "bundle: $out/baijiu-$version"
[ "$tar" = 1 ] && echo "tarball: $out/baijiu-$version-x86_64.tar.zst"
du -sh "$out/baijiu-$version" | sed 's/^/size: /'
