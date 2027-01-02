#!/bin/sh
# Install Wine, DXVK, vkd3d-proton, dxvk-nvapi, the driver framework, the .NET and HTML
# packages and fonts to $LSW_ROOT (/opt/lsw).
set -e
. "$(dirname "$0")/versions.sh"
root=$DESTDIR$PREFIX/$version

# The directory has to be ours alone, because uninstall.sh removes it.
marker=$DESTDIR$PREFIX/.lsw-install
if [ ! -f "$marker" ] && [ -d "$DESTDIR$PREFIX" ] && [ -n "$(ls -A "$DESTDIR$PREFIX")" ]; then
	echo "$DESTDIR$PREFIX exists and was not made by this script; set LSW_ROOT to another directory" >&2
	exit 1
fi
mkdir -p "$root"
cp "$top/VERSION" "$marker"
# what lsw version says it was built from
install -D -m 644 "$top/scripts/versions.sh" "$root/share/lsw/versions.sh"

# STRIP=1 leaves the debugging information out
install_versioned make -C "$OBJ/wine" install-lib ${STRIP:+INSTALL_PROGRAM_FLAGS=-s} >/dev/null

# Network drivers need it to make their adapters.  Users in the group NET_GROUP
# can do so then, and with that change where the traffic of this machine goes.
# A new version is for the same group as the old one.
#
# Name servers that such a driver sets go to systemd-resolved or openresolv's
# resolvconf.  Without either, bju-net writes a marked block of /etc/resolv.conf,
# which needs a write access that the capabilities do not give: a helper of the
# group then reports the servers as not applied instead (see bju net status).
make -C "$top/tools" O="$OBJ/tools" LSW_ROOT="$PREFIX" "$OBJ/tools/bju-net" >/dev/null
current_net=$DESTDIR${LSW_TARGET:-$PREFIX}/current/bin/bju-net
if [ -z "$NET_GROUP" ]; then
	if [ -n "$(getcap "$root/bin/bju-net" 2>/dev/null)" ]; then
		NET_GROUP=$(stat -c %G "$root/bin/bju-net")
	elif [ -n "$(getcap "$current_net" 2>/dev/null)" ]; then
		NET_GROUP=$(stat -c %G "$current_net")
	fi
fi
rm -f "$root/bin/bju-net"
install -m 755 "$OBJ/tools/bju-net" "$root/bin/bju-net"
if [ -n "$NET_GROUP" ]; then
	chown "root:$NET_GROUP" "$root/bin/bju-net"
	chmod 750 "$root/bin/bju-net"
	setcap cap_net_admin,cap_net_raw,cap_bpf+ep "$root/bin/bju-net"
fi
ln -sfn bju-net "$root/bin/lsw-net"

# the command that runs a Linux program from a Windows shell
for arch in 32 64; do
	[ -f "$OBJ/win/unix$arch.exe" ] || continue
	install -D -m 644 "$OBJ/win/unix$arch.exe" "$root/share/lsw/unix$arch.exe"
done

# only DLLs with this mark are looked up outside the prefix
builtin() {
	"$OBJ/wine/tools/winebuild/winebuild" --builtin "$1"
}

# next to Wine's own DLLs; the patched loader prefers these
for arch in x86_64 i386; do
	mkdir -p "$root/lib/wine/dxvk/$arch-windows"
	for f in "$OBJ/d3d/dxvk-$arch"/out/bin/*.dll "$OBJ/d3d/vkd3d-proton-$arch"/out/bin/*.dll; do
		[ -f "$f" ] || continue
		cp "$f" "$root/lib/wine/dxvk/$arch-windows/"
		builtin "$root/lib/wine/dxvk/$arch-windows/${f##*/}"
	done
done

