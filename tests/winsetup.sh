#!/bin/bash
# Test "lsw windows-setup" with small libraries, fonts and images made here.
# A script stands in for Wine, so this needs only a C compiler and python3.
#
#   tests/winsetup.sh [path of the lsw command]
top=$(cd "$(dirname "$0")/.." && pwd)
lsw=$(realpath "${1:-$top/build/tools/lsw}")
[ -x "$lsw" ] || { echo "there is no $lsw, run make first" >&2; exit 1; }
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
status=0
make="python3 -I $top/tests/winimage/mkimage.py"

export HOME=$tmp/home LSW_ROOT=$tmp/root LSW_PREFIX=$tmp/prefix
unset WINEPREFIX XDG_DATA_HOME WINEDLLOVERRIDES
mkdir -p "$HOME"
cd "$tmp" || exit 1

result() {	# name, 0 if it is right, output
	if [ "$2" = 0 ]; then
		echo "PASS $1"
	else
		echo "FAIL $1"
		sed 's/^/     /' <<< "$3" | tail -${LINES_SHOWN:-25}
		status=1
	fi
}
out=
run() {		# exit code, name, arguments
	local want=$1 name=$2 code
	shift 2
	out=$("$lsw" windows-setup "$@" 2>&1 < /dev/null)
	code=$?
	[ $code = "$want" ]
	result "$name" $? "exit code $code: $out"
}
says() {	# name, text in the output of the last run
	grep -qF -- "$2" <<< "$out"
	result "$1" $? "no \"$2\" in: $out"
}
says_not() {
	! grep -qF -- "$2" <<< "$out"
	result "$1" $? "\"$2\" in: $out"
}
has() {		# name, file in the prefix, what it is the same as
	cmp -s "$LSW_PREFIX/drive_c/windows/$2" "$3"
	result "$1" $? "$2 is not $3"
}
has_not() {
	[ ! -e "$LSW_PREFIX/drive_c/windows/$2" ]
	result "$1" $? "$2 is there"
}
registry() {	# name, file, line
	grep -qxF -- "$3" "$LSW_PREFIX/$2"
	result "$1" $? "no line $3"
}
# all files and the registry, without the notes of the script for Wine
contents() {
	(cd "$LSW_PREFIX" && find . ! -name loaded ! -type d -exec sha1sum {} + | sort -k2; find . -type d | sort)
}

