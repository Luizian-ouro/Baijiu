#!/bin/bash
# Boot a kernel in QEMU on top of a copy-on-write view of the host's root
# filesystem and run a command in it.  The host is never modified.
#
#   run.sh [-k release|bzImage] [-m memory] [-c cpus] [-t timeout] [-e file] -- command...
#
# The exit status is that of the command; 124 on timeout, 125 if the guest
# died before finishing.  Kernel warnings and oopses make the run fail (126).
# With -e, files the command leaves in $LSW_OUT are copied to that directory.
# QEMU_ARGS holds more arguments for QEMU, APPEND more for the kernel.
set -e
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)

kernel=$(uname -r) mem=4G cpus=$(nproc) timeout=600 export_dir=
while getopts k:m:c:t:e: o; do
	case $o in
	k) kernel=$OPTARG ;;
	m) mem=$OPTARG ;;
	c) cpus=$OPTARG ;;
	t) timeout=$OPTARG ;;
	e) export_dir=$OPTARG ;;
	*) exit 2 ;;
	esac
done
shift $((OPTIND - 1))

work=$(mktemp -d "${TMPDIR:-/tmp}/lsw-qemu.XXXXXX")
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/root/bin" "$work/out"
cp "$(command -v busybox)" "$work/root/bin/busybox"

if [ -f "$kernel" ]; then
	image=$kernel		# must have 9p, overlayfs and virtio built in
else
	image=/boot/vmlinuz-$kernel
	# Arch and its children keep the image next to the modules
	[ -f "$image" ] || image=/usr/lib/modules/$kernel/vmlinuz
	[ -f "$image" ] || { echo "no kernel image for $kernel: $image" >&2; exit 2; }
	# In dependency order.
	for m in 9pnet_virtio 9p overlay; do
		modprobe -S "$kernel" --show-depends "$m" 2>/dev/null |
			awk '$1 == "insmod" { print $2 }'
	done | awk '!seen[$0]++' | while read -r f; do
		n=$(basename "$f" .zst)
		case $f in
		*.zst) zstd -qdc "$f" > "$work/root/$n" ;;
		*)     cp "$f" "$work/root/$n" ;;
		esac
		echo "/$n" >> "$work/root/modules"
	done
fi

cat > "$work/root/init" <<'INIT'
#!/bin/busybox sh
b=/bin/busybox
$b mkdir -p /proc /sys /dev /lower /rw /new
$b mount -t proc proc /proc
$b mount -t devtmpfs dev /dev
[ -f /modules ] && while read -r m; do $b insmod "$m"; done < /modules
o=trans=virtio,version=9p2000.L,msize=512000
$b mount -t 9p -o $o,ro,cache=loose hostroot /lower || exec $b poweroff -f
$b mount -t tmpfs -o size=75% rw /rw
$b mkdir -p /rw/up /rw/work
$b mount -t overlay -o lowerdir=/lower,upperdir=/rw/up,workdir=/rw/work root /new ||
	exec $b poweroff -f
for d in proc sys dev tmp run; do $b mkdir -p /new/$d; done
$b mount --move /proc /new/proc
$b mount --move /dev /new/dev
$b mount -t sysfs sys /new/sys
$b mount -t tmpfs -o mode=1777 tmp /new/tmp
$b mount -t tmpfs run /new/run
$b mkdir -p /new/dev/pts /new/dev/shm /new/run/lsw-out
$b ln -s /proc/self/fd /new/dev/fd
$b mount -t devpts pts /new/dev/pts
$b mount -t tmpfs -o mode=1777 shm /new/dev/shm
$b mount -t 9p -o $o,cache=none out /new/run/lsw-out
$b ip link set lo up 2>/dev/null
exec $b switch_root /new /run/lsw-out/stage2
INIT
chmod +x "$work/root/init"

printf '%q ' "$@" > "$work/out/command"
cat > "$work/out/stage2" <<STAGE2
#!/bin/bash
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root TERM=dumb QEMU=1 LSW_TOP=${top@Q} LSW_OUT=/run/lsw-out/files
mkdir -p \$LSW_OUT
[ -d /sys/kernel/tracing ] && mount -t tracefs t /sys/kernel/tracing 2>/dev/null
hostname lsw-test
ulimit -n 65536
cd ${PWD@Q}
bash /run/lsw-out/command < /dev/null
echo \$? > /run/lsw-out/status
dmesg > /run/lsw-out/dmesg
sync
exec 2> /dev/null	# the root file system goes away first
{ echo o > /proc/sysrq-trigger; while :; do :; done; }	# nothing can be read any more
STAGE2
chmod +x "$work/out/stage2"

(cd "$work/root" && find . | cpio -o -H newc --quiet) > "$work/initrd"

# QEMU before 9.1 faults on an IRET from user mode to user mode, which Wine
# uses, when it emulates SMAP.
# With AVX2, threads of Mesa's software renderer fault on addresses that their
# registers cannot give (QEMU 8.2, with and without LSW).
# TB_SIZE limits the memory for translated code (MiB, up to 1024 without it).
accel=tcg,thread=multi${TB_SIZE:+,tb-size=$TB_SIZE} cpu=max,smap=off,avx2=off
[ -w /dev/kvm ] && accel=kvm cpu=max

set +e
timeout --foreground "$timeout" qemu-system-x86_64 \
	-accel "$accel" -cpu "$cpu" -smp "$cpus" -m "$mem" \
	-nodefaults -no-user-config -display none -no-reboot -serial stdio \
	-device virtio-rng-pci -device edu \
	-virtfs local,path=/,mount_tag=hostroot,security_model=none,readonly=on,multidevs=remap \
	-virtfs local,path="$work/out",mount_tag=out,security_model=none,multidevs=remap \
	$QEMU_ARGS -kernel "$image" -initrd "$work/initrd" \
	-append "console=ttyS0 loglevel=4 panic=1 oops=panic sysrq_always_enabled mitigations=${MITIGATIONS:-auto} ${APPEND:-}" \
	< /dev/null | stdbuf -o0 tr -d '\r'
qemu=${PIPESTATUS[0]}

[ -n "$export_dir" ] && mkdir -p "$export_dir" && cp -r "$work/out/files/." "$export_dir/" 2>/dev/null
[ "$qemu" = 124 ] && { echo "run.sh: timeout" >&2; exit 124; }
[ -f "$work/out/status" ] || { echo "run.sh: guest died" >&2; exit 125; }
# Vulnerability advisories at boot are not a kernel bug: the Azure runners'
# kernel prints, for example, "Speculative Return Stack Overflow: WARNING: See
# https://kernel.org/doc/html/latest/admin-guide/hw-vuln/srso.html".
[ -f "$work/out/dmesg" ] || { echo "run.sh: the guest left no dmesg" >&2; exit 125; }
if grep -E 'BUG:|WARNING:|Oops|general protection|INFO: (possible|task|rcu|lockdep|trying)|KASAN|refcount_t|unreferenced' \
	"$work/out/dmesg" |
   grep -vF 'WARNING: See https://kernel.org/doc/html/latest/admin-guide/hw-vuln/'; then
	cat "$work/out/dmesg"
	echo "run.sh: kernel complained" >&2
	exit 126
fi
exit "$(cat "$work/out/status")"
