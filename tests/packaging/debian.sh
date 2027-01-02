#!/bin/bash
# The Debian packaging files, without building anything: that the version is the
# same in VERSION and debian/changelog; that debian/control parses, declares the
# debhelper compat once and names both packages; that debian/rules splits what
# the install scripts make into the two packages and that the maintainer
# scripts take the version from the package rather than repeat it; and that the
# packaging workflow is the one the release calls for both flavours, with the
# artifacts, names and metadata the release expects.
#
# It needs neither dpkg nor root, so it runs anywhere; what only a build and an
# install can say is what .github/workflows/packaging-debian.yml checks.
top=$(cd "$(dirname "$0")/../.." && pwd)
debian=$top/debian
workflow=$top/.github/workflows/packaging-debian.yml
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

# The value of a field of a paragraph of debian/control, its continuations
# joined: $1 is the field, $2 the package (nothing for the source paragraph).
field() {	# field [package]
	awk -v field="$1" -v want="$2" '
		BEGIN { RS = "" }
		{
			n = split($0, line, "\n")
			name = ""
			for (i = 1; i <= n; i++)
				if (line[i] ~ /^Package:/) {
					name = line[i]
					sub(/^Package:[ \t]*/, "", name)
				}
			if (want == "") {
				if (name != "")
					next
			} else if (name != want)
				next
			for (i = 1; i <= n; i++)
				if (line[i] ~ "^" field ":") {
					out = line[i]
					sub("^" field ":[ \t]*", "", out)
					sub(/[ \t]*\\$/, "", out)
					# a continuation is a line that starts with white
					# space, and a backslash at its end is optional
					for (j = i + 1; j <= n && line[j] ~ /^[ \t]/; j++) {
						v = line[j]
						sub(/^[ \t]+/, "", v)
						sub(/[ \t]*\\$/, "", v)
						out = (out == "" ? v : out " " v)
					}
					print out
					exit
				}
		}' "$debian/control"
}

field_has() {	# field package string
	field "$1" "$2" | grep -qF -- "$3"
}

# The package of a dependency, without the version around it: the control file
# names the least version it builds with -- `meson (>= 1.2.0)` -- and the
# workflow the one it installs, `meson=1.7.0-1~bpo12+1`.  The two lists are
# compared by package; dpkg-buildpackage is what checks that the installed
# version is the one Build-Depends asks for.
package_of() {
	sed -e 's/^[ \t]*//' -e 's/[ \t(].*$//' -e 's/=.*$//'
}

# The lines of one step of the workflow, from its name to the next one: $1 is
# the name, as it is written after "- name: ".  Any step marker ends the one
# before it, named or not, so a body never runs into the "- uses:" or "- run:"
# step that follows.  A step that is not there prints nothing, so the check
# that reads it fails instead of passing over a step that has been renamed.
step_body() {	# name
	awk -v want="$1" '
		/^[ \t]*- [a-z]+:/ {
			name = $0
			sub(/^[ \t]*- name:[ \t]*/, "", name)
			in_step = (name == want)
			next
		}
		in_step' "$workflow"
}

# The kernel version that one arm of the headers step holds its build to: $1 is
# the arm, bookworm or noble, and this prints the want= it sets there.  The
# arm and the value are checked apart so that a value that matches too much --
# 6., which takes both 6.1 and 6.12 -- is not read as the one the step is for.
want_for() {	# arm
	step_body 'With the headers, DKMS builds and installs the module' | \
	awk -v arm="$1" '
		$0 ~ "^[ \t]*" arm "\\)$" { in_arm = 1; next }
		in_arm && /^[ \t]*;;/ { in_arm = 0 }
		in_arm && /^[ \t]*want=/ {
			sub(/^[ \t]*want=[ \t]*/, "")
			sub(/[ \t]*$/, "")
			print
			exit
		}'
}

# The packages that the workflow installs to build with: the apt-get of the
# step that does that, and no other.  A later step installs the two .deb files
# by path and needs no recommends either, and its paths are not packages.
workflow_packages() {
	awk '
		/^[ \t]*- name: / { in_step = ($0 ~ /What the build needs/) }
		in_step && /apt-get install -y --no-install-recommends/ {
			on = 1
			sub(/.*--no-install-recommends/, "")
		}
		on {
			cont = sub(/\\[ \t]*$/, "")
			print
			if (!cont)
				on = 0
		}' "$workflow" | tr ' ' '\n' | grep -v '^$' | package_of
}

version=$(cat "$top/VERSION")
changelog_version=$(sed -n '1s/^[^(]*(\([^)]*\)).*/\1/p' "$debian/changelog")

check "VERSION is the version of debian/changelog" test "$version" = "$changelog_version"
check "debian/changelog starts a paragraph for baijiu" grep -qE \
	"^baijiu \($version\) [a-z-]+; urgency=(low|medium|high|emergency|critical)$" \
	"$debian/changelog"
check "its trailer is a maintainer and a date" grep -qE \
	'^ -- .+ <[^@> ]+@[^ >]+>  [A-Z][a-z][a-z], [0-9]{2} [A-Z][a-z][a-z] [0-9]{4} [0-9]{2}:[0-9]{2}:[0-9]{2} [+-][0-9]{4}$' \
	"$debian/changelog"
check "the source format is native" grep -qx '3\.0 (native)' "$debian/source/format"
check "the debhelper compat is declared once, in debian/control" sh -c \
	"! test -e '$debian/compat'"
check "and it is the level the control file asks for" grep -q \
	'debhelper-compat (= 13)' "$debian/control"
check "there is a copyright file, in the machine-readable format" grep -qx \
	'Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/' \
	"$debian/copyright"
check "there is a README.source" test -s "$debian/README.source"

