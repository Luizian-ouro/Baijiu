#!/bin/bash
# Runs inside the guest: load the module and run all kernel-level tests.
cd "$LSW_TOP" || exit 1
ko=build/module/$(uname -r)/kernel/lsw.ko
insmod "$ko" ntsync_node=1 || exit 1
[ -w /sys/kernel/debug/kmemleak ] || mount -t debugfs d /sys/kernel/debug 2>/dev/null
fail=0
echo "== mainline ntsync selftest on lsw"
build/tests/ntsync_test | grep -vE '^#  (RUN|  )|^ok' || true
[ "${PIPESTATUS[0]}" = 0 ] || fail=1
echo "== lsw tests"
build/tests/lsw_test | grep -vE '^#  RUN|^ok' || true
[ "${PIPESTATUS[0]}" = 0 ] || fail=1
rmmod lsw || fail=1
if [ -w /sys/kernel/debug/kmemleak ]; then
	echo scan > /sys/kernel/debug/kmemleak; sleep 6
	echo scan > /sys/kernel/debug/kmemleak
	cat /sys/kernel/debug/kmemleak
	grep -q lsw /sys/kernel/debug/kmemleak && fail=1
fi
exit $fail