# ---- LSW's part ----
mkdir -p root/bin root/share/wine/fonts root/lib/wine/{x86_64-unix,x86_64-windows,i386-windows}
printf '#!/bin/sh\nexec python3 -I "%s" "$@"\n' "$top/tests/winsetup/wine.py" > root/bin/wine
# "wineserver -k0" says whether one runs
printf '#!/bin/sh\n[ "$1" != -k0 ] || [ -e "$WINEPREFIX/running" ]\n' > root/bin/wineserver
chmod +x root/bin/*
$make font root/share/wine/fonts/arial.ttf "Arial" "ours"
echo > root/lib/wine/x86_64-unix/odbc32.so
touch -d @1700000000 root/share/wine/wine.inf
own() {		# name, options for both kinds
	$make dll "root/lib/wine/x86_64-windows/$1" x64 wine "name=$1" "${@:2}"
	$make dll "root/lib/wine/i386-windows/$1" x86 wine "name=$1" "${@:2}"
}
own kernel32.dll exports=Sleep,OldThing=ntdll.RtlOld,Loop=kernel32.Loop,stub:Rare,Gone=ntdll.Nothing
own ntdll.dll exports=RtlOld,#8
own msxml3.dll exports=DllRegisterServer text=ours
own msxml6.dll exports=DllRegisterServer text=ours
own riched20.dll text=ours exports=stub:Everything
own odbc32.dll exports=a
own pdh.dll exports=a text=ours
own esent.dll exports=stub:JetInit
# the list of API sets, as the loader has it: "api-ms-win-core-synch-l1-2" is in kernel32.dll
python3 -I - root/lib/wine/x86_64-windows/apisetschema.dll <<'EOS'
import struct, sys
names = {"api-ms-win-core-synch-l1-2-0": "kernel32.dll", "ext-ms-win-empty-l1-1-0": ""}
data = bytearray(28 + 24 * len(names))
def add(b):
    data.extend(b)
    return len(data) - len(b)
for i, (name, host) in enumerate(sorted(names.items())):
    text, target = add(name.encode("utf-16-le")), add(host.encode("utf-16-le"))
    value = add(struct.pack("<5I", 0, 0, 0, target if host else 0, 2 * len(host)))
    struct.pack_into("<6I", data, 28 + 24 * i, 0, text, 2 * len(name), 2 * name.rindex("-"), value, 1)
struct.pack_into("<7I", data, 0, 6, len(data), 0, len(names), 28, 0, 31)
head = b"MZ" + bytes(58) + struct.pack("<I", 64) + b"PE\0\0" + struct.pack("<HHIIIHH", 0x8664, 1, 0, 0, 0, 0, 0x2022)
head += struct.pack("<8sIIIIIIHHI", b".apiset", len(data), 4096, len(data), 512, 0, 0, 0, 0, 0)
open(sys.argv[1], "wb").write(head.ljust(512, b"\0") + data + bytes(2048))
EOS

# ---- a Windows ----
w=tree/Windows
mkdir -p $w/System32/{en-US,drivers,spool/drivers/color,wbem} $w/SysWOW64/en-US $w/FONTS
both() {	# name, options for both kinds
	$make dll "$w/System32/$1" x64 "name=$1" "${@:2}"
	$make dll "$w/SysWOW64/$1" x86 "name=$1" "${@:2}"
}
both ntdll.dll exports=RtlOld text=windows
both kernel32.dll exports=Sleep text=windows
both MSXML3.dll exports=DllRegisterServer text=windows imports=KERNEL32.dll:Sleep+OldThing,msxml3r.dll,ntdll:#8
both msxml3r.dll text=windows
both msxml6.dll exports=DllRegisterServer imports=nowhere.dll:f,kernel32.dll:New+Newer+Newest+More+Most
both msxml6r.dll
both mfc42.dll exports=#5,#6 imports=api-ms-win-core-synch-l1-2-1.dll:Sleep,mfc42.dll:#5 delayed=ext-ms-win-new-l1-1-0.dll:f
both mfc42u.dll imports=api-ms-win-core-new-l1-1-0.dll:Sleep
$make dll $w/System32/mfc40.dll arm64
cp $w/SysWOW64/msxml3r.dll $w/System32/mfc40u.dll
head -c 700 $w/SysWOW64/mfc42.dll > $w/SysWOW64/mfc40u.dll
$make dll $w/SysWOW64/msvbvm60.dll x86 exports=DllRegisterServer imports=kernel32.dll:Rare
both riched20.dll text=windows imports=msls31.dll:LsCreate
both msls31.dll exports=LsCreate
both msftedit.dll text=noload imports=msls31.dll:LsCreate
both pdh.dll text=windows imports=helper.dll:Help delayed=kernel32.dll:Later
both helper.dll exports=Help=helper2.Help
both helper2.dll exports=Help
both dbghelp.dll imports=helper.dll:Help
both cabinet.dll delayed=kernel32.dll:Later
both odbc32.dll
both esent.dll exports=JetInit text=windows
both xmllite.dll text=fails exports=DllRegisterServer
both uiribbon.dll
both unknown.dll exports=x
$make dll $w/System32/d3dcompiler_47.dll arm64x
echo secret > secret
ln -s ../../../secret $w/System32/msdelta.dll
$make dll $w/System32/en-US/msxml3.dll.mui text=english
echo dls > $w/System32/drivers/gm.dls
echo icm > "$w/System32/spool/drivers/color/A Profile.icm"
$make font $w/FONTS/Arial.TTF Arial
$make font $w/FONTS/msgothic.ttc "MS Gothic" "MS PGothic"
$make font $w/FONTS/new.otf 'Näw "Font"'
echo none > $w/FONTS/damaged.ttf
echo bitmap > $w/FONTS/coure.fon

$make wim install.wim tree xpress images=Core,Professional,ProfessionalN
mkdir -p medium/sources
cp install.wim medium/sources/
$make udf win.iso medium

# ---- what is chosen ----
run 0 "dry run" --dry-run win.iso
says "editions" "2  "
says "the default is Professional" "Without another choice it is number 2"
says "group" "mfc             2 files"
says "licence" "you need a license of Windows"
says "font without a name isn't known yet" "fonts           4 files"
says "missing library" "msxml6.dll, 64-bit: it needs what is missing here: nowhere.dll, kernel32.dll (New, Newer, Newest and 2 more)"
says "missing API set" "mfc42u.dll, 32-bit: it needs what is missing here: api-ms-win-core-new-l1-1-0.dll"
says "goes with another" "msxml6r.dll, 64-bit: it is only of use with msxml6.dll"
says "ARM64" "mfc40.dll, 64-bit: it is for ARM64 and not for x86-64"
says "32-bit file for 64-bit" "mfc40u.dll, 64-bit: it is for 32-bit x86 and not for x86-64"
says "ARM64X" "d3dcompiler_47.dll, 64-bit: it is for ARM64 with parts for x86"
says "cut off" "mfc40u.dll, 32-bit: a part of it is missing"
says "stub" "programs end if they come to what is only a stub here: kernel32.dll (Rare)"
says "half of a pair" "Not in this Windows: uiribbon+uiribbonres"
says_not "only what was asked for" "riched20"
[ ! -e prefix ]
result "nothing written" $? "$(ls)"

run 1 "never" --dry-run win.iso kernel32
says "reason" "kernel32.dll always stays that of LSW: it talks to the kernel"
run 1 "with a part for Linux" --dry-run win.iso odbc32.dll
says "its reason" "work with a library of Linux"
run 1 "not a name" --dry-run win.iso ../secret
run 0 "a file by name" --dry-run win.iso unknown
says "it is no group's" "other files     2 files"
run 0 "what a library needs comes with it" --dry-run win.iso pdh
says "what may be missing" "programs end if they come to what is missing here: kernel32.dll (Later)"
says "its libraries" "other files     4 files"
says "both of them" "helper.dll helper2.dll"
run 0 "two that need the same" --dry-run win.iso dbghelp pdh
says_not "both have it" "Left out"
run 1 "without its delayed imports" --dry-run win.iso cabinet nothing
says "how it is taken" "it may need what is missing here: kernel32.dll (Later); it is taken if you name the file itself"
says "not on the medium" "Not in this Windows: nothing.dll"
run 0 "a group" --dry-run win.iso richedit default
says "of the group" "msftedit.dll msls31.dll riched20.dll"
says "and the default" "fonts "
run 1 "no such edition" --dry-run --edition 4 win.iso
run 0 "edition by name" --dry-run --edition=core win.iso midi
run 2 "unknown option" --what
run 1 "not a medium" --dry-run secret
says "why" "neither a UDF nor an ISO 9660"
run 0 "list" --list
says "groups" "visualbasic"
run 1 "status without a prefix" --status
run 0 "nothing to remove" --remove
[ ! -e prefix ]
result "still nothing written" $? "$(ls)"
$make wim arm.wim tree ARCH=12
run 1 "Windows for ARM64" --dry-run arm.wim
says "says so" "none of its editions is for x86 processors"

# ---- setting up ----
"$lsw" cmd /c exit 0
before=$(contents)
touch prefix/running
run 1 "programs are running" win.iso
says "how to end them" '"lsw kill" ends them'
rm prefix/running
[ "$(contents)" = "$before" ]
result "and nothing has changed" $? "$(diff <(echo "$before") <(contents))"

source=$(sha1sum win.iso)
run 0 "set up" win.iso default richedit xmllite
[ "$(sha1sum win.iso)" = "$source" ]
result "the medium is as before" $?
says "a font that is none" "damaged.ttf: it is not a font with a name"
says "one that can't be loaded" "msftedit.dll, 64-bit: it cannot be loaded"
says "one that isn't registered" "xmllite.dll, 32-bit: its registration failed"
has "64-bit library" system32/msxml3.dll $w/System32/MSXML3.dll
has "32-bit library" syswow64/msxml3.dll $w/SysWOW64/MSXML3.dll
has "another one" syswow64/riched20.dll $w/SysWOW64/riched20.dll
has "one that ours doesn't have" syswow64/msvbvm60.dll $w/SysWOW64/msvbvm60.dll
has "texts" system32/en-US/msxml3.dll.mui $w/System32/en-US/msxml3.dll.mui
has "font under the name of ours" Fonts/arial.ttf $w/FONTS/Arial.TTF
has "data" system32/drivers/gm.dls $w/System32/drivers/gm.dls
has "ours, as the other lacks something" system32/msxml6.dll root/lib/wine/x86_64-windows/msxml6.dll
has_not "one that can't be loaded isn't there" system32/msftedit.dll
has_not "one that isn't registered neither" system32/xmllite.dll
has_not "no link is followed" system32/msdelta.dll
registry "override" user.reg '"msxml3"="native,builtin"'
registry "font" system.reg '"N\xe4w \"Font\" (TrueType)"="new.otf"'
registry "fonts in one file" system.reg '"MS Gothic & MS PGothic (TrueType)"="msgothic.ttc"'
! grep -q '"msvbvm60"\|"msftedit"\|"xmllite"' prefix/user.reg
result "no override without need" $? "$(cat prefix/user.reg)"
! grep -q 'CLSID.*xmllite' prefix/system.reg
result "what it had registered is gone" $? "$(grep -A3 xmllite prefix/system.reg)"
grep -q 'CLSID.*msvbvm60' prefix/system.reg
result "but not the classes of the others" $? "$(cat prefix/system.reg)"
grep -qx "system32/msxml3.dll windows n,b" prefix/loaded
result "registered" $? "$(cat prefix/loaded)"
[ ! -e prefix/windows-files/run ]
result "nothing is left over" $? "$(find prefix/windows-files)"
run 0 "status" --status
says "its source" "from win.iso"
says "a library" "system32/msxml3.dll"
says_not "nothing has changed" "Changed"

# a new version of LSW
own msxml3.dll exports=DllRegisterServer text=newer
own pdh.dll exports=a text=newer
touch -d @1700000060 root/share/wine/wine.inf
rm prefix/loaded
"$lsw" cmd /c exit 0 2> out
result "a program after an update" $? "$(cat out)"
grep -q "registered again" out
result "says that it takes a while" $? "$(cat out)"
grep -qx '@="msxml3"' <(grep -A2 'Msxml2.DOMDocument' prefix/system.reg)
result "the classes are those of the library again" $? "$(cat prefix/system.reg)"
grep -q "system32/mfc42.dll windows" prefix/loaded && ! grep -q "msxml3r.dll.mui" prefix/loaded
result "all of them are registered" $? "$(cat prefix/loaded)"
rm prefix/loaded
[ -z "$("$lsw" cmd /c exit 0 2>&1)" ] && [ ! -e prefix/loaded ]
result "only once" $? "$(cat prefix/loaded 2>&1)"
has "update of the prefix keeps it" system32/msxml3.dll $w/System32/MSXML3.dll
has "and renews ours" system32/pdh.dll root/lib/wine/x86_64-windows/pdh.dll

# more, from a directory; and an update that comes first
touch -d @1700000120 root/share/wine/wine.inf
rm -f prefix/loaded
run 0 "more from a directory" tree pdh.dll
! grep -q "system32/mfc42.dll" prefix/loaded && "$lsw" cmd /c exit 0 2> /dev/null && grep -q "system32/mfc42.dll" prefix/loaded
result "the others are registered by the next program" $? "$(cat prefix/loaded)"
has "what was named" system32/pdh.dll $w/System32/pdh.dll
has "what it needs" syswow64/helper2.dll $w/SysWOW64/helper2.dll
run 0 "the same again" tree pdh midi
run 0 "status of both" --status
says "from the first" "system32/msxml3.dll"
says "from the second" "system32/helper2.dll"
run 0 "remove" --remove
has "ours is that of the new version" system32/msxml3.dll root/lib/wine/x86_64-windows/msxml3.dll
own msxml3.dll exports=DllRegisterServer text=ours
own pdh.dll exports=a text=ours
touch -d @1700000000 root/share/wine/wine.inf
"$lsw" cmd /c exit 0
[ "$(contents)" = "$before" ]
result "everything is as before" $? "$(diff <(echo "$before") <(contents))"

# changed by others
run 0 "set up again" tree xml midi
echo other > prefix/drive_c/windows/system32/msxml3.dll
sed -i 's/^"Native"=.*/"Native"="theirs"/' prefix/system.reg
run 0 "status of a changed one" --status
says "what has changed" "windows/system32/msxml3.dll"
run 0 "remove with a changed one" --remove
says "it stays" "so these stay as they are: windows/system32/msxml3.dll"
[ "$(cat prefix/drive_c/windows/system32/msxml3.dll)" = other ]
result "it is still there" $?
registry "a changed value too" system.reg '"Native"="theirs"'
rm -rf prefix
"$lsw" cmd /c exit 0

