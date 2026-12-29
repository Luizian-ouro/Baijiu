#!/bin/sh
# Build lsw.ko for one or more installed kernels without touching the source
# tree.  Usage: [CC=clang] build-module.sh [kernel-release | /path/to/kernel/build]...
# LLVM=1 (or CC, LD, AR) has to be what the kernel itself was built with.
set -e
. "$(dirname "$0")/versions.sh"
[ $# -gt 0 ] || set -- "$(uname -r)"
for k; do
	case $k in
	/*) kdir=$k; k=$(cat "$kdir/include/config/kernel.release") ;;
	*)  kdir=/lib/modules/$k/build ;;
	esac
	cc_args=$(kernel_cc_args "$k")
	[ -z "$cc_args" ] || echo "$k was built with clang; using $cc_args" >&2
	out=$top/build/module/$k
	# The failure of "sudo make module" is a build/ that root owns, and the
	# error that make then gives says nothing about the cause.
	dir=$out
	while [ ! -d "$dir" ]; do dir=$(dirname "$dir"); done
	if [ ! -w "$dir" ]; then
		echo "$dir is not writable by $(id -un), who owns $(ls -ld "$dir" | awk '{print $3}')" >&2
		echo "build with your own user, or: sudo chown -R $(id -un) $top/build" >&2
		exit 1
	fi
	mkdir -p "$out"
	cp -ru "$top/kernel" "$top/include" "$out/"
	make -C "$kdir" M="$out/kernel" $cc_args ${LLVM:+LLVM=$LLVM} ${CC:+CC=$CC} \
		${LD:+LD=$LD} ${AR:+AR=$AR} ${W:+W=$W} ${C:+C=$C} modules
	echo "$out/kernel/lsw.ko"
done
