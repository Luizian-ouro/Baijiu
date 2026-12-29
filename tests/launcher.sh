#!/bin/bash
# Test what the lsw command passes on to Wine.  Needs neither the module nor
# Wine nor root.
#
#   tests/launcher.sh [path of the lsw command]
top=$(cd "$(dirname "$0")/.." && pwd)
lsw=$(realpath "${1:-$top/build/tools/lsw}") || exit 1
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
status=0

export HOME=$tmp/home LSW_ROOT=$tmp/root
unset LSW_PREFIX WINEPREFIX XDG_DATA_HOME WINEDLLOVERRIDES WINEDEBUG
unset PROTON_EAC_RUNTIME PROTON_BATTLEYE_RUNTIME LC_ALL LC_CTYPE LANG
mkdir -p "$HOME" "$LSW_ROOT/bin" "$LSW_ROOT/share/wine/mono" "$LSW_ROOT/share/wine/gecko"
# instead of Wine: show the arguments and the environment
printf '#!/bin/sh\nfor a; do echo "arg=[$a]"; done\nenv\n' > "$LSW_ROOT/bin/wine"
chmod +x "$LSW_ROOT/bin/wine"

check() {	# name expected-line command...
	local name=$1 want=$2 out
	shift 2
	out=$("$@" 2>&1)
	if grep -qxF -- "$want" <<< "$out"; then
		echo "PASS $name"
	else
		echo "FAIL $name: no line \"$want\" in"
		sed 's/^/     /' <<< "$out"
		status=1
	fi
}
check_not() {	# name unwanted-pattern command...
	local name=$1 pattern=$2 out
	shift 2
	out=$("$@" 2>&1)
	if grep -q -- "$pattern" <<< "$out"; then
		echo "FAIL $name: \"$pattern\" in"
		sed 's/^/     /' <<< "$out"
		status=1
	else
		echo "PASS $name"
	fi
}

steam=$HOME/.local/share/Steam
library="$tmp/my games"
eac="$library/steamapps/common/Proton EasyAntiCheat Runtime"
be="$steam/steamapps/common/Proton BattlEye Runtime"

check "arguments" 'arg=[a "b" c]' "$lsw" --exe prog.exe 'a "b" c'
check "default prefix" "WINEPREFIX=$HOME/.local/share/lsw/prefixes/default" "$lsw" wine x
check "chosen prefix" "WINEPREFIX=$tmp/p" env LSW_PREFIX="$tmp/p" "$lsw" wine x
check "UTF-8 in the C locale" "LC_CTYPE=C.UTF-8" "$lsw" wine x
check_not "no runtimes" PROTON_ "$lsw" wine x

mkdir -p "$steam/steamapps" "$eac" "$be/v1/lib64/wine"
printf '"libraryfolders"\n{\n\t"0"\n\t{\n\t\t"path"\t\t"%s"\n\t}\n\t"1"\n\t{\n\t\t"path"\t\t"%s"\n\t}\n}\n' \
	"$steam" "$library" > "$steam/steamapps/libraryfolders.vdf"
check_not "directory without the runtime" PROTON_EAC "$lsw" wine x
mkdir -p "$eac/v2/lib64"
check "EasyAntiCheat in another library" "PROTON_EAC_RUNTIME=$eac" "$lsw" wine x
check "BattlEye in the main library" "PROTON_BATTLEYE_RUNTIME=$be" "$lsw" wine x
check_not "switched off" "PROTON_EAC_RUNTIME=." env PROTON_EAC_RUNTIME= "$lsw" wine x
rm -rf "$eac"
mkdir -p "$HOME/.config/heroic/tools/runtimes/eac_runtime/v2/lib64"
check "EasyAntiCheat from Heroic" "PROTON_EAC_RUNTIME=$HOME/.config/heroic/tools/runtimes/eac_runtime" "$lsw" wine x
check "own overrides come last" \
	"WINEDLLOVERRIDES=beclient,beclient_x64=b,n;dotnetfx35.exe,dotnetfx35setup.exe=b;winebth.sys=d;d3d9=n" \
	env WINEDLLOVERRIDES=d3d9=n "$lsw" wine x
exit $status