# debian/control: the paragraphs, the fields that have to be there, and one
# .install file for each binary package.
check "debian/control names the source" test "$(field Source)" = baijiu
check "debian/control has a standards version" test -n "$(field Standards-Version)"
check "debian/control keeps the source in otherosfs" test "$(field Section)" = otherosfs
check "the build depends on the debhelper compat" field_has Build-Depends "" 'debhelper-compat (= 13)'
check "baijiu-dkms depends on the same version of baijiu" field_has Depends baijiu-dkms \
	'baijiu (= ${binary:Version})'
check "baijiu-dkms depends on dkms" field_has Depends baijiu-dkms 'dkms'
check "debian/control parses" awk '
	BEGIN { RS = ""; ok = 1 }
	{
		n = split($0, line, "\n")
		for (i = 1; i <= n; i++) {
			if (line[i] ~ /^[ \t]/ || line[i] ~ /^#/)
				continue	# a continuation, or a comment that the policy allows here
			if (line[i] !~ /^[A-Za-z][A-Za-z0-9-]*:([ \t].*)?$/)
				ok = 0
		}
	}
	END { exit !ok }' "$debian/control"

for p in baijiu baijiu-dkms; do
	check "debian/control has $p" test "$(field Package "$p")" = "$p"
	check "$p has an architecture" test -n "$(field Architecture "$p")"
	check "$p has a description" test -n "$(field Description "$p")"
	check "$p depends through debhelper" field_has Depends "$p" '${misc:Depends}'
done

# The split, which debian/rules makes as it installs: the module's sources and
# the file that loads it are baijiu-dkms's, and the tree is baijiu's.
check "the tree is installed into baijiu" grep -q \
	'DESTDIR=$(CURDIR)/debian/baijiu$' "$debian/rules"
check "the module's sources go to baijiu-dkms" grep -q \
	'mv debian/baijiu/usr/src/lsw-$(VERSION) debian/baijiu-dkms/usr/src/' "$debian/rules"
check "so does modules-load.d" grep -q \
	'mv debian/baijiu/usr/lib/modules-load.d/lsw.conf debian/baijiu-dkms/usr/lib/modules-load.d/' \
	"$debian/rules"
check "the commands are not in baijiu-dkms" sh -c \
	"! grep 'baijiu-dkms/' '$debian/rules' | grep -q 'usr/bin'"
check "the licences are put where the Arch package puts them" grep -q \
	'debian/baijiu/usr/share/licenses/baijiu/LICENSE.LGPL-2.1' "$debian/rules"
check "the Debian package installs the CDLA licence with the others" grep -q \
	'install -Dm644 scripts/CDLA-Permissive-2.0.txt debian/baijiu/usr/share/licenses/baijiu/LICENSE.signing-roots' \
	"$debian/rules"
check "debian/copyright has a CDLA-Permissive-2.0 licence paragraph" grep -q \
	'^License: CDLA-Permissive-2.0$' "$debian/copyright"
check "debian/copyright has the CDLA licence text" grep -q \
	'A Data Recipient may use, modify, and share the Data' "$debian/copyright"
check "debian/copyright names the packaged licence path" grep -q \
	'/usr/share/licenses/baijiu/LICENSE.signing-roots' "$debian/copyright"
check "debian/copyright says where the Wine tree has the signing-roots licence" grep -q \
	'/opt/lsw/<version>/share/wine/LICENSE.signing-roots' "$debian/copyright"
check "the boot resolver unit is installed" grep -q \
	'packaging/lsw-net-reconcile.service.*usr/lib/systemd/system/lsw-net-reconcile.service' \
	"$top/scripts/install-module.sh"
check "and enabled for sysinit" grep -q \
	'usr/lib/systemd/system/sysinit.target.wants/lsw-net-reconcile.service' \
	"$top/scripts/install-module.sh"
check "the unit runs the safe reconcile" grep -qx \
	'ExecStart=/opt/lsw/current/bin/bju-net dns --reconcile' \
	"$top/packaging/lsw-net-reconcile.service"
check "the unit is wanted by sysinit" grep -qx 'WantedBy=sysinit.target' \
	"$top/packaging/lsw-net-reconcile.service"
check "uninstall removes the boot resolver unit" grep -q \
	'lsw-net-reconcile.service' "$top/scripts/uninstall.sh"

# The maintainer scripts of the module register the version of the sources that
# they remove and add, and they take it from the package rather than repeat it:
# a literal would go stale at the first version bump and stop the module being
# built, silently.
for s in baijiu.postinst baijiu.postrm baijiu-dkms.postinst baijiu-dkms.postrm \
	 baijiu-dkms.prerm; do
	check "$s is executable" test -x "$debian/$s"
	check "$s is a POSIX shell script that parses" sh -n "$debian/$s"
	check "$s ends with #DEBHELPER#" grep -q '^#DEBHELPER#$' "$debian/$s"
done
for s in baijiu-dkms.postinst baijiu-dkms.prerm; do
	check "$s takes the version from the package" grep -q \
		"dpkg-query -W -f '\${Version}' baijiu-dkms" "$debian/$s"
	check "$s does not repeat the version" sh -c \
		"! grep -qE '^version=[0-9]' '$debian/$s'"
	check "$s names the module lsw" grep -qx 'module=lsw' "$debian/$s"
done
check "the sources are installed for this version" grep -q \
	'usr/src/lsw-$(VERSION)' "$debian/rules"
check "the postinst is given the version that it replaces" grep -q \
	'configure "\$@"' "$debian/baijiu-dkms.postinst"
check "dkms.conf is generated for this version" grep -q '^PACKAGE_VERSION="@VERSION@"$' \
	"$top/packaging/dkms.conf.in"
check "and for the same module" grep -q '^PACKAGE_NAME="lsw"$' "$top/packaging/dkms.conf.in"
check "the prerm removes the module before the sources go" grep -q \
	'dkms remove' "$debian/baijiu-dkms.prerm"
check "the postinst looks for kernels in /lib/modules" grep -q \
	'modules=${LSW_MODULES_DIR:-/lib/modules}' "$debian/baijiu-dkms.postinst"
check "the module is loaded at boot, as a bare name" grep -qx 'lsw' \
	"$top/packaging/modules-load.conf"

# A maintainer script that fails takes the package install with it, and the
# module is optional: with no dkms to call and no headers to build against, the
# postinst and the prerm have to say so and still succeed.  They run under a PATH
# of their own -- a dpkg-query that answers, grep and uname, and no dkms -- so
# `command -v dkms' fails as it does in a chroot, whatever this machine has.
with_stub_path() {	# command...
	local stub rc=0 p

	stub=$(mktemp -d) || return 1
	printf '#!/bin/sh\necho 0.1.0\n' > "$stub/dpkg-query"
	printf '#!/bin/sh\necho 6.1.0-lsw-test\n' > "$stub/uname"
	chmod +x "$stub/dpkg-query" "$stub/uname" || { rm -rf "$stub"; return 1; }
	for p in grep cat; do
		p=$(command -v "$p") || continue
		# an alias is not a file to link to, and these scripts only need the
		# tools that are really there
		case $p in
		/*) ln -s "$p" "$stub/$p" 2>/dev/null ;;
		esac
	done
	PATH=$stub "$@" || rc=$?
	rm -rf "$stub"
	return $rc
}
check "the postinst installs with no dkms" with_stub_path /bin/sh -e \
	"$debian/baijiu-dkms.postinst" configure 0.0.0
check "and with no dkms on a fresh install" with_stub_path /bin/sh -e \
	"$debian/baijiu-dkms.postinst" configure
check "the prerm removes with no dkms" with_stub_path /bin/sh -e \
	"$debian/baijiu-dkms.prerm" remove
check "and on an upgrade" with_stub_path /bin/sh -e \
	"$debian/baijiu-dkms.prerm" upgrade 0.0.0
check "the postinst with no readable version still succeeds" \
	env PATH=/nonexistent /bin/sh -e "$debian/baijiu-dkms.postinst" configure

# The same, with a dkms that records what it was asked and a tree of kernels of
# our own (LSW_MODULES_DIR, which dpkg never sets): what the postinst does with
# several kernels is behaviour, not text, and a change that skipped the one
# that is not running, or loaded a module it did not build, or called a failed
# build "no headers", would still read right.
kroot=$(mktemp -d) || exit 1

dkms_world() {	# root cc:kernel...
	local root=$1 spec k cc

	shift
	mkdir -p "$root/bin" || return 1
	for spec in "$@"; do
		cc=${spec%%:*}
		k=${spec#*:}
		mkdir -p "$root/lib/modules/$k/build" || return 1
		case $cc in
		clang) echo 'CONFIG_CC_IS_CLANG=y' > "$root/lib/modules/$k/build/.config" ;;
		*) echo 'CONFIG_CC_IS_GCC=y' > "$root/lib/modules/$k/build/.config" ;;
		esac
	done
	printf '#!/bin/sh\necho 0.1.0\n' > "$root/bin/dpkg-query"
	# a kernel built with clang is built with LLVM=1 in the environment, and
	# only that one: dkms is given it, so it says so in the log
	printf '#!/bin/sh\necho "${LLVM:+LLVM=1 }$*" >> "$LSW_TEST_DKMS_LOG"\nexit ${LSW_TEST_DKMS_STATUS:-0}\n' \
		> "$root/bin/dkms"
	printf '#!/bin/sh\necho "$*" >> "$LSW_TEST_MODPROBE_LOG"\n' > "$root/bin/modprobe"
	printf '#!/bin/sh\necho "$LSW_TEST_KERNEL"\n' > "$root/bin/uname"
	chmod +x "$root/bin"/* || return 1
	command -v grep >/dev/null 2>&1 && cp "$(command -v grep)" "$root/bin/grep"
	return 0
}

dkms_run() {	# kernel dkms-status
	: > "$kroot/dkms.log"
	: > "$kroot/modprobe.log"
	PATH=$kroot/bin LSW_MODULES_DIR=$kroot/lib/modules \
		LSW_TEST_KERNEL=$1 LSW_TEST_DKMS_STATUS=$2 \
		LSW_TEST_DKMS_LOG=$kroot/dkms.log \
		LSW_TEST_MODPROBE_LOG=$kroot/modprobe.log \
		/bin/sh -e "$debian/baijiu-dkms.postinst" configure 0.0.0 \
		> "$kroot/out" 2>&1
	echo $? > "$kroot/rc"
}

lines_are() {	# file count
	[ -f "$1" ] || return 1
	[ "$(wc -l < "$1")" -eq "$2" ]
}

# the installs it asked for, not the remove and add that come with them
installs_are() {	# file count
	[ -f "$1" ] || return 1
	[ "$(grep -c 'install -m ' "$1")" -eq "$2" ]
}

status_is() {	# file status
	[ "$(cat "$1")" = "$2" ]
}

one_llvm_install() {	# file
	[ "$(grep -c 'LLVM=1 install' "$1")" -eq 1 ]
}

# The names matter as much as the order they are given in: the postinst walks
# /lib/modules/*/build, so the kernels come in sort order, and the clang one has
# to sort between two gcc ones for the kernel after it to prove that the flag
# was cleared rather than left set.
dkms_world "$kroot" gcc:6.1.0-one clang:6.2.0-clang gcc:6.3.0-two || exit 1

dkms_run 6.1.0-one 0
check "the postinst succeeds with three kernels" status_is "$kroot/rc" 0
check "it builds for every kernel with headers" installs_are "$kroot/dkms.log" 3
check "the first of them, for this version and module" grep -qx \
	'install -m lsw -v 0.1.0 -k 6.1.0-one --force' "$kroot/dkms.log"
check "the clang kernel is built with LLVM=1" grep -qx \
	'LLVM=1 install -m lsw -v 0.1.0 -k 6.2.0-clang --force' "$kroot/dkms.log"
check "and only the clang kernel is" one_llvm_install "$kroot/dkms.log"
check "the gcc kernel after it is not, and it is not running" grep -qx \
	'install -m lsw -v 0.1.0 -k 6.3.0-two --force' "$kroot/dkms.log"
check "it loads the module for the kernel that is running" lines_are "$kroot/modprobe.log" 1

dkms_run 9.9.9-other 0
check "a module built for other kernels is not loaded here" \
	lines_are "$kroot/modprobe.log" 0
check "and every kernel is still built for" installs_are "$kroot/dkms.log" 3

dkms_run 6.1.0-one 1
check "a build that fails for every kernel still installs the package" \
	status_is "$kroot/rc" 0
check "and says the build failed, not that there are no headers" grep -q \
	'could not be built for any kernel' "$kroot/out"

kroot2=$(mktemp -d) || exit 1
dkms_world "$kroot2" || exit 1
mkdir -p "$kroot2/lib/modules/6.3.0-nobuild"
: > "$kroot2/dkms.log"
: > "$kroot2/never.log"
PATH=$kroot2/bin LSW_MODULES_DIR=$kroot2/lib/modules LSW_TEST_KERNEL=6.3.0-nobuild \
	LSW_TEST_DKMS_LOG=$kroot2/dkms.log LSW_TEST_MODPROBE_LOG=$kroot2/never.log \
	/bin/sh -e "$debian/baijiu-dkms.postinst" configure 0.0.0 \
	> "$kroot2/out" 2>&1
check "a kernel without headers is not built for" installs_are "$kroot2/dkms.log" 0
check "nor loaded" lines_are "$kroot2/never.log" 0
check "and that is what it says" grep -q 'no headers for any installed kernel' "$kroot2/out"

rm -rf "$kroot" "$kroot2"
check "debian/rules is executable" test -x "$debian/rules"
check "debian/rules refuses a version that is not the changelog's" grep -q \
	'\$(error VERSION is' "$debian/rules"
# Ubuntu enables LTO for amd64, which Wine's preloader cannot be linked with;
# dpkg-buildflags turns it off through the optimize feature, and only that one,
# so the rest of the hardening flags still apply.
check "debian/rules turns LTO off without dropping hardening" grep -qE \
	'^export DEB_BUILD_MAINT_OPTIONS[ \t]*=[ \t]*optimize=-lto$' "$debian/rules"
check "debian/rules does not run the test suite" grep -q '^override_dh_auto_test:' "$debian/rules"
check "debian/rules does not build the module here" sh -c \
	"! grep -qE 'build-module|make module' '$debian/rules'"

# The workflow: what triggers it, where it runs, what it uploads.
check "the packaging workflow exists" test -s "$workflow"
check "it can be called by the release" grep -qx '  workflow_call:' "$workflow"
check "it can be started by hand" grep -qx '  workflow_dispatch:' "$workflow"
check "a push does not start it" sh -c \
	"! grep -qE '^(  )?(push|pull_request):' '$workflow'"
# The default that a release gets is workflow_call's, not the one the Actions
# tab offers: the release passes nothing, and only the caller's block decides
# what that means.  Read the block and not the first `default: bookworm' in
# the file, where the workflow_dispatch default also is.
check "it builds in bookworm when the release calls it" awk '
	/^  workflow_call:$/ { in_call = 1; next }
	in_call && /^  [A-Za-z_]+:/ { in_call = 0 }
	in_call && /^[ \t]+default: bookworm$/ { found = 1 }
	END { exit !found }' "$workflow"
check "it can build in noble by hand" grep -q 'options: \[bookworm, noble\]' "$workflow"
check "the bookworm image is pinned by tag and digest" grep -q \
	'debian:bookworm-20261218@sha256:b67460dbc208490b4a9bc304fbf64bdbba683ac535343686e2fe5639eeffd9e6' \
	"$workflow"
check "and the noble image too" grep -q \
	'ubuntu:noble-20261214@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09' \
	"$workflow"
# The name the release downloads is what the expression gives bookworm, and a
# noble run gets the other one.  The two literals somewhere in the file would
# pass with the ternary the wrong way round, so check the expression itself.
check "it uploads baijiu-deb for bookworm, another name for noble" grep -qF \
	"name: \${{ inputs.flavour == 'noble' && 'baijiu-deb-noble' || 'baijiu-deb' }}" \
	"$workflow"
check "it fails when there is no .deb" grep -q 'if-no-files-found: error' "$workflow"
check "it runs the packaging test" grep -q 'tests/packaging/debian.sh' "$workflow"
check "it fetches the sources" grep -q 'make fetch' "$workflow"
check "it builds with dpkg-buildpackage" grep -q 'dpkg-buildpackage -b' "$workflow"
check "it checks the CDLA licence is in the package" grep -q \
	'usr/share/licenses/baijiu/LICENSE.signing-roots' "$workflow"
check "the checkout leaves no token in the tree" grep -q 'persist-credentials: false' "$workflow"
check "it says how much disk it needs before it starts" grep -q 'the build needs about' "$workflow"
# The module is the half of the package that compiles against the kernel, and
# the install is tested both ways: without headers and with them.
check "it installs the package without the headers first" grep -q \
	'apt-get install -y --no-install-recommends' "$workflow"
check "and then the headers, on purpose" grep -q \
	'apt-get install -y linux-headers-amd64/bookworm' "$workflow"
# The metapackage is each distribution's own, and bookworm's is also in
# bookworm-backports, for a kernel whose APIs the module's guards are about.
# Both names and the pin are what the step is, and so is holding the kernel
# that was installed to the one this build is for.
check "it takes them from bookworm and not from backports" grep -q \
	'linux-headers-amd64/bookworm' "$workflow"
check "and Ubuntu's name for them, for the noble image" grep -q \
	'apt-get install -y linux-headers-generic' "$workflow"
check "and it holds the kernel to the version the build is for" grep -qF \
	'"$want"*)' "$workflow"
# The arms themselves, because the case above proves only that a want= is
# tested: one set to "." or "6." matches both of the kernels this builds for
# and would still pass it.
check "and bookworm's build is held to 6.1" test "$(want_for bookworm)" = 6.1.
check "and noble's build is held to 6.8" test "$(want_for noble)" = 6.8.
check "and asks dkms whether it built the module" grep -q 'dkms status' "$workflow"
check "and looks for the module where dkms puts it" grep -q 'updates/dkms/lsw.ko' "$workflow"
# dkms says only "(bad exit status: 2)" and points at its own log.  The two
# checks below read the step that handles the failure, not the whole file: an
# earlier step that writes to the summary would satisfy a grep of the file
# while the one that shows make.log had stopped doing it.
failure_step=$(step_body 'Why the module did not build')
check "a failing build has a step of its own" test -n "$failure_step"
# and it is the failure that runs it: without this it would only run on a
# success, which is when there is no make.log to print.
check "and it runs only when the build failed" sh -c \
	'case "$1" in *"if: failure()"*) exit 0 ;; esac; exit 1' sh "$failure_step"
check "it prints dkms make.log when the module does not build" sh -c \
	'case "$1" in *"/var/lib/dkms/lsw/"*) exit 0 ;; esac; exit 1' sh "$failure_step"
check "and that log is in the step summary too" sh -c \
	'case "$1" in *GITHUB_STEP_SUMMARY*) exit 0 ;; esac; exit 1' sh "$failure_step"

# The dependencies of the workflow and of debian/control are one list: the
# workflow installs what the control file builds with, and a Build-Depends that
# it does not install is a warning, because dpkg-buildpackage will refuse the
# build over it anyway.
build_depends=" $(field Build-Depends | tr ',' '\n' | package_of | tr '\n' ' ') "
# workflow_packages() reads one step, by its name.  A step that was renamed
# would make the list empty, and every check below it vanish, while this
# script still exited 0, so the step and its list are checked first.
check "the step that installs the build dependencies is called that" grep -qxE \
	'[[:space:]]+- name: What the build needs' "$workflow"
workflow_installs=$(workflow_packages)
check "and it names the packages that are installed" test -n "$workflow_installs"
# A package can be installed by more than one step -- git and ca-certificates
# before the checkout, meson on either flavour's path -- and the question here
# is what is installed, so read the packages once each.
installed=" $(printf '%s\n' "$workflow_installs" | sort -u | tr '\n' ' ') "
for p in $installed; do
	case $p in
	debhelper|dpkg-dev) continue ;;	# debhelper-compat brings them
	esac
	check "debian/control builds with $p" sh -c \
		"case \"\$1\" in *\" $p \"*) exit 0 ;; esac; exit 1" sh "$build_depends"
done
for p in $(field Build-Depends | tr ',' '\n' | package_of | grep -v '^$'); do
	case $p in
	debhelper-compat*) continue ;;	# the workflow installs debhelper
	esac
	case $installed in
	*" $p "*) ;;
	*) echo "WARN the workflow does not install $p, which debian/control builds with" >&2 ;;
	esac
