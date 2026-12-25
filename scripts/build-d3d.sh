#!/bin/sh
# Build DXVK (Direct3D 8-11 on Vulkan) and vkd3d-proton (Direct3D 12 on Vulkan)
# for both architectures and install them next to Wine's own DLLs, where the
# patched loader prefers them.  Needs a finished Wine build for its tools.
set -e
. "$(dirname "$0")/versions.sh"
wine=$OBJ/wine
[ -x "$wine/tools/widl/widl" ] || { echo "build Wine first (scripts/build-wine.sh)" >&2; exit 1; }

# The POSIX flavour of mingw-w64 has the C++ threads both projects want.
cross_file() {
	cpu=$1 family=$2 posix=
	command -v "$cpu-w64-mingw32-g++-posix" >/dev/null && posix=-posix
	cat <<-EOF
	[binaries]
	c = '$cpu-w64-mingw32-gcc$posix'
	cpp = '$cpu-w64-mingw32-g++$posix'
	ar = '$cpu-w64-mingw32-ar'
	strip = '$cpu-w64-mingw32-strip'
	windres = '$cpu-w64-mingw32-windres'
	widl = ['$wine/tools/widl/widl', '--nostdinc', '-I$SRC/wine/include', '-I$wine/include', '$3']
	[properties]
	needs_exe_wrapper = true
	[host_machine]
	system = 'windows'
	cpu_family = '$family'
	cpu = '$family'
	endian = 'little'
	EOF
}

mkdir -p "$OBJ/d3d"
cross_file x86_64 x86_64 -m64 > "$OBJ/d3d/x86_64.txt"
cross_file i686 x86 -m32 > "$OBJ/d3d/i386.txt"

for arch in x86_64 i386; do
	for proj in dxvk vkd3d-proton; do
		dir=$OBJ/d3d/$proj-$arch
		[ -f "$dir/build.ninja" ] ||
			meson setup --cross-file "$OBJ/d3d/$arch.txt" --buildtype release --strip \
				-Db_ndebug=if-release --prefix "$dir/out" --bindir bin --libdir bin \
				"$dir" "$SRC/$proj"
		ninja -C "$dir" -j "$JOBS"
		meson install -C "$dir" --skip-subprojects --quiet
	done
	dest=$DESTDIR$PREFIX/lib/wine/dxvk/$arch-windows
	mkdir -p "$dest"
	cp "$OBJ/d3d/dxvk-$arch"/out/bin/*.dll "$OBJ/d3d/vkd3d-proton-$arch"/out/bin/*.dll "$dest/"
	# only DLLs with this mark are looked up outside the prefix
	"$wine/tools/winebuild/winebuild" --builtin "$dest"/*.dll
	ls -l "$dest"
done
