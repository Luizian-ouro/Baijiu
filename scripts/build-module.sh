#!/bin/sh
# Build lsw.ko for one or more installed kernels without touching the source
# tree.  Usage: build-module.sh [kernel-release | /path/to/kernel/build]...
set -e
top=$(cd "$(dirname "$0")/.." && pwd)
[ $# -gt 0 ] || set -- "$(uname -r)"
for k; do
	case $k in
	/*) kdir=$k; k=$(cat "$kdir/include/config/kernel.release") ;;
	*)  kdir=/lib/modules/$k/build ;;
	esac
	out=$top/build/module/$k
	mkdir -p "$out"
	cp -ru "$top/kernel" "$top/include" "$out/"
	make -C "$kdir" M="$out/kernel" ${W:+W=$W} ${C:+C=$C} modules
	echo "$out/kernel/lsw.ko"
done
