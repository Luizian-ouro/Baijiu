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
unset LSW_SOURCE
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
