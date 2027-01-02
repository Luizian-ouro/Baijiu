#!/bin/bash
# Install the module and the launcher as a user would, run a program as somebody
# who is not root, and uninstall everything.  Wine has to be in /opt/lsw already
# (scripts/install-user.sh).  This changes the system, so run it in a VM:
#
#   tests/qemu/run.sh -k <release> -t 1800 -- tests/install.sh
top=$(cd "$(dirname "$0")/.." && pwd)
status=0
grep -q 9p /proc/mounts || { echo "this is not the VM" >&2; exit 1; }

check() {	# name command...
	local name=$1 out
	shift
	if out=$("$@" 2>&1); then
		echo "PASS $name"
	else
		echo "FAIL $name (status $?)"
		echo "$out" | tail -n 40 | sed 's/^/     /'
		status=1
	fi
}

check "install-module.sh" "$top/scripts/install-module.sh"
command -v dkms >/dev/null && check "built by DKMS" sh -c 'dkms status lsw | grep installed'
check "loaded" grep -q '^lsw ' /proc/modules
check "loads at boot" grep -qx lsw /usr/lib/modules-load.d/lsw.conf
check "session unit" test -f /usr/lib/systemd/user/lsw-session@.service
check "boot resolver cleanup unit" test -L /usr/lib/systemd/system/sysinit.target.wants/lsw-net-reconcile.service
check "session command" sh -c '[ "$(readlink /usr/bin/lsw-session)" = /opt/lsw/current/bin/lsw-session ]'
check "the command is a link" sh -c '[ "$(readlink /usr/bin/lsw)" = /opt/lsw/current/bin/lsw ]'
check "the command is in its version" sh -c 'v=$(cat "$1/VERSION"); test -x "/opt/lsw/$v/bin/lsw"' sh "$top"
check "the bju command is a link" sh -c '[ "$(readlink /usr/bin/bju)" = /opt/lsw/current/bin/bju ]'
check "the bju session command" sh -c '[ "$(readlink /usr/bin/bju-session)" = /opt/lsw/current/bin/bju-session ]'
check "bju is in its version" sh -c 'v=$(cat "$1/VERSION"); test -x "/opt/lsw/$v/bin/bju"' sh "$top"
check "current says which one" sh -c '[ "$(readlink /opt/lsw/current)" = "$(cat "$1/VERSION")" ]' sh "$top"

# a second version, to switch to and back, and update --check on the drift
version=$(cat "$top/VERSION")
cp -a "/opt/lsw/$version" "/opt/lsw/0.0.2"
export LSW_SOURCE=$top
check "switch to 0.0.2" lsw update --version 0.0.2
check "current moved" test "$(readlink /opt/lsw/current)" = 0.0.2
check "update --check sees the drift" sh -c 'lsw update --check >/dev/null; test $? = 1'
check "and says what it is" sh -c 'lsw update --check | grep -q "^installed: 0.0.2"'
check "back to $version" lsw update --version "$version"
check "current is back" test "$(readlink /opt/lsw/current)" = "$version"
check "no drift any more" sh -c 'lsw update --check >/dev/null'
rm -rf /opt/lsw/0.0.2

# a copied version whose wine fails the smoke test must not become current
cp -a "/opt/lsw/$version" "/opt/lsw/0.0.3"
printf '#!/bin/sh\nexit 1\n' > "/opt/lsw/0.0.3/bin/wine"
chmod 755 "/opt/lsw/0.0.3/bin/wine"
broken_out=$(mktemp)
check "a broken copy is refused" sh -c \
	'lsw update --version 0.0.3 >"$1" 2>&1; test $? = 3' sh "$broken_out"
check "and says why" grep -q \
	"0\.0\.3 failed its smoke test: .*exited with status 1; $version is still the one in use" \
	"$broken_out"
check "current is unchanged after a broken copy" test "$(readlink /opt/lsw/current)" = "$version"
check "the broken copy is kept" test -f /opt/lsw/0.0.3/bin/lsw
rm -rf /opt/lsw/0.0.3 "$broken_out"
unset LSW_SOURCE

