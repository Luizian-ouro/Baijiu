#!/bin/bash
# The Debian packaging files, without building anything: that the version is the
# same in VERSION and debian/changelog; that debian/control parses, declares the
# debhelper compat once and names both packages; that debian/rules splits what
# the install scripts make into the two packages and that the maintainer
# scripts take the version from the package rather than repeat it; and that the
# workflow is the one the release calls, with the artifact name it expects.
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

# The packages that the workflow installs, from every apt-get of it.
workflow_packages() {
	awk '/apt-get install -y --no-install-recommends/ {
			on = 1
			sub(/.*--no-install-recommends/, "")
		 }
		 on {
			cont = sub(/\\[ \t]*$/, "")
			print
			if (!cont)
				on = 0
		 }' "$workflow" | tr ' ' '\n' | grep -v '^$'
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
			if (line[i] ~ /^[ \t]/)
				continue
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

# The maintainer scripts of the module register the version of the sources that
# they remove and add, and they take it from the package rather than repeat it:
# a literal would go stale at the first version bump and stop the module being
# built, silently.
for s in baijiu-dkms.postinst baijiu-dkms.prerm; do
	check "$s is executable" test -x "$debian/$s"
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
check "the postinst does not fail without headers" grep -q \
	'there are no headers' "$debian/baijiu-dkms.postinst"
check "the module is loaded at boot" test -s "$top/packaging/modules-load.conf"
check "baijiu's postinst is executable" test -x "$debian/baijiu.postinst"
check "baijiu's postrm is executable" test -x "$debian/baijiu.postrm"
check "baijiu-dkms's postrm is executable" test -x "$debian/baijiu-dkms.postrm"

check "debian/rules is executable" test -x "$debian/rules"
check "debian/rules refuses a version that is not the changelog's" grep -q \
	'\$(error VERSION is' "$debian/rules"
check "debian/rules does not run the test suite" grep -q '^override_dh_auto_test:' "$debian/rules"
check "debian/rules does not build the module here" sh -c \
	"! grep -qE 'build-module|make module' '$debian/rules'"

# The workflow: what triggers it, where it runs, what it uploads.
check "the packaging workflow exists" test -s "$workflow"
check "it can be called by the release" grep -qx '  workflow_call:' "$workflow"
check "it can be started by hand" grep -qx '  workflow_dispatch:' "$workflow"
check "a push does not start it" sh -c \
	"! grep -qE '^(  )?(push|pull_request):' '$workflow'"
check "it builds in bookworm" grep -q 'container: debian:bookworm' "$workflow"
check "it uploads baijiu-deb" grep -qE '^ +name: baijiu-deb$' "$workflow"
check "it fails when there is no .deb" grep -q 'if-no-files-found: error' "$workflow"
check "it runs the packaging test" grep -q 'tests/packaging/debian.sh' "$workflow"
check "it fetches the sources" grep -q 'make fetch' "$workflow"
check "it builds with dpkg-buildpackage" grep -q 'dpkg-buildpackage -b' "$workflow"

# The dependencies of the workflow and of debian/control are one list.
build_depends=" $(field Build-Depends | tr ',' ' ') "
for p in $(workflow_packages); do
	case $p in
	debhelper|dpkg-dev) continue ;;	# debhelper-compat brings them
	esac
	check "debian/control builds with $p" sh -c \
		"case \"\$1\" in *\" $p \"*) exit 0 ;; esac; exit 1" sh "$build_depends"
done

exit $status