# not like these, because only programs on machines with an NVIDIA card may find
# them: the lsw command makes links in the prefix
for arch in x86_64 i386; do
	mkdir -p "$root/lib/wine/nvapi/$arch-windows"
	for f in "$OBJ/d3d/dxvk-nvapi-$arch"/out/bin/*.dll; do
		[ ! -f "$f" ] || install -m 644 "$f" "$root/lib/wine/nvapi/$arch-windows/"
	done
done

# drivers find it like the ones that are part of Wine
for arch in x86_64 i386; do
	[ -f "$OBJ/kmdf/$arch/wdf01000.sys" ] || continue
	cp "$OBJ/kmdf/$arch/wdf01000.sys" "$root/lib/wine/$arch-windows/"
done

for p in "x86_64 ${ICU64##*/}" "i386 ${ICU32##*/}"; do
	dir=$root/lib/wine/${p% *}-windows
	[ -f "$SRC/dl/${p#* }" ] || continue
	mkdir -p "$dir"
	for f in $(tar -tf "$SRC/dl/${p#* }"); do
		tar -xf "$SRC/dl/${p#* }" -C "$dir" --no-same-owner "$f"
		builtin "$dir/$f"
	done
done

# without these, programs that need .NET or show HTML do not run
unpack() {	# file directory
	[ -f "$SRC/dl/$1" ] || return 0
	mkdir -p "$root/share/wine/$2"
	tar -xf "$SRC/dl/$1" -C "$root/share/wine/$2" --no-same-owner
}
unpack "${MONO##*/}" mono
for d in "$root"/share/wine/mono/wine-mono-*; do	# only this version is used
	case ${MONO##*/} in "${d##*/}"-*) ;; *) [ ! -d "$d" ] || rm -r "$d" ;; esac
done
unpack "${GECKO32##*/}" gecko
unpack "${GECKO64##*/}" gecko

# remove copies from an earlier install, so a reinstall without a store does not keep them
rm -f "$root/share/wine/signing-roots.sst" "$root/share/wine/LICENSE.signing-roots"
# without it, only the roots of the distribution vouch for signed programs, which are for web sites
if [ -f "$SRC/dl/signing-roots.sst" ]; then
	install -m 644 "$SRC/dl/signing-roots.sst" "$root/share/wine/"
	install -m 644 "$top/scripts/CDLA-Permissive-2.0.txt" "$root/share/wine/LICENSE.signing-roots"
fi

# Programs expect the fonts of Windows, and some open the files by name.  A
# prefix gets a copy of what is in this directory.
fonts() {	# Liberation font, name on Windows, files for regular, bold, italic and bold italic
	for p in "Regular:$3:Regular" "Bold:$4:Bold" "Italic:$5:Italic" "BoldItalic:$6:Bold Italic"; do
		style=${p##*:} from=${p%%:*} to=${p#*:} to=${to%%:*}
		[ -z "$to" ] || python3 -I "$top/scripts/rename-font.py" "$tmp/$1-$from.ttf" \
			"$root/share/wine/fonts/$to.ttf" "$2" "$style"
	done
}
if [ -f "$SRC/dl/${LIBERATION##*/}" ]; then
	tmp=$(mktemp -d)
	trap 'rm -rf "$tmp"' EXIT
	tar -xf "$SRC/dl/${LIBERATION##*/}" -C "$tmp" --no-same-owner --strip-components=1
	fonts LiberationSans "Arial" arial arialbd ariali arialbi
	fonts LiberationSans "Segoe UI" segoeui segoeuib segoeuii segoeuiz
	fonts LiberationSans "Microsoft Sans Serif" micross
	fonts LiberationSerif "Times New Roman" times timesbd timesi timesbi
	fonts LiberationMono "Courier New" cour courbd couri courbi
	fonts LiberationMono "Consolas" consola consolab consolai consolaz
	fonts LiberationMono "Lucida Console" lucon
	cp "$tmp/LICENSE" "$root/share/wine/fonts/LICENSE.liberation"
fi
if [ -f "$SRC/dl/${ICONS##*/}" ]; then
	icons() {	# name on Windows, file
		python3 -I "$top/scripts/rename-font.py" "$SRC/dl/${ICONS##*/}" "$root/share/wine/fonts/$2.ttf" "$1"
	}
	icons "Segoe Fluent Icons" SegoeIcons
	icons "Segoe MDL2 Assets" segmdl2
	cp "$SRC/dl/LICENSE.uno-fonts" "$root/share/wine/fonts/LICENSE.uno-fonts"
fi

point_current
