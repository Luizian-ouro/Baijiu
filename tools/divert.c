// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * lsw-net divert - all frames of an interface, for the filter drivers of Windows programs
 *
 * Such a driver is between the network card and everything else: it gets each frame that arrives or
 * is to be sent, and only what it passes on goes any further.  Two TAP interfaces lead to it, one for each
 * direction, and four small programs in the kernel lead the frames there and back:
 *
 *	card -> interface, ingress -> TAP "in" -> driver -> TAP "in", ingress -> interface, ingress -> Linux
 *	Linux -> interface, egress -> TAP "out" -> driver -> TAP "out", ingress -> interface, egress -> card
 *
 * What comes back passes the interface once more.  The programs know it by its mark, and remove that.
 *
 * Processes with drivers can do this for the same interface independently of each other.  Then each is a
 * level: the first one, 1, is next to the card.  The mark says which levels a frame has been through.
 *
 * The programs work as long as their links are open.  Whoever wants the frames has the only file descriptors, so
 * when the process ends, for whatever reason, the interface works as before.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include "lsw-net.h"

/* these are newer than the headers of some distributions */
#define TCX_NEXT	-1
#define TCX_INGRESS	46
#define TCX_EGRESS	47
#define TCX_FRONT	(1u << 3)

#define MARK		0x4c5357	/* "LSW", above the level */
#define MAX_LEVEL	99
#define TAP_MTU		65521		/* the most that there is */

#define INSN(op, d, s, o, i) ((struct bpf_insn){ .code = (op), .dst_reg = (d), .src_reg = (s), .off = (o), .imm = (i) })
#define MOV(d, i)	INSN(BPF_ALU64 | BPF_MOV | BPF_K, d, 0, 0, i)
#define MOV_REG(d, s)	INSN(BPF_ALU64 | BPF_MOV | BPF_X, d, s, 0, 0)
#define ALU(op, d, i)	INSN(BPF_ALU64 | (op) | BPF_K, d, 0, 0, i)
#define JUMP(op, d, i, o) INSN(BPF_JMP | (op) | BPF_K, d, 0, o, i)
#define LOAD_MARK(d, s)	INSN(BPF_LDX | BPF_MEM | BPF_W, d, s, offsetof(struct __sk_buff, mark), 0)
#define SET_MARK(d, i)	INSN(BPF_ST | BPF_MEM | BPF_W, d, 0, offsetof(struct __sk_buff, mark), i)
#define CALL(f)		INSN(BPF_JMP | BPF_CALL, 0, 0, 0, f)
#define EXIT()		INSN(BPF_JMP | BPF_EXIT, 0, 0, 0, 0)

static long sys_bpf(int cmd, void *attr, unsigned int size)
{
	return syscall(SYS_bpf, cmd, attr, size);
}

static int load(const struct bpf_insn *insns, unsigned int count)
{
	union bpf_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.prog_type = BPF_PROG_TYPE_SCHED_CLS;
	attr.insns = (uintptr_t)insns;
	attr.insn_cnt = count;
	attr.license = (uintptr_t)"LGPL";
	return sys_bpf(BPF_PROG_LOAD, &attr, sizeof(attr));
}

/* from the interface to the driver */
static int load_there(unsigned int level, unsigned int tap, int outgoing)
{
	const struct bpf_insn insns[] = {
		LOAD_MARK(BPF_REG_2, BPF_REG_1),
		MOV_REG(BPF_REG_3, BPF_REG_2),
		ALU(BPF_RSH, BPF_REG_3, 8),
		JUMP(BPF_JNE, BPF_REG_3, MARK, 6),
		/* incoming frames go up through the levels, and others down */
		ALU(BPF_AND, BPF_REG_2, 0xff),
		JUMP(outgoing ? BPF_JGT : BPF_JLT, BPF_REG_2, level, 4),
		JUMP(BPF_JNE, BPF_REG_2, level, 1),
		SET_MARK(BPF_REG_1, 0),
		MOV(BPF_REG_0, TCX_NEXT),
		EXIT(),
		MOV(BPF_REG_1, tap),
		MOV(BPF_REG_2, 0),
		CALL(BPF_FUNC_redirect),
		EXIT(),
	};
	return load(insns, sizeof(insns) / sizeof(insns[0]));
}

/* and back */
static int load_back(unsigned int level, unsigned int index, int outgoing)
{
	const struct bpf_insn insns[] = {
		SET_MARK(BPF_REG_1, MARK << 8 | level),
		MOV(BPF_REG_1, index),
		MOV(BPF_REG_2, outgoing ? 0 : BPF_F_INGRESS),
		CALL(BPF_FUNC_redirect),
		EXIT(),
	};
	return load(insns, sizeof(insns) / sizeof(insns[0]));
}

