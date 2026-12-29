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
check "session command" test -x /usr/bin/lsw-session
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
check "uses the module" as_user './args64.exe 2>&1 | grep "lsw: up and running" || lsw status | grep -i "in use"'
check "default prefix" as_user 'test -d ~/.local/share/lsw/prefix/drive_c/windows'
as_user 'lsw kill'
sleep 2

check "uninstall.sh" "$top/scripts/uninstall.sh"
check "module unloaded" sh -c '! grep -q "^lsw " /proc/modules'
check "nothing left behind" sh -c '! ls -d /usr/bin/lsw /opt/lsw /usr/src/lsw-* /usr/lib/modules-load.d/lsw.conf /usr/share/applications/lsw.desktop 2>/dev/null &&
	! find /lib/modules -name "lsw.ko*" | grep .'
check "user data is kept" test -d /home/winuser/.local/share/lsw/prefix/drive_c
check "programs do not run any more" as_user '! ./args64.exe 2>/dev/null'
exit $status