# bju update from a fake source tree: a failed smoke or wineboot keeps the old
# tree and current, a warning is harmless, and a good update switches and
# removes the old version.
fake_src=$(mktemp -d)
fake_prefix=$(mktemp -d)
fake_out=$(mktemp)
fake_log=$fake_prefix/wineboot.log
mkdir -p "$fake_src/scripts" "$fake_prefix/1.0.0/bin" \
	"$fake_prefix/data/lsw/prefixes/work/drive_c" \
	"$fake_prefix/run" "$fake_prefix/home"
: > "$fake_log"
printf '9.9.9\n' > "$fake_src/VERSION"
: > "$fake_src/scripts/versions.sh"
printf 'all:\n\t@true\n' > "$fake_src/Makefile"
printf '#!/bin/sh\necho wine-1.0\n' > "$fake_prefix/1.0.0/bin/wine"
printf '#!/bin/sh\nexit 0\n' > "$fake_prefix/1.0.0/bin/lsw"
chmod 755 "$fake_prefix/1.0.0/bin/wine" "$fake_prefix/1.0.0/bin/lsw"
ln -s 1.0.0 "$fake_prefix/current"
cat > "$fake_src/scripts/install-user.sh" <<'EOF'
#!/bin/sh
set -e
root=$LSW_ROOT/9.9.9
mkdir -p "$root/bin"
if [ -n "$FAKE_BROKEN" ]; then
	printf '#!/bin/sh\necho wine-broken >&2\nexit 1\n' > "$root/bin/wine"
else
	printf '#!/bin/sh\necho wine-9.9.9\n' > "$root/bin/wine"
fi
cat > "$root/bin/wineboot" <<'BOOT'
#!/bin/sh
echo "wineboot $* in $WINEPREFIX" >> "${FAKE_LOG:-/dev/null}"
case ${FAKE_WINEBOOT:-good} in
fail) echo "wineboot failed" >&2; exit 1 ;;
warn) echo "wine: warning: failed to update prefix" >&2; exit 0 ;;
esac
exit 0
BOOT
printf '#!/bin/sh\nexit 0\n' > "$root/bin/lsw"
chmod 755 "$root/bin/wine" "$root/bin/wineboot" "$root/bin/lsw"
EOF
printf '#!/bin/sh\nexit 0\n' > "$fake_src/scripts/install-module.sh"
chmod 755 "$fake_src/scripts/install-user.sh" "$fake_src/scripts/install-module.sh"
fake_update() {
	env FAKE_BROKEN="${FAKE_BROKEN:-}" \
		FAKE_WINEBOOT="${FAKE_WINEBOOT:-good}" FAKE_LOG="$fake_log" \
		LSW_SOURCE="$fake_src" \
		LSW_ROOT="$fake_prefix/current" XDG_DATA_HOME="$fake_prefix/data" \
		XDG_RUNTIME_DIR="$fake_prefix/run" HOME="$fake_prefix/home" \
		LSW_TOOL_TIMEOUT=1 lsw update "$@"
}
FAKE_BROKEN=1 fake_update >"$fake_out" 2>&1
got=$?
check "a source update with a broken smoke is refused" test "$got" = 3
check "and says why" grep -q \
	'^bju: 9\.9\.9 failed its smoke test: .*exited with status 1; 1\.0\.0 is still the one in use$' \
	"$fake_out"
check "current is unchanged after a failed source update" test \
	"$(readlink "$fake_prefix/current")" = 1.0.0
check "the old tree is kept after a failed source update" test \
	-f "$fake_prefix/1.0.0/bin/wine"
check "the failed staging is gone" sh -c \
	'! find "$1" -maxdepth 1 -name ".staging-*" | grep .' sh "$fake_prefix"
check "the failed version is not in place" test ! -e "$fake_prefix/9.9.9"
check "the failed smoke did not refresh the prefix" test ! -s "$fake_log"