# interrupted while a library is registered
both riched20.dll exports=DllRegisterServer text=slow imports=msls31.dll:LsCreate
interrupt() {	# signal
	"$lsw" windows-setup tree default riched20 > out 2>&1 &
	local pid=$!
	for i in $(seq 200); do
		grep -q riched20 prefix/loaded 2>/dev/null && break
		sleep 0.05
	done
	[ -e prefix/drive_c/windows/syswow64/msvbvm60.dll ] || echo "it hasn't begun"
	kill -"$1" $pid
	wait $pid 2>/dev/null
	code=$?
	rm -f prefix/loaded
}
rm -f prefix/loaded
before=$(contents)
interrupt TERM
[ $code = 130 ] && [ "$(contents)" = "$before" ]
result "interrupted" $? "$code $(cat out) $(diff <(echo "$before") <(contents))"
interrupt KILL
[ "$(contents)" != "$before" ]
result "killed" $?
pkill -f "$tmp/root/bin/wine" 2>/dev/null
mkdir -p prefix/windows-files/backup
echo > prefix/windows-files/backup/7
"$lsw" cmd /c exit 0 2> out
result "put back at the next start" $? "$(cat out)"
grep -q "was interrupted" out
result "says why" $? "$(cat out)"
[ "$(contents)" = "$before" ]
result "all is as before" $? "$(diff <(echo "$before") <(contents))"

