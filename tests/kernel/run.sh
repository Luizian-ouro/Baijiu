#!/bin/bash
# Run the module's tests; as root, on a machine whose kernel may crash.
# tests/qemu/run.sh -k <release> -- tests/kernel/run.sh
top=$(cd "$(dirname "$0")/../.." && pwd)
bin=${BIN:-$top/build/tests}
status=0
module=${MODULE:-$top/build/module/$(uname -r)/kernel/lsw.ko}
insmod "$module" hw=everything 2>/dev/null && { echo "FAIL hw=everything is accepted"; status=1; }
# hardware access; "full" would do as it says anywhere but in a virtual machine
for level in off sensors ${QEMU:+full}; do
	insmod "$module" hw=$level || exit 1
	"$bin/lsw_hw_test" $level || status=1
	rmmod lsw || exit 1
done
# it is no reason not to load that the kernel has the other driver
if modprobe ntsync 2>/dev/null; then
	insmod "$module" ntsync_node=1 && [ -e /dev/lsw ] && rmmod lsw || {
		echo "FAIL ntsync_node=1 with the ntsync driver"; status=1; }
fi
insmod "$module" "$@" || exit 1
"$bin/lsw_test" || status=1
"$bin/lsw_call_test" || status=1
"$bin/lsw_fuzz" "${FUZZ:-10}" || status=1
# the stock ntsync tests, against our device
if [ -e /dev/ntsync ]; then
	mount --bind /dev/lsw /dev/ntsync || status=1
else
	ln -s lsw /dev/ntsync
fi
"$bin/ntsync_test" || status=1
umount /dev/ntsync 2>/dev/null
rmmod lsw || status=1
exit $status
