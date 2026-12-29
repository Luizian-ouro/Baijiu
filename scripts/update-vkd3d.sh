#!/bin/sh
# Update libs/vkd3d of a Wine checkout, and apply our patches.
#
#   update-vkd3d.sh <wine checkout>
set -e
. "$(dirname "$0")/versions.sh"
lib=$1/libs/vkd3d
grep -q "\"$VKD3D_LIB\"" "$lib/config.h" && exit 0

file=$SRC/dl/vkd3d-$VKD3D_LIB.tar.xz
mkdir -p "$SRC/dl"
[ -f "$file" ] || curl -fL -o "$file" "https://dl.winehq.org/vkd3d/source/${file##*/}"
echo "$VKD3D_LIB_SHA  $file" | sha256sum -c --quiet -
work=$(mktemp -d)
trap 'rm -r "$work"' EXIT
tar -xf "$file" -C "$work"
new=$work/vkd3d-$VKD3D_LIB

# renamed since the version that this Wine has
mv "$lib/libs/vkd3d-common/utf8.c" "$lib/libs/vkd3d-common/string.c"
mv "$lib/include/private/vkd3d_utf8.h" "$lib/include/private/vkd3d_string.h"
sed -i 's|vkd3d-common/utf8.c|vkd3d-common/string.c|' "$lib/Makefile.in"

# The same changes that Wine makes: its own headers instead of the copies in
# vkd3d, and no exports, because this becomes a static library. The headers have
# the identifiers of the older reflection interfaces.
cd "$lib"
find . -name '*.[chly]' | while read -r f; do
	[ -f "$new/$f" ] || continue
	sed -E \
		-e '/^#\s*include/s/vkd3d_d3dcompiler_types\.h/d3dcompiler.h/' \
		-e '/^#\s*include/s/vkd3d_(windows|d3d[a-z0-9_]*|dxgi[a-z0-9_]*)\.h/\1.h/' \
		-e '/^#\s*include/s/"(list|rbtree)\.h"/"wine\/\1.h"/' \
		-e '/^#\s*include/s/vulkan\/vulkan\.h/wine\/vulkan.h/' \
		-e '/^#\s*include/s/([<"])d3d10shader\.h/\1d3d10.h/' \
		-e 's/^(#\s*include <d3d12)\.h>/&\n#include "vkd3d_compat.h"/' \
		-e '/^#\s*define INITGUID/d' \
		-e '/^static const GUID IID_ID3D11ShaderReflection_v4/d' \
		-e 's/^(#\s*define VKD3D_(IMPORT|EXPORT)) __declspec.*/\1/' \
		"$new/$f" > "$f"
done
cp "$new/include/private/spirv_grammar.h" include/private/
sed -i "s/1\.18\"/$VKD3D_LIB\"/" config.h
cat >> config.h <<EOF
#define HAVE_BUILTIN_CLZ 1
#define HAVE_BUILTIN_CTZ 1
#define HAVE_BUILTIN_POPCOUNT 1
EOF

# declarations that the headers of this Wine do not have yet
d3d12=$new/include/vkd3d_d3d12.idl
{
	echo '#pragma once'
	for t in PREDICATION PLACED_RESOURCE_SUPPORT_INFO HARDWARE_COPY; do
		echo
		sed -n "/^typedef struct D3D12_FEATURE_DATA_$t\$/,/^}/p" "$d3d12"
	done
} > include/vkd3d_compat.h

cd ../..
for p in "$top"/patches/vkd3d/*.patch; do
	git apply --whitespace=nowarn "$p"
done