mkdir prefix/windows-files
touch prefix/windows-files/lock
"$lsw" cmd /c exit 0
[ ! -e prefix/windows-files ]
result "nor what is left of the start of a run" $?
mkdir prefix/windows-files
exec 9> prefix/windows-files/lock
flock 9
run 1 "two at the same time" tree midi
says "says so" "another windows-setup is at work"
[ -z "$("$lsw" cmd /c exit 0 2>&1)" ]
result "programs run nevertheless" $?
exec 9>&-

# a 32-bit Windows, whose System32 is for our syswow64
mkdir -p old/WINDOWS/system32
cp $w/SysWOW64/{ntdll,mfc42}.dll old/WINDOWS/system32/
run 0 "32-bit Windows" old mfc
has "goes to the other directory" syswow64/mfc42.dll $w/SysWOW64/mfc42.dll
has_not "and not to this one" system32/mfc42.dll
run 0 "remove it" --remove
rm -rf prefix

# other kinds of media
run 0 "the directory Windows itself" --dry-run $w midi
run 0 "a drive with the medium" --dry-run medium midi
run 0 "a file .wim" --dry-run install.wim midi
$make wim install.swm tree parts=3
run 0 "a file in parts" --dry-run install.swm midi mfc
says "from all parts" "mfc42.dll"
rm install2.swm
run 1 "a part is missing" --dry-run install.swm midi mfc
ln -s ../tree/Windows linked
run 1 "a link in place of a directory" --dry-run . midi
mkdir l; ln -s ../tree/Windows l/Windows
run 1 "a link as Windows" --dry-run l midi
says "is not followed" "a link or a file where a directory should be"

