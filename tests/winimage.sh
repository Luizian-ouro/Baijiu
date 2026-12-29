#!/bin/bash
# Test the readers of installation media (tools/iso.c, wim.c, decompress.c) with
# media made here, damaged ones too.  Needs a C compiler and python3; what
# wimlib-imagex and genisoimage make is tested as well if they are installed.
#
#   tests/winimage.sh [damaged copies of each image, default 300]
top=$(cd "$(dirname "$0")/.." && pwd)
copies=${1:-300}
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
status=0
make="python3 -I $top/tests/winimage/mkimage.py"

# errors in memory accesses and arithmetic end the program
sanitize="-fsanitize=address,undefined -fno-sanitize-recover=all"
echo 'int main(void) { return 0; }' > "$tmp/empty.c"
${CC:-cc} $sanitize -o "$tmp/empty" "$tmp/empty.c" 2>/dev/null || { sanitize=; echo "SKIP sanitizers: not installed"; }
${CC:-cc} -O1 -g -Wall -Wextra $sanitize -o "$tmp/winimage" "$top"/tests/winimage/winimage.c \
	"$top"/tools/{winimage,iso,wim,decompress}.c || exit 1
winimage=$tmp/winimage

result() {	# name, 0 if it is right, output
	if [ "$2" = 0 ]; then
		echo "PASS $1"
	else
		echo "FAIL $1"
		sed 's/^/     /' <<< "$3" | head -20
		status=1
	fi
}
# all files of $tmp/tree are in the image with the same contents
same() {	# name, image
	local out f failed=0
	if ! out=$("$winimage" check "$2" 2>&1); then
		result "$1" 1 "$out"
		return
	fi
	while read -r f; do
		if ! "$winimage" cat "$2" 0 "${f^^}" 2>&1 | cmp -s - "$tmp/tree/$f"; then
			out="$f is different"
			failed=1
		fi
	done < <(cd "$tmp/tree" && find . -type f -printf '%P\n')
	result "$1" $failed "$out"
}
fails() {	# name, message, arguments
	local name=$1 want=$2 out
	shift 2
	out=$("$winimage" "$@" 2>&1)
	[ $? = 1 ] && grep -qF -- "$want" <<< "$out"
	result "$name" $? "$out"
}
fuzz() {	# image
	local out
	out=$(ulimit -t 300; "$winimage" fuzz "$1" 1 "$copies" 2>&1)
	result "damaged copies of ${1##*/}" $? "$out"
}

out=$("$winimage" self 2>&1)
result "blocks without compression, SHA-1" $? "$out"

# different kinds of contents: text, tables, random, empty, larger than a chunk
mkdir -p "$tmp/tree/Windows/System32/en-US" "$tmp/tree/Windows/Fonts"
cd "$tmp" || exit 1
seq 1 20000 > tree/Windows/System32/numbers.dll
cp "$winimage" tree/Windows/System32/program.exe
truncate -s 120000 tree/Windows/System32/program.exe
head -c 40000 /dev/urandom > tree/Windows/random
head -c 100000 /dev/zero > tree/Windows/zeros
echo a > tree/Windows/System32/en-US/a.mui
: > tree/Windows/Fonts/empty.ttf
for i in $(seq 1 70); do echo "font $i" > "tree/Windows/Fonts/font$i.ttf"; done

for i in "none.wim" "xpress.wim xpress" "parts.swm parts=3"; do
	$make wim ${i%% *} tree ${i#* }
	same "own ${i%% *}" ${i%% *}
done
$make wim four.wim tree images=Home,Pro,Education,Enterprise
[ "$("$winimage" check four.wim | grep -c '"Client" "en-US" build 19045 machine 9')" = 4 ]
result "descriptions of images" $?

mkdir -p medium/sources
cp xpress.wim medium/sources/install.wim
head -c 5000 /dev/zero > medium/sources/zeros
echo end >> medium/sources/zeros
echo small > medium/small.txt
$make udf udf.iso medium
$make udf scattered.iso medium scattered
for i in udf scattered; do
	"$winimage" check $i.iso > out
	result "image on $i.iso" $? "$(cat out)"
	for f in small.txt sources/zeros sources/install.wim; do
		"$winimage" file $i.iso "${f^^}" 2>&1 | cmp - "medium/$f" > out 2>&1
		result "$f on $i.iso" $? "$(cat out)"
	done
done
fails "a deleted file" "deleted is not on the medium" file udf.iso deleted
fails "a file as directory" "a directory of the medium is damaged" file udf.iso small.txt/x
fails "a directory as file" "this is a directory" file udf.iso sources
fails "not a medium" "neither a UDF nor an ISO 9660" file none.wim x
fails "not an image" "it is not an image of Windows" check medium/sources/zeros
fails "part 2 alone" "this is part 2 of 3" check parts2.swm

for i in esd wim; do
	$make sample sample.$i
	"$winimage" check sample.$i > out
	grep -qx "5 files, 17270 bytes" out
	result "sample.$i" $? "$(cat out)"
done
# as Windows Update stores them
$make wim encrypted.esd tree "XML=<ESD><ENCRYPTED><KEY>AAAA</KEY></ENCRYPTED></ESD>"
fails "encrypted" "it is encrypted" check encrypted.esd
# one changed byte in a file
cp none.wim changed.wim
printf 'X' | dd of=changed.wim bs=1 seek=50000 conv=notrunc 2>/dev/null
fails "changed contents" "wrong checksum" check changed.wim

if command -v wimlib-imagex >/dev/null; then
	for i in xpress:32K lzx:32K lzx:2M lzms:128K; do
		wimlib-imagex capture tree wl.wim --compress=${i%:*} --chunk-size=${i#*:} >/dev/null 2>&1
		same "wimlib $i" wl.wim
	done
	for i in xpress:32K lzx:64K lzms:1M; do
		wimlib-imagex capture tree wl.esd --solid --solid-compress=${i%:*} --solid-chunk-size=${i#*:} >/dev/null 2>&1
		same "wimlib solid $i" wl.esd
	done
else
	echo "SKIP images made by wimlib: wimlib-imagex is not installed"
fi
if command -v genisoimage >/dev/null; then
	for i in "UDF:-udf" "Joliet:-J" "ISO 9660:-iso-level 3"; do
		genisoimage -quiet ${i#*:} -o gen.iso medium 2>/dev/null
		"$winimage" file gen.iso sources/install.wim 2>&1 | cmp - medium/sources/install.wim > out 2>&1
		result "${i%%:*} of genisoimage" $? "$(cat out)"
	done
	cp gen.iso iso9660.iso
else
	echo "SKIP media made by genisoimage: it is not installed"
fi

# small ones, which take less time
rm -rf tree/Windows/random tree/Windows/zeros tree/Windows/System32/program.exe tree/Windows/Fonts/font?*
truncate -s 40000 tree/Windows/System32/numbers.dll
$make wim plain.wim tree
$make wim packed.wim tree xpress
mkdir -p small/sources
cp plain.wim small/sources/install.wim
$make udf medium.iso small
$make udf pieces.iso small scattered
for i in plain.wim packed.wim sample.esd sample.wim medium.iso pieces.iso iso9660.iso; do
	[ -f $i ] && fuzz "$tmp/$i"
done
exit $status
