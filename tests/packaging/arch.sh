#!/bin/bash
# The Arch package's .INSTALL script, without installing anything: a stub dkms
# that records what it was asked, a stub modprobe and uname, and a tree of
# kernels of our own (LSW_MODULES_DIR and LSW_PROC_MODULES, which pacman never
# sets).  What the script does with several kernels is behaviour, not text, and
# a change that built only for the running one, loaded a module it did not
# build, or called a failed build "no headers" would still read right.
#
# It needs neither root nor dkms, so the tools job of ci.yml runs it.
top=$(cd "$(dirname "$0")/../.." && pwd)
install=$top/packaging/arch/baijiu-dkms.install
status=0

check() {	# name command...
	local name=$1

	shift
	if "$@" >/dev/null 2>&1; then
		echo "PASS $name"
	else
		echo "FAIL $name"
		status=1
	fi
}

lines_are() {	# file count
	[ -f "$1" ] || return 1
	[ "$(wc -l < "$1")" -eq "$2" ]
}

installs_are() {	# file count
	[ -f "$1" ] || return 1
	[ "$(grep -c '^install ' "$1")" -eq "$2" ]
}

status_is() {	# file status
	[ "$(cat "$1")" = "$2" ]
}

stub_world() {	# root
	local root=$1 gp

	mkdir -p "$root/bin" || return 1
	printf '#!/bin/sh\nprintf "%%s | LLVM=%%s\\n" "$*" "${LLVM-unset}" >> "$LSW_TEST_DKMS_LOG"\nfor k in ${LSW_TEST_DKMS_FAIL:-}; do\n\tcase " $* " in *" -k $k "*) exit 1 ;; esac\ndone\nexit 0\n' \
		> "$root/bin/dkms" || return 1
	printf '#!/bin/sh\necho "$*" >> "$LSW_TEST_MODPROBE_LOG"\nexit ${LSW_TEST_MODPROBE_STATUS:-0}\n' \
		> "$root/bin/modprobe" || return 1
	printf '#!/bin/sh\necho "$*" >> "$LSW_TEST_DEPMOD_LOG"\n' \
		> "$root/bin/depmod" || return 1
	printf '#!/bin/sh\necho "$LSW_TEST_KERNEL"\n' > "$root/bin/uname" || return 1
	chmod +x "$root/bin"/* || return 1
	gp=$(command -v grep) || return 1
	ln -s "$gp" "$root/bin/grep" || return 1
	return 0
}

kernel() {	# root name config
	mkdir -p "$1/lib/modules/$2/build" || return 1
	printf '%s\n' "$3" > "$1/lib/modules/$2/build/.config"
}

dkms_run() {	# root kernel function args...
	local root=$1 kernel=$2

	shift 2
	: > "$root/dkms.log"
	: > "$root/modprobe.log"
	: > "$root/depmod.log"
	PATH=$root/bin LSW_MODULES_DIR=$root/lib/modules \
		LSW_PROC_MODULES=$root/proc-modules LSW_TEST_KERNEL=$kernel \
		LSW_TEST_DKMS_LOG=$root/dkms.log \
		LSW_TEST_MODPROBE_LOG=$root/modprobe.log \
		LSW_TEST_DEPMOD_LOG=$root/depmod.log \
		LSW_TEST_DKMS_FAIL=${LSW_TEST_DKMS_FAIL:-} \
		LSW_TEST_MODPROBE_STATUS=${LSW_TEST_MODPROBE_STATUS:-0} \
		/bin/bash -c '. "$0"; f=$1; shift; "$f" "$@"' "$install" "$@" \
		> "$root/out" 2>&1
	echo $? > "$root/rc"
}

check "the install script is there" test -s "$install"

work= work2= work3=
trap 'rm -rf "$work" "$work2" "$work3"' EXIT
work=$(mktemp -d) || exit 1
work2=$(mktemp -d) || exit 1
work3=$(mktemp -d) || exit 1

stub_world "$work" || exit 1
kernel "$work" 6.1.0-clang 'CONFIG_CC_IS_CLANG=y' || exit 1
kernel "$work" 6.2.0-gcc 'CONFIG_CC_IS_GCC=y' || exit 1
: > "$work/proc-modules"

dkms_run "$work" 6.1.0-clang post_install 0.1.0-1
check "the install succeeds" status_is "$work/rc" 0
check "it registers this version and module" grep -qx \
	'add -m lsw -v 0.1.0 | LLVM=unset' "$work/dkms.log"
check "it builds for every kernel with headers" installs_are "$work/dkms.log" 2
check "with the compiler of the clang kernel" grep -qx \
	'install -m lsw -v 0.1.0 -k 6.1.0-clang --force | LLVM=1' "$work/dkms.log"
check "and with that of the gcc kernel" grep -qx \
	'install -m lsw -v 0.1.0 -k 6.2.0-gcc --force | LLVM=unset' "$work/dkms.log"
check "it loads the module for the kernel that is running" lines_are "$work/modprobe.log" 1

dkms_run "$work" 9.9.9-other post_install 0.1.0-1
check "another kernel still gets both builds" installs_are "$work/dkms.log" 2
check "a module built for another kernel is not loaded here" \
	lines_are "$work/modprobe.log" 0

LSW_TEST_DKMS_FAIL=6.2.0-gcc dkms_run "$work" 6.1.0-clang post_install 0.1.0-1
check "a kernel that fails is named" grep -q \
	'could not build lsw.ko for 6.2.0-gcc' "$work/out"
check "and is not called no headers" sh -c \
	"! grep -q 'no headers for any installed kernel' '$work/out'"
check "the one that built is still loaded" lines_are "$work/modprobe.log" 1

LSW_TEST_DKMS_FAIL='6.1.0-clang 6.2.0-gcc' \
	dkms_run "$work" 6.1.0-clang post_install 0.1.0-1
check "a build that fails for every kernel still succeeds" \
	status_is "$work/rc" 0
check "and says the build failed, not that there are no headers" grep -q \
	'could not be built for any kernel' "$work/out"
check "nothing is loaded" lines_are "$work/modprobe.log" 0

stub_world "$work2" || exit 1
mkdir -p "$work2/lib/modules/6.3.0-nobuild"
: > "$work2/proc-modules"
dkms_run "$work2" 6.3.0-nobuild post_install 0.1.0-1
check "a kernel without headers is not built for" installs_are "$work2/dkms.log" 0
check "and that is what it says" grep -q \
	'no headers for any installed kernel' "$work2/out"

stub_world "$work3" || exit 1
rm -f "$work3/bin/dkms"
kernel "$work3" 6.1.0-clang 'CONFIG_CC_IS_CLANG=y' || exit 1
: > "$work3/proc-modules"
dkms_run "$work3" 6.1.0-clang post_install 0.1.0-1
check "with no dkms the install still succeeds" status_is "$work3/rc" 0
check "and it says dkms is missing" grep -q 'dkms is not installed' "$work3/out"

dkms_run "$work" 6.1.0-clang post_upgrade 0.2.0-1 0.1.0-1
check "an upgrade removes the old registration" grep -qx \
	'remove -m lsw -v 0.1.0 --all | LLVM=unset' "$work/dkms.log"
check "and registers the new version" grep -qx \
	'add -m lsw -v 0.2.0 | LLVM=unset' "$work/dkms.log"
check "which it builds for" grep -q -- \
	'install -m lsw -v 0.2.0 -k 6.1.0-clang --force' "$work/dkms.log"

dkms_run "$work" 6.1.0-clang post_upgrade 0.1.0-2 0.1.0-1
check "a new package revision of the same version removes nothing" sh -c \
	"! grep -q '^remove ' '$work/dkms.log'"

printf 'lsw 123 0 - Live 0x0\n' > "$work/proc-modules"
dkms_run "$work" 6.1.0-clang pre_upgrade 0.2.0-1 0.1.0-1
check "an upgrade unregisters the version it replaces" grep -qx \
	'remove -m lsw -v 0.1.0 --all | LLVM=unset' "$work/dkms.log"
check "and unloads the module before the sources go" grep -qx -- '-r lsw' \
	"$work/modprobe.log"

printf 'lsw 123 0 - Live 0x0\n' > "$work/proc-modules"
dkms_run "$work" 6.1.0-clang pre_remove 0.1.0-1
check "a removal unregisters the version" grep -qx \
	'remove -m lsw -v 0.1.0 --all | LLVM=unset' "$work/dkms.log"
check "and unloads the module that is loaded" grep -qx -- '-r lsw' \
	"$work/modprobe.log"

: > "$work/proc-modules"
dkms_run "$work" 6.1.0-clang pre_remove 0.1.0-1
check "nothing is unloaded when the module is not loaded" \
	lines_are "$work/modprobe.log" 0

printf 'lsw 123 0 - Live 0x0\n' > "$work/proc-modules"
LSW_TEST_MODPROBE_STATUS=1 dkms_run "$work" 6.1.0-clang pre_remove 0.1.0-1
check "a module that cannot be unloaded is reported, not failed" \
	status_is "$work/rc" 0
check "and it says that it is in use" grep -q 'lsw.ko is in use' "$work/out"

dkms_run "$work" 6.1.0-clang post_remove 0.1.0-1
check "a removal depmods" grep -qx -- '-a' "$work/depmod.log"

exit $status