# without a prefix, and with questions on a terminal; a new one needs space
if [ "$(df -Pm . | awk 'NR == 2 { print $4 }')" -lt 1400 ]; then
	echo "SKIP a new prefix: no space for it"
	"$lsw" cmd /c exit 0
else
	touch root/slow
	"$lsw" windows-setup win.iso midi > out 2>&1 &
	until [ -e prefix/.update-timestamp ]; do sleep 0.05; done
	kill $!
	wait $!
	[ $? = 130 ] && [ -e prefix/system.reg ] && [ ! -e prefix/windows-files ]
	result "interrupted, but the prefix is complete" $? "$(cat out; find prefix)"
	rm -rf prefix root/slow
fi
cat > terminal.py <<'EOS'
import os, pty, sys
answers = sys.argv[1].encode().decode("unicode_escape").encode()
pid, fd = pty.fork()
if not pid:
    os.execv(sys.argv[2], sys.argv[2:])
os.write(fd, answers)
out = b""
while True:
    try:
        data = os.read(fd, 4096)
    except OSError:
        break
    if not data:
        break
    out += data
sys.stdout.write(out.decode(errors="replace").replace("\r", "\n"))
sys.exit(os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]))
EOS
out=$(python3 -I terminal.py '1\nn\n' "$lsw" windows-setup win.iso midi)
[ $? = 1 ] && [ ! -e prefix/windows-files ]
result "not wanted" $? "$out"
says "asks for the edition" "Edition [2]:"
says "and takes the answer" "Files of Windows Core"
says "asks before it begins" "Set them up? [Y/n]"
out=$(python3 -I terminal.py '\n\n' "$lsw" windows-setup win.iso mfc)
result "wanted" $? "$out"
says "the usual edition" "Files of Windows Professional ("
says "shows what it does" "registering library 1 of 2"
has "sets it up" system32/mfc42.dll $w/System32/mfc42.dll
run 1 "a prefix is no Windows" --dry-run prefix/drive_c esent
says "why not" "esent.dll, 64-bit: it is a part of Wine and not of Windows"