static int attach(int prog, unsigned int index, int type, unsigned int flags)
{
	struct {
		uint32_t prog_fd, target_ifindex, attach_type, flags;
		uint32_t relative_fd, pad;
		uint64_t expected_revision;
	} attr = { .prog_fd = prog, .target_ifindex = index, .attach_type = type, .flags = flags };
	int ret, err;

	if (prog == -1)
		return -1;
	ret = sys_bpf(BPF_LINK_CREATE, &attr, sizeof(attr));
	err = errno;
	close(prog);
	errno = err;
	return ret;
}

/* Linux itself has nothing to say on it */
static int create_tap(const char *name, unsigned int *index)
{
	struct ifreq ifr = { .ifr_flags = IFF_TAP | IFF_NO_PI | IFF_TUN_EXCL };
	char path[80];
	int fd, s, err = 0;

	fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC | O_NONBLOCK);
	if (fd == -1)
		return -1;
	strcpy(ifr.ifr_name, name);
	if (ioctl(fd, TUNSETIFF, &ifr))
		goto failed;
	*index = if_nametoindex(name);
	snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/disable_ipv6", name);
	s = open(path, O_WRONLY | O_CLOEXEC);
	if (s != -1) {
		if (write(s, "1", 1) != 1)
			err = errno;
		close(s);
	}
	s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	ifr.ifr_mtu = TAP_MTU;
	if (ioctl(s, SIOCSIFMTU, &ifr))
		err = errno;
	ifr.ifr_flags = IFF_UP | IFF_NOARP;
	if (ioctl(s, SIOCSIFFLAGS, &ifr))
		err = errno;
	close(s);
	if (!err)
		return fd;
	errno = err;
failed:
	err = errno;
	close(fd);
	errno = err;
	return -1;
}

/* one at a time for each interface, so that the order of the levels is right */
static int lock(unsigned int index)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0), i;
	socklen_t len;

	len = offsetof(struct sockaddr_un, sun_path) + 1 + sprintf(addr.sun_path + 1, "lsw-net divert %u", index);
	for (i = 0; bind(fd, (struct sockaddr *)&addr, len); i++) {
		if (errno != EADDRINUSE || i == 200)
			return -1;
		usleep(10000);
	}
	return fd;
}

/* above those that are there already */
static unsigned int get_level(unsigned int index)
{
	struct if_nameindex *list = if_nameindex();
	unsigned int i, other, level, ret = 1;

	for (i = 0; list && list[i].if_index; i++)
		if (sscanf(list[i].if_name, DIVERT_IN "%u.%u", &other, &level) == 2 && other == index && level >= ret)
			ret = level + 1;
	if_freenameindex(list);
	return ret;
}

int divert(int argc, char **argv)
{
	char name_in[40], name_out[40], name[IF_NAMESIZE];
	unsigned int index, in, out, level, i;
	struct ifreq ifr = { 0 };
	int fds[6];

	if (argc != 1 || !(index = strtoul(argv[0], NULL, 10)))
		return usage();
	if (!if_indextoname(index, name))
		return errno;
	fds[0] = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	strcpy(ifr.ifr_name, name);
	if (ioctl(fds[0], SIOCGIFHWADDR, &ifr))
		return errno;
	close(fds[0]);
	if (ifr.ifr_hwaddr.sa_family != ARPHRD_ETHER)
		return EOPNOTSUPP;

	if (lock(index) == -1)
		return errno;
	if ((level = get_level(index)) > MAX_LEVEL)
		return EMFILE;
	if (snprintf(name_in, sizeof(name_in), DIVERT_IN "%u.%u", index, level) >= IF_NAMESIZE ||
	    snprintf(name_out, sizeof(name_out), DIVERT_OUT "%u.%u", index, level) >= IF_NAMESIZE)
		return ERANGE;

	/* the way back has to be there first */
	if ((fds[0] = create_tap(name_in, &in)) == -1 ||
	    (fds[1] = create_tap(name_out, &out)) == -1 ||
	    (fds[2] = attach(load_back(level, index, 0), in, TCX_INGRESS, 0)) == -1 ||
	    (fds[3] = attach(load_back(level, index, 1), out, TCX_INGRESS, 0)) == -1 ||
	    (fds[4] = attach(load_there(level, in, 0), index, TCX_INGRESS, 0)) == -1 ||
	    (fds[5] = attach(load_there(level, out, 1), index, TCX_EGRESS, TCX_FRONT)) == -1)
		return errno;
	for (i = 0; i < 2; i++)
		fcntl(fds[i], F_SETFL, O_RDWR);
	return send_files(fds, sizeof(fds) / sizeof(fds[0]));
}
