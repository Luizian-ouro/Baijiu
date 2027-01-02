# shellcheck shell=sh disable=SC2034
# What LSW is built from.  Sourced by the other scripts.
top=$(cd "$(dirname "$0")/.." && pwd)
SRC=${LSW_SRC:-$top/src}		# checkouts
OBJ=${LSW_OBJ:-$top/build}		# everything generated
PREFIX=${LSW_ROOT:-/opt/lsw}		# where the result is installed
JOBS=${JOBS:-$(nproc)}
version=$(cat "$top/VERSION")

# The compiler a kernel was built with, as make arguments: LLVM=1 for a kernel
# built with clang, which refuses the flags of gcc and the other way round.
# Whatever the caller set (LLVM, CC) wins.
kernel_cc_args() {	# kernel-release
	kdir=/lib/modules/$1/build
	[ -n "$LLVM$CC" ] && return 0
	[ -f "$kdir/.config" ] || return 0
	grep -qs '^CONFIG_CC_IS_CLANG=y' "$kdir/.config" && echo LLVM=1
	return 0
}

# Everything of one version is in $PREFIX/$version, and $PREFIX/current says
# which one is in use.  Pointing it is the last step of an install, so that a
# failure leaves the previous version live.
point_current() {
	[ "$LSW_STAGED" = 1 ] && return 0	# lsw update points it after the move
	[ -d "$DESTDIR$PREFIX/$version/bin" ] || return 0
	[ -x "$DESTDIR$PREFIX/$version/bin/bju" ] || [ -x "$DESTDIR$PREFIX/$version/bin/lsw" ] || return 0
	mkdir -p "$DESTDIR/usr/bin"
	ln -sfn "$version" "$DESTDIR$PREFIX/current"
	ln -sfn "$PREFIX/current/bin/bju" "$DESTDIR/usr/bin/bju"
	ln -sfn "$PREFIX/current/bin/bju-session" "$DESTDIR/usr/bin/bju-session"
	ln -sfn "$PREFIX/current/bin/lsw" "$DESTDIR/usr/bin/lsw"
	ln -sfn "$PREFIX/current/bin/lsw-session" "$DESTDIR/usr/bin/lsw-session"
}

# Install what a program configured with --prefix=$PREFIX/current makes (Wine
# is, so that it follows the link) into the directory of this version.
install_versioned() {	# command...
	dir=$DESTDIR$PREFIX/$version
	mkdir -p "$dir"
	"$@" DESTDIR="$dir"
	if [ -d "$dir$PREFIX/current" ]; then
		for f in "$dir$PREFIX/current"/*; do
			[ -e "$f" ] || continue
			# the version has a share/ already (versions.sh); merge, don't move over it
			if [ -d "$f" ] && [ -d "$dir/${f##*/}" ]; then
				cp -a "$f/." "$dir/${f##*/}/"
			else
				mv "$f" "$dir/"
			fi
		done
		rm -rf "$dir$PREFIX"
		rmdir "$dir/opt" 2>/dev/null || true
	fi
}

WINE_URL=https://github.com/ValveSoftware/wine.git
WINE_REV=957ac7cfa4f533fe995b3cccdddf9646b25f16f0		# proton_11.0
# The tarball of that commit, which is what fetch-sources.sh downloads now:
# a git archive of the tree, so that what is unpacked is what was tested.
SHA256_WINE=38514bea5beac26a50f9892f12ec15198cb395fb276ba90f596ffdf978b61773

# These two have submodules, so a tarball of the commit is not enough to build
# them: they stay a clone, and what is verified is the commit it is at.
DXVK_URL=https://github.com/doitsujin/dxvk.git
DXVK_REV=83247ae03db742faee609d31619a86dcdbfe0a3e		# v3.2.1

VKD3D_URL=https://github.com/HansKristian-Work/vkd3d-proton.git
VKD3D_REV=16ff748bd71a8662ac993fdf66f79370357608c4		# v3.2

# NVIDIA's NVAPI on top of the two, which DLSS and Reflex need
NVAPI_URL=https://github.com/jp7677/dxvk-nvapi.git
NVAPI_REV=158df97a071dc8b9cdba6a8feceb5c90bc27bd6f		# v0.9.3

# the Kernel-Mode Driver Framework, 1.33
KMDF_URL=https://github.com/microsoft/Windows-Driver-Frameworks.git
KMDF_REV=b6191d9543441329154da32f7ab9bdd97228dd3c
SHA256_KMDF=9d8e450f55520309507351840830ff53ab125ca9f5461895a51430a23ce7304f

# .NET and HTML support, in the versions this Wine expects
WINEHQ=https://dl.winehq.org/wine
MONO=wine-mono/11.3.0/wine-mono-11.3.0-x86.tar.xz
MONO_SHA=54a1b0111c3fe4b785eae688af94d27e64995707ad648b6fee8000381b80d298
GECKO32=wine-gecko/2.47.4/wine-gecko-2.47.4-x86.tar.xz
GECKO32_SHA=2cfc8d5c948602e21eff8a78613e1826f2d033df9672cace87fed56e8310afb6
GECKO64=wine-gecko/2.47.4/wine-gecko-2.47.4-x86_64.tar.xz
GECKO64_SHA=fd88fc7e537d058d7a8abf0c1ebc90c574892a466de86706a26d254710a82814

# Windows 10 has ICU, and .NET uses it.  Wine's icu.dll forwards to these DLLs,
# which are part of Proton.
PROTON_RAW=https://raw.githubusercontent.com/ValveSoftware/Proton/e78e12322b45bb31e95420a98d41e9aa13c2c07f
ICU32=icu/icu-6.8.2-x86.tar.xz
ICU32_SHA=baca946cfcd542ef6db86193660dfd65040673ce293ee46ad9442fdd3286b640
ICU64=icu/icu-6.8.2-x86_64.tar.xz
ICU64_SHA=5fc3a5cf3af42d96f11c59db3033401ebd9488a2807175dd1931c873ca9a3387

# free fonts with the metrics of Arial, Times New Roman and Courier New
LIBERATION=https://dev-www.libreoffice.org/src/liberation-fonts-ttf-2.1.5.tar.gz
LIBERATION_SHA=7191c669bf38899f73a2094ed00f7b800553364f90e2637010a69c0e268f25d0

# free icons at the code points of Segoe Fluent Icons and Segoe MDL2 Assets
ICONS_RAW=https://raw.githubusercontent.com/unoplatform/uno.fonts/4f0aaee9689ce64f88823eb8fe36305c2c0f4caf
ICONS=webfonts/Uno%20Fluent%20Icons/uno-fluentui-assets.ttf
ICONS_SHA=4b81f01d293bf23093c79f9c4588444dd97cde006220f8fc01488dd530c11006
ICONS_LICENSE_SHA=7afed34064d93afd447bb2ef72398f68789792e302b0792d1bcc3217b204f88e

# The certificates of all public certificate authorities, one file for each decade.
# It grows, so signing-roots.txt has a hash for every certificate that we take.
CCADB=https://ccadb.my.salesforce-sites.com/ccadb/AllCertificatePEMsCSVFormat
CCADB_DECADES="1990 2000 2010 2020"

# replaces Wine's copy of vkd3d, whose HLSL compiler is behind D3DCompile()
VKD3D_LIB=2.2
VKD3D_LIB_SHA=6f8cdbfc52e36eb74ab6aff42b1e958c3d9af912ab8f23d16d63711f2bab051b