# ---- damaged files ----
sanitize="-fsanitize=address,undefined -fno-sanitize-recover=all"
echo 'int main(void) { return 0; }' > empty.c
${CC:-cc} $sanitize -o empty empty.c 2>/dev/null || { sanitize=; echo "SKIP sanitizers: not installed"; }
${CC:-cc} -O1 -g -Wall -Wextra $sanitize -o files "$top"/tests/winsetup/files.c \
	"$top"/tools/{winpe,winregistry,winimage}.c || exit 1
$make dll all.dll x64 exports=a,b=other.c,#7,stub:d imports=a.dll:f+#3,b.dll delayed=c.dll:g
$make dll all32.dll x86 exports=a,b=other.c,#7,stub:d imports=a.dll:f+#3,b.dll delayed=c.dll:g
for f in all.dll all32.dll; do
	out=$(./files dll $f 2>&1)
	[ "$out" = "machine $([ $f = all.dll ] && echo 8664 || echo 14c) dll
import a.dll f
import a.dll #3
import b.dll -
delayed c.dll g
export #1 found
export #2 forwarded
export #3 stub
export #7 found" ]
	result "contents of $f" $? "$out"
done
for f in all.dll all32.dll $w/System32/d3dcompiler_47.dll $w/FONTS/{Arial.TTF,msgothic.ttc} prefix/system.reg; do
	out=$(./files fuzz $f 1 10000 2>&1)
	result "damaged copies of ${f##*/}" $? "$out"
done
exit $status