done

# Wine's Wayland driver (winewayland.drv) is left out by configure if any of
# wayland-client, wayland-scanner, xkbcommon or xkbregistry is missing, and
# the emulator's clipboard Wayland test fails without it.  Keep the packages
# in every list that builds Wine, including the jobs that build Wine themselves
# and the Arch package (whose libxkbcommon carries libxkbregistry).
for p in libwayland-dev libxkbcommon-dev libxkbregistry-dev; do
	check "debian/control lists $p for the Wayland driver" field_has Build-Depends "" "$p"
done
for wf in ci.yml packaging-debian.yml release.yml; do
	for p in libwayland-dev libxkbcommon-dev libxkbregistry-dev; do
		check "$wf installs $p" grep -qF -- "$p" "$top/.github/workflows/$wf"
	done
done
for field in makedepends depends; do
	for p in libxkbcommon wayland; do
		check "the Arch PKGBUILD has $p in $field" awk -v field="$field" -v pkg="$p" '
			$0 ~ "^[ \t]*" field "=\\($" { on = 1; next }
			on && /^[ \t]*\)/ { exit }
			on { for (i = 1; i <= NF; i++) if ($i == pkg) found = 1 }
			END { exit !found }' "$top/packaging/arch/PKGBUILD"
	done
done
check "the Arch PKGBUILD lists CDLA-Permissive-2.0 in license" grep -qE \
	'^license=\(.* CDLA-Permissive-2\.0( |\))' "$top/packaging/arch/PKGBUILD"