FAKE_WINEBOOT=fail fake_update >"$fake_out" 2>&1
got=$?
check "a source update with a failed wineboot is rolled back" test "$got" = 3
check "and says why" grep -q \
	'^bju: the prefix refresh failed; 1\.0\.0 is still the one in use$' \
	"$fake_out"
check "and names the failed prefix" grep -qE \
	'^bju: wineboot -u failed in .*prefixes/work \(status 1\)$' "$fake_out"
check "current is back after a failed wineboot" test \
	"$(readlink "$fake_prefix/current")" = 1.0.0
check "the old tree is kept after a failed wineboot" test \
	-f "$fake_prefix/1.0.0/bin/wine"
check "the rolled-back version is not in place" test ! -e "$fake_prefix/9.9.9"
check "no staging is left after a failed wineboot" sh -c \
	'! find "$1" -maxdepth 1 -name ".staging-*" | grep .' sh "$fake_prefix"
check "wineboot ran in the prefix before the rollback" grep -q \
	"wineboot -u in .*prefixes/work" "$fake_log"

FAKE_WINEBOOT=warn fake_update >"$fake_out" 2>&1
got=$?
check "a source update with a good smoke and a wineboot warning succeeds" test "$got" = 0
check "current moved to the new source version" test \
	"$(readlink "$fake_prefix/current")" = 9.9.9
check "the old version is removed after a good update" test ! -e "$fake_prefix/1.0.0"
check "no staging is left after a good update" sh -c \
	'! find "$1" -maxdepth 1 -name ".staging-*" | grep .' sh "$fake_prefix"
rm -rf "$fake_src" "$fake_prefix" "$fake_out"
# devtmpfs applies the mode that the module asks for
check "device for everybody" sh -c '[ "$(stat -c %a /dev/lsw)" = 666 ]'
lsw status

useradd -m winuser
cp "$top/build/win/args64.exe" "$top/build/win/args32.exe" "$top/build/win/testdll64.dll" /home/winuser/
chown winuser /home/winuser/*
chmod 755 /home/winuser/*.exe /home/winuser/*.dll
as_user() { su -s /bin/bash - winuser -c "$1"; }
# 42 is what the program returns; the prefix gets created on the way
check "64-bit program" as_user './args64.exe one two; [ $? = 42 ]'
check "32-bit program" as_user './args32.exe one two; [ $? = 42 ]'
check "DLL" as_user './testdll64.dll Entry x | grep "dll 64-bit"'
check "uses the module" as_user 'WINEDEBUG=+sync ./args64.exe 2>&1 | grep -q "lsw: up and running"'
check "default prefix" as_user 'test -d ~/.local/share/lsw/prefix/drive_c/windows'
as_user 'lsw kill'
sleep 2

check "uninstall.sh" "$top/scripts/uninstall.sh"
check "module unloaded" sh -c '! grep -q "^lsw " /proc/modules'
check "nothing left behind" sh -c '! ls -d /usr/bin/bju /usr/bin/bju-session /usr/bin/lsw /usr/bin/lsw-session /opt/lsw /usr/src/lsw-* /usr/lib/modules-load.d/lsw.conf /usr/share/applications/bju.desktop /usr/share/applications/lsw.desktop /usr/lib/systemd/user/lsw-session@.service /usr/lib/systemd/system/lsw-net-reconcile.service /usr/lib/systemd/system/sysinit.target.wants/lsw-net-reconcile.service /usr/share/steam/compatibilitytools.d/lsw 2>/dev/null &&
	! find /lib/modules -name "lsw.ko*" | grep .'
check "/opt/lsw is empty or gone" sh -c '[ ! -d /opt/lsw ] || ! find /opt/lsw -mindepth 1 | grep .'
check "user data is kept" test -d /home/winuser/.local/share/lsw/prefix/drive_c
check "programs do not run any more" as_user '! ./args64.exe 2>/dev/null'
exit $status
