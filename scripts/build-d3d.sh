#!/bin/sh
# Build DXVK (Direct3D 8-11 on Vulkan), vkd3d-proton (Direct3D 12 on Vulkan) and
# dxvk-nvapi (NVIDIA's extensions to them) for both architectures.  Needs a
# finished Wine build for its tools.
set -e
. "$(dirname "$0")/versions.sh"
wine=$OBJ/wine
[ -x "$wine/tools/widl/widl" ] || { echo "build Wine first (scripts/build-wine.sh)" >&2; exit 1; }

# The POSIX flavour of mingw-w64 has the C++ threads both projects want.
cross_file() {
	cpu=$1 family=$2 posix=
	command -v "$cpu-w64-mingw32-g++-posix" >/dev/null && posix=-posix
	# missing from the headers of mingw-w64 before version 12
	args=
	printf '#include <windows.h>\n#include <pathcch.h>\nint i = PATHCCH_NONE;\n' |
		"$cpu-w64-mingw32-gcc" -fsyntax-only -xc - 2>/dev/null || args="'-DPATHCCH_NONE=0'"
	cat <<-EOF
	[binaries]
	c = '$cpu-w64-mingw32-gcc$posix'
	cpp = '$cpu-w64-mingw32-g++$posix'
	ar = '$cpu-w64-mingw32-ar'
	strip = '$cpu-w64-mingw32-strip'
	windres = '$cpu-w64-mingw32-windres'
	widl = ['$wine/tools/widl/widl', '--nostdinc', '-I$SRC/wine/include', '-I$wine/include', '$3']
	[built-in options]
	c_args = [$args]
	cpp_args = [$args]
	# LDFLAGS in the environment are the Linux link's: dpkg-buildflags exports
	# -Wl,-z,relro, and meson puts it on this cross link, where GNU ld for PE
	# has no -z.  The link arguments of the Windows build are the projects'
	# own (meson.build), so none are taken from the environment.  The empty
	# c_args and cpp_args above do the same for CFLAGS and CPPFLAGS.
	c_link_args = []
	cpp_link_args = []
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
	for proj in dxvk vkd3d-proton dxvk-nvapi; do
		dir=$OBJ/d3d/$proj-$arch
		[ -f "$dir/build.ninja" ] ||
			meson setup --cross-file "$OBJ/d3d/$arch.txt" --buildtype release --strip \
				-Db_ndebug=if-release --prefix "$dir/out" --bindir bin --libdir bin \
				"$dir" "$SRC/$proj"
		ninja -C "$dir" -j "$JOBS"
		meson install -C "$dir" --skip-subprojects --quiet
	done
done