check "the Arch PKGBUILD installs the CDLA licence" grep -q \
	'install -Dm644 scripts/CDLA-Permissive-2.0.txt "$pkgdir/usr/share/licenses/baijiu/LICENSE.signing-roots"' \
	"$top/packaging/arch/PKGBUILD"

# The release is what runs all of this, so it has to call the workflow for both
# flavours and download each artifact by its own name, into a directory:
# `baijiu-debs' is not either artifact this builds.
release=$top/.github/workflows/release.yml
release_download_path() {	# file artifact
	awk -v want="$2" '
		function report() {
			gsub(/"/, "", name)
			gsub(/"/, "", path)
			if (!found && name == want && path != "") {
				print path
				found = 1
			}
		}
		/^[ \t]*-[ \t]*uses:[ \t]*actions\/download-artifact@/ {
			if (in_step)
				report()
			in_step = 1
			name = ""
			path = ""
			next
		}
		in_step && /^[ \t]*-[ \t]/ { report(); in_step = 0; next }
		in_step && /^[ \t]*name:[ \t]/ {
			name = $0
			sub(/^[ \t]*name:[ \t]*/, "", name)
			next
		}
		in_step && /^[ \t]*path:[ \t]/ {
			path = $0
			sub(/^[ \t]*path:[ \t]*/, "", path)
			sub(/[ \t]+$/, "", path)
			next
		}
		END { if (in_step) report(); exit !found }
	' "$1"
}
if [ -f "$release" ]; then
	check "the release calls this workflow for bookworm and noble" test \
		"$(grep -cE 'uses:[ \t]*\./\.github/workflows/packaging-debian\.yml[ \t]*$' "$release")" = 2
	deb_download=$(release_download_path "$release" baijiu-deb)
	deb_noble_download=$(release_download_path "$release" baijiu-deb-noble)
	check "the release downloads the artifact baijiu-deb, into a path" \
		test -n "$deb_download"
	check "and downloads the artifact baijiu-deb-noble, into a path" \
		test -n "$deb_noble_download"
	check "into two distinct paths" test "$deb_download" != "$deb_noble_download"
	# Each call is a job: read its own block, because a `with:' behind a blank
	# line and a comment is still a `with:'.  One call names no flavour and gets
	# bookworm's default; the other asks for noble, so the bookworm packages are
	# never published under the noble flavour's name or the other way round.
	check "one call builds the default bookworm and one asks for noble" sh -c '
		[ "$(printf "%s\n" "$1" | LC_ALL=C sort)" = "$(printf "default\nnoble")" ]
	' sh "$(awk '
		function finish() {
			if (in_call)
				print (noble ? "noble" : has_with ? "with" : "default")
		}
		/^  [A-Za-z0-9_-]+:[ \t]*$/ {
			finish()
			in_call = 0
			has_with = 0
			noble = 0
			next
		}
		/uses:[ \t]*\.\/\.github\/workflows\/packaging-debian\.yml[ \t]*$/ {
			in_call = 1
			next
		}
		in_call && /^[ \t]*with:[ \t]*$/ { has_with = 1; next }
		in_call && /^[ \t]*flavour:[ \t]*noble[ \t]*$/ { noble = 1; next }
		END { finish() }
	' "$release")"
	check "the release job waits for the noble build" grep -qE \
		'^[ \t]+needs:.*\bdebian-noble\b' "$release"
	# The guardian of the release: both flavours' packages are expected, under
	# distinct names, and the expected count and guard list are updated with
	# them.  A missing or misnamed noble file stops the release instead of
	# publishing a half release or letting bookworm's file stand in for it.
	for f in baijiu_\$\{DEBIAN_VERSION\}_amd64.noble.deb \
		 baijiu-dkms_\$\{DEBIAN_VERSION\}_amd64.noble.deb \
		 baijiu_\$\{DEBIAN_VERSION\}_amd64.noble.buildinfo \
		 baijiu_\$\{DEBIAN_VERSION\}_amd64.noble.changes; do
		check "the release expects $f" grep -qF -- "$f" "$release"
	done
	check "the release allows four .deb files" grep -qE \
		'count "\.deb files"[ \t]+"\*\.deb"[ \t]+4' "$release"
	expected_count=$(awk '
		/expected=\$\(printf/ { in_list = 1; next }
		in_list && /\| LC_ALL=C sort\)/ {
			if ($0 ~ /^[ \t]*"/)
				n++
			exit
		}
		in_list && /^[ \t]*"/ { n++ }
		END { print n + 0 }
	' "$release")
	check "the release guard lists fourteen payload files" test "$expected_count" = 14
	check "and the sums cover every file it gathered" grep -qF \
		'find . -maxdepth 1 -type f ! -name SHA256SUMS' "$release"

	# Run the release job's own gather, sums and verify steps against a fake
	# incoming tree laid out as the five artifacts are: it renames the noble
	# files, rewrites their buildinfo and changes metadata to match, accepts
	# exactly the fourteen payload files and writes sums that verify.  Then
	# take the noble userspace .deb away and check the guard refuses to
	# publish a release without it.
	release_run() {	# step name
		awk -v want="$1" '
			/^[ \t]*- [a-z]+:/ {
				name = $0
				sub(/^[ \t]*- name:[ \t]*/, "", name)
				in_step = (name == want)
				in_run = 0
				next
			}
			in_step && /^[ \t]*run: \|/ { in_run = 1; next }
			in_run { print }
		' "$release"
	}
	size_of() { wc -c < "$1" | tr -d ' '; }
	md5_of() { md5sum "$1" | cut -d' ' -f1; }
	sha1_of() { sha1sum "$1" | cut -d' ' -f1; }
	sha256_of() { sha256sum "$1" | cut -d' ' -f1; }
	mkfake() {	# dir
		local d=$1
		local nb=$d/incoming/deb-noble
		local user=$nb/baijiu_0.0.0_amd64.deb
		local dkms=$nb/baijiu-dkms_0.0.0_amd64.deb
		local buildinfo=$nb/baijiu_0.0.0_amd64.buildinfo
		local changes=$nb/baijiu_0.0.0_amd64.changes
		local user_size dkms_size buildinfo_size
		mkdir -p "$d/incoming/deb" "$nb" \
			"$d/incoming/arch" "$d/incoming/source" "$d/incoming/portable"
		printf 'bookworm userspace\n' > "$d/incoming/deb/baijiu_0.0.0_amd64.deb"
		printf 'bookworm module\n' > "$d/incoming/deb/baijiu-dkms_0.0.0_amd64.deb"
		cat > "$d/incoming/deb/baijiu_0.0.0_amd64.buildinfo" <<'EOF'
Format: 1.0
Source: baijiu
Binary: baijiu, baijiu-dkms
Architecture: amd64
Version: 0.0.0
Checksums-Sha256:
 1111111111111111111111111111111111111111111111111111111111111111 19 baijiu_0.0.0_amd64.deb
 2222222222222222222222222222222222222222222222222222222222222222 16 baijiu-dkms_0.0.0_amd64.deb
EOF
		printf 'bookworm changes\n' > "$d/incoming/deb/baijiu_0.0.0_amd64.changes"
		printf 'noble userspace\n' > "$user"
		printf 'noble module\n' > "$dkms"
		user_size=$(size_of "$user")
		dkms_size=$(size_of "$dkms")
		cat > "$buildinfo" <<EOF
Format: 1.0
Source: baijiu
Binary: baijiu, baijiu-dkms
Architecture: amd64
Version: 0.0.0
Checksums-Sha1:
 $(sha1_of "$user") $user_size baijiu_0.0.0_amd64.deb
 $(sha1_of "$dkms") $dkms_size baijiu-dkms_0.0.0_amd64.deb
Checksums-Sha256:
 $(sha256_of "$user") $user_size baijiu_0.0.0_amd64.deb
 $(sha256_of "$dkms") $dkms_size baijiu-dkms_0.0.0_amd64.deb
EOF
		buildinfo_size=$(size_of "$buildinfo")
		cat > "$changes" <<EOF
Format: 1.8
Source: baijiu
Binary: baijiu, baijiu-dkms
Architecture: amd64
Version: 0.0.0
Checksums-Sha1:
 $(sha1_of "$user") $user_size baijiu_0.0.0_amd64.deb
 $(sha1_of "$dkms") $dkms_size baijiu-dkms_0.0.0_amd64.deb
 $(sha1_of "$buildinfo") $buildinfo_size baijiu_0.0.0_amd64.buildinfo
Checksums-Sha256:
 $(sha256_of "$user") $user_size baijiu_0.0.0_amd64.deb
 $(sha256_of "$dkms") $dkms_size baijiu-dkms_0.0.0_amd64.deb
 $(sha256_of "$buildinfo") $buildinfo_size baijiu_0.0.0_amd64.buildinfo
Files:
 $(md5_of "$user") $user_size misc optional baijiu_0.0.0_amd64.deb
 $(md5_of "$dkms") $dkms_size misc optional baijiu-dkms_0.0.0_amd64.deb
 $(md5_of "$buildinfo") $buildinfo_size misc optional baijiu_0.0.0_amd64.buildinfo
EOF
		printf 'arch userspace\n' > "$d/incoming/arch/baijiu-0.0.0-1-x86_64.pkg.tar.zst"
		printf 'arch module\n' > "$d/incoming/arch/baijiu-dkms-0.0.0-1-x86_64.pkg.tar.zst"
		printf 'source\n' > "$d/incoming/source/baijiu-0.0.0.tar.gz"
		printf 'portable\n' > "$d/incoming/portable/baijiu-0.0.0-x86_64.tar.zst"
		(cd "$d/incoming/source" && sha256sum baijiu-0.0.0.tar.gz > baijiu-0.0.0.tar.gz.sha256)
		(cd "$d/incoming/portable" && sha256sum baijiu-0.0.0-x86_64.tar.zst > baijiu-0.0.0-x86_64.tar.zst.sha256)
		: > "$d/incoming/deb/SHA256SUMS"
		: > "$d/incoming/deb-noble/SHA256SUMS"
	}
	check_noble_buildinfo() {	# dist
		local dist=$1
		local user=$dist/baijiu_0.0.0_amd64.noble.deb
		local dkms=$dist/baijiu-dkms_0.0.0_amd64.noble.deb
		local buildinfo=$dist/baijiu_0.0.0_amd64.noble.buildinfo
		grep -qxF " $(sha1_of "$user") $(size_of "$user") baijiu_0.0.0_amd64.noble.deb" "$buildinfo" &&
		grep -qxF " $(sha256_of "$user") $(size_of "$user") baijiu_0.0.0_amd64.noble.deb" "$buildinfo" &&
		grep -qxF " $(sha1_of "$dkms") $(size_of "$dkms") baijiu-dkms_0.0.0_amd64.noble.deb" "$buildinfo" &&
		grep -qxF " $(sha256_of "$dkms") $(size_of "$dkms") baijiu-dkms_0.0.0_amd64.noble.deb" "$buildinfo"
	}
	check_noble_changes() {	# dist
		local dist=$1
		local user=$dist/baijiu_0.0.0_amd64.noble.deb
		local dkms=$dist/baijiu-dkms_0.0.0_amd64.noble.deb
		local buildinfo=$dist/baijiu_0.0.0_amd64.noble.buildinfo
		local changes=$dist/baijiu_0.0.0_amd64.noble.changes
		local buildinfo_size
		buildinfo_size=$(size_of "$buildinfo")
		grep -qxF " $(md5_of "$user") $(size_of "$user") misc optional baijiu_0.0.0_amd64.noble.deb" "$changes" &&
		grep -qxF " $(md5_of "$dkms") $(size_of "$dkms") misc optional baijiu-dkms_0.0.0_amd64.noble.deb" "$changes" &&
		grep -qxF " $(sha1_of "$user") $(size_of "$user") baijiu_0.0.0_amd64.noble.deb" "$changes" &&
		grep -qxF " $(sha1_of "$dkms") $(size_of "$dkms") baijiu-dkms_0.0.0_amd64.noble.deb" "$changes" &&
		grep -qxF " $(sha256_of "$user") $(size_of "$user") baijiu_0.0.0_amd64.noble.deb" "$changes" &&
		grep -qxF " $(sha256_of "$dkms") $(size_of "$dkms") baijiu-dkms_0.0.0_amd64.noble.deb" "$changes" &&
		grep -qxF " $(md5_of "$buildinfo") $buildinfo_size misc optional baijiu_0.0.0_amd64.noble.buildinfo" "$changes" &&
		grep -qxF " $(sha1_of "$buildinfo") $buildinfo_size baijiu_0.0.0_amd64.noble.buildinfo" "$changes" &&
		grep -qxF " $(sha256_of "$buildinfo") $buildinfo_size baijiu_0.0.0_amd64.noble.buildinfo" "$changes"
	}
	rel_gather=$(mktemp -d) || exit 1
	mkfake "$rel_gather"
	release_run "Gather them as the release's assets" > "$rel_gather/gather.sh"
	release_run "SHA256SUMS" > "$rel_gather/sums.sh"
	release_run "And the sums are of these files" > "$rel_gather/verify.sh"
	check "the release gathers and renames the fourteen fake artifacts" sh -c \
		'cd "$1" && VERSION=0.0.0 DEBIAN_VERSION=0.0.0 PKGVER=0.0.0 PKGREL=1 bash gather.sh' \
		sh "$rel_gather"
	check "the noble .debs are in the release with .noble" test \
		-e "$rel_gather/dist/baijiu_0.0.0_amd64.noble.deb" -a \
		-e "$rel_gather/dist/baijiu-dkms_0.0.0_amd64.noble.deb" -a \
		-e "$rel_gather/dist/baijiu_0.0.0_amd64.noble.buildinfo" -a \
		-e "$rel_gather/dist/baijiu_0.0.0_amd64.noble.changes"
	check "the bookworm .debs keep their names" test \
		-e "$rel_gather/dist/baijiu_0.0.0_amd64.deb" -a \
		-e "$rel_gather/dist/baijiu-dkms_0.0.0_amd64.deb"
	check "the noble buildinfo names the renamed packages with the same digests and sizes" \
		check_noble_buildinfo "$rel_gather/dist"
	check "the noble changes name the renamed packages and updated buildinfo with matching digests and sizes" \
		check_noble_changes "$rel_gather/dist"
	check "the noble metadata keeps no bookworm filenames" sh -c '
		! grep -qE "baijiu(_0\.0\.0_amd64|-dkms_0\.0\.0_amd64)\.(deb|buildinfo|changes)" "$1" "$2"
	' sh "$rel_gather/dist/baijiu_0.0.0_amd64.noble.buildinfo" \
		"$rel_gather/dist/baijiu_0.0.0_amd64.noble.changes"
	check "the bookworm metadata keeps its own filenames" sh -c '
		grep -q "baijiu_0.0.0_amd64.deb" "$1" &&
		! grep -q "baijiu_0.0.0_amd64.noble" "$1"
	' sh "$rel_gather/dist/baijiu_0.0.0_amd64.buildinfo"
	check "the release has fourteen payload files" test \
		"$(find "$rel_gather/dist" -maxdepth 1 -type f | wc -l)" = 14
	check "the sums step writes SHA256SUMS over them" sh -c \
		'cd "$1" && bash sums.sh' sh "$rel_gather"
	check "and it has fourteen lines" test \
		"$(wc -l < "$rel_gather/dist/SHA256SUMS")" = 14
	check "and every digest verifies" sh -c \
		'cd "$1" && bash verify.sh' sh "$rel_gather"
	rel_guard=$(mktemp -d) || exit 1
	cp -a "$rel_gather/incoming" "$rel_guard/"
	mkdir -p "$rel_guard/bin"
	# leave the metadata filenames unrewritten, as a broken rewrite would, so
	# the guard after the rewrite has to stop the gather
	printf '#!/bin/sh\nexit 0\n' > "$rel_guard/bin/sed"
	chmod +x "$rel_guard/bin/sed"
	rel_guard_rc=0
	(cd "$rel_guard" && PATH="$rel_guard/bin:$PATH" \
		VERSION=0.0.0 DEBIAN_VERSION=0.0.0 PKGVER=0.0.0 PKGREL=1 \
		bash "$rel_gather/gather.sh") > "$rel_guard/out" 2>&1 || rel_guard_rc=$?
	check "a noble metadata rewrite that leaves an old filename is stopped" \
		test "$rel_guard_rc" != 0
	check "and the guard names the old file" grep -qF \
		'the noble Debian metadata still names baijiu_0.0.0_amd64.deb' \
		"$rel_guard/out"
	rel_missing=$(mktemp -d) || exit 1
	cp -a "$rel_gather/incoming" "$rel_missing/"
	rm -f "$rel_missing/incoming/deb-noble/baijiu_0.0.0_amd64.deb"
	rel_missing_rc=0
	(cd "$rel_missing" && VERSION=0.0.0 DEBIAN_VERSION=0.0.0 PKGVER=0.0.0 PKGREL=1 \
		bash "$rel_gather/gather.sh") > "$rel_missing/out" 2>&1 || rel_missing_rc=$?
	check "a release without the noble userspace .deb is stopped" \
		test "$rel_missing_rc" != 0
	check "and it names the missing noble file" grep -qF \
		'the release needs one the noble userspace .deb, baijiu_0.0.0_amd64.noble.deb' \
		"$rel_missing/out"
	rm -rf "$rel_gather" "$rel_guard" "$rel_missing"
else
	echo "SKIP there is no release workflow to check the contract with"
fi

exit $status
