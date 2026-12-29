// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * lsw-net - network interfaces for the network drivers of Windows programs
 *
 * An adapter of such a driver is a TAP or TUN interface.  Creating and configuring one takes
 * CAP_NET_ADMIN, which neither Wine nor the programs in it should have.  So this program can be
 * given it, for a group of users:
 *
 *	chown root:GROUP lsw-net; chmod 750 lsw-net
 *	setcap cap_net_admin,cap_net_raw,cap_bpf+ep lsw-net
 *
 * Whoever may run it can then do what a VPN client can: see and change the traffic of this machine.
 * It only changes interfaces that it has created itself, and only for those who have their file,
 * /dev/net/tun, which is given to it as file descriptor 3.
 *
 *	lsw-net create tap|tun [index N]
 *	lsw-net set [mtu N] [alias TEXT] [speed N] [up|down]
 *	lsw-net addr add|del ADDRESS/PREFIX
 *	lsw-net route add|del ADDRESS/PREFIX [via ADDRESS] [metric N]
 *	lsw-net bypass add|del ADDRESS
 *	lsw-net neigh add|del ADDRESS MAC
 *	lsw-net dns [ADDRESS...] [search DOMAIN...]
 *	lsw-net capture VERSION
 *	lsw-net frames INDEX
 *	lsw-net divert INDEX
 *
 * A bypass is for the server at the other end of a VPN, which must stay reachable the way it is now,
 * when a route to everything goes into the VPN.  The name servers are given to systemd-resolved.
 *
 * The last three want a socket instead of an interface.  One is for drivers that filter packets, see
 * capture.c.  The others send file descriptors back: a packet socket, with which drivers that bind to
 * network adapters get and send frames of an Ethernet interface, or what drivers need to decide about
 * these frames, see divert.c.
 *
 * The exit status is an error number.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/ethtool.h>
#include <linux/filter.h>
#include <linux/if_addr.h>
#include <linux/if_ether.h>
#include <linux/if_link.h>
#include <linux/if_packet.h>
#include <linux/if_tun.h>
#include <linux/ip.h>
#include <linux/neighbour.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "lsw-net.h"
#include "lsw.h"

#define TUN_FD	3
#define RTPROT_BYPASS 76	/* nobody else's number, so that only our own routes are removed */
#define ALIAS_SIZE 256	/* IFALIASZ, which is not where <net/if.h> is used */

struct request {
	struct nlmsghdr hdr;
	union {
		struct ifinfomsg link;
		struct ifaddrmsg addr;
		struct rtmsg route;
		struct ndmsg neigh;
	};
	char attrs[1024];
};

struct address {
	int family, prefix;
	unsigned int size;
	unsigned char data[16];
};

int usage(void)
{
	fprintf(stderr, "lsw-net is started by the network drivers of LSW, with an interface\n");
	return EINVAL;
}

static void add_attr(struct request *req, int type, const void *data, unsigned int size)
{
	struct rtattr *attr = (struct rtattr *)((char *)req + NLMSG_ALIGN(req->hdr.nlmsg_len));

	if ((char *)attr + RTA_SPACE(size) > (char *)(req + 1))
		exit(EINVAL);
	attr->rta_type = type;
	attr->rta_len = RTA_LENGTH(size);
	memcpy(RTA_DATA(attr), data, size);
	req->hdr.nlmsg_len = NLMSG_ALIGN(req->hdr.nlmsg_len) + RTA_SPACE(size);
}

static void init_request(struct request *req, int type, int flags, unsigned int size)
{
	memset(req, 0, sizeof(*req));
	req->hdr.nlmsg_len = NLMSG_LENGTH(size);
	req->hdr.nlmsg_type = type;
	req->hdr.nlmsg_flags = NLM_F_REQUEST | flags;
	req->hdr.nlmsg_seq = 1;
}

/* Returns an error number.  The answer to a request that asks for something is put into reply. */
static int send_request(struct request *req, struct request *reply)
{
	struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
	char buffer[8192];
	struct nlmsghdr *hdr = (struct nlmsghdr *)buffer;
	ssize_t size;
	int fd, ret = EIO;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd == -1)
		return errno;
	if (!reply)
		req->hdr.nlmsg_flags |= NLM_F_ACK;
	if (sendto(fd, req, req->hdr.nlmsg_len, 0, (struct sockaddr *)&kernel, sizeof(kernel)) == -1 ||
	    (size = recv(fd, buffer, sizeof(buffer), 0)) == -1) {
		ret = errno;
	} else if (NLMSG_OK(hdr, size)) {
		if (hdr->nlmsg_type == NLMSG_ERROR) {
			ret = -((struct nlmsgerr *)NLMSG_DATA(hdr))->error;
		} else if (reply && hdr->nlmsg_len <= sizeof(*reply)) {
			memset(reply, 0, sizeof(*reply));
			memcpy(reply, hdr, hdr->nlmsg_len);
			ret = 0;
		}
	}
	close(fd);
	return ret;
}

/* the interface that the file belongs to, if it is one of ours */
static unsigned int get_interface(void)
{
	struct ifreq ifr = { 0 };

	if (ioctl(TUN_FD, TUNGETIFF, &ifr))
		exit(errno == EINVAL ? EBADF : errno);
	if (strncmp(ifr.ifr_name, PREFIX, strlen(PREFIX)))
		exit(EPERM);
	return if_nametoindex(ifr.ifr_name);
}

static int parse_address(const char *str, struct address *addr, int with_prefix)
{
	char copy[64], *slash, *end;
	int bits;

	if (strlen(str) >= sizeof(copy))
		return 0;
	strcpy(copy, str);
	memset(addr, 0, sizeof(*addr));
	slash = strchr(copy, '/');
	if (slash)
		*slash++ = 0;
	addr->family = strchr(copy, ':') ? AF_INET6 : AF_INET;
	addr->size = addr->family == AF_INET6 ? 16 : 4;
	bits = addr->size * 8;
	if (inet_pton(addr->family, copy, addr->data) != 1)
		return 0;
	addr->prefix = bits;
	if (!slash)
		return 1;
	addr->prefix = strtol(slash, &end, 10);
	return with_prefix && *slash && !*end && addr->prefix >= 0 && addr->prefix <= bits;
}

static int parse_number(const char *str, uint32_t *value)
{
	char *end;
	unsigned long n = strtoul(str, &end, 10);

	*value = n;
	return *str >= '0' && *str <= '9' && !*end && n <= UINT32_MAX;
}

/* Nothing is to go this way while the adapter has no connection.  If it can't be done, a route just
 * needs to be removed by the program that has added it. */
static void ignore_routes_without_link(const char *name)
{
	struct {
		struct rtattr spec, inet, conf, value;
		uint32_t on;
	} attr = {
		{ sizeof(attr), IFLA_AF_SPEC },
		{ sizeof(attr) - 4, AF_INET },
		{ sizeof(attr) - 8, IFLA_INET_CONF },
		{ sizeof(attr) - 12, IPV4_DEVCONF_IGNORE_ROUTES_WITH_LINKDOWN },
		1
	};
	struct request req;
	char path[128];
	int fd;

	init_request(&req, RTM_NEWLINK, 0, sizeof(req.link));
	req.link.ifi_index = if_nametoindex(name);
	add_attr(&req, IFLA_AF_SPEC, &attr.inet, sizeof(attr) - sizeof(attr.spec));
	send_request(&req, NULL);

	snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/ignore_routes_with_linkdown", name);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd == -1)
		return;
	if (write(fd, "1", 1) != 1)
		fprintf(stderr, "cannot write to %s\n", path);
	close(fd);
}

static int create(int argc, char **argv)
{
	struct ifreq ifr = { 0 };
	uint32_t index = 0;

	if (argc != 1 && (argc != 3 || strcmp(argv[1], "index") || !parse_number(argv[2], &index)))
		return usage();
	if (!strcmp(argv[0], "tap"))
		ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	else if (!strcmp(argv[0], "tun"))
		ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
	else
		return usage();
	strcpy(ifr.ifr_name, PREFIX "%d");
	/* the number that it had the last time, if that is free */
	if (index && ioctl(TUN_FD, TUNSETIFINDEX, &index))
		index = 0;
	if (ioctl(TUN_FD, TUNSETIFF, &ifr)) {
		if (!index || errno != EBUSY)
			return errno;
		index = 0;
		if (ioctl(TUN_FD, TUNSETIFINDEX, &index) || ioctl(TUN_FD, TUNSETIFF, &ifr))
			return errno;
	}
	ignore_routes_without_link(ifr.ifr_name);
	return 0;
}

/* in Mbit/s; only for programs that ask */
static void set_speed(unsigned int index, uint32_t speed)
{
	struct ethtool_cmd cmd = { .cmd = ETHTOOL_GSET };
	struct ifreq ifr = { .ifr_data = (void *)&cmd };
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

	if (fd == -1)
		return;
	if (if_indextoname(index, ifr.ifr_name) && !ioctl(fd, SIOCETHTOOL, &ifr)) {
		cmd.cmd = ETHTOOL_SSET;
		cmd.duplex = DUPLEX_FULL;
		ethtool_cmd_speed_set(&cmd, speed);
		ioctl(fd, SIOCETHTOOL, &ifr);
	}
	close(fd);
}

static int set(int argc, char **argv)
{
	unsigned int index = get_interface();
	struct request req;
	uint32_t mtu, speed;

	init_request(&req, RTM_NEWLINK, 0, sizeof(req.link));
	req.link.ifi_index = index;
	for (; argc; argc--, argv++) {
		if (!strcmp(argv[0], "up")) {
			req.link.ifi_change = IFF_UP;
			req.link.ifi_flags = IFF_UP;
		} else if (!strcmp(argv[0], "down")) {
			req.link.ifi_change = IFF_UP;
		} else if (!strcmp(argv[0], "mtu") && argc > 1 && parse_number(argv[1], &mtu)) {
			add_attr(&req, IFLA_MTU, &mtu, sizeof(mtu));
			argc--, argv++;
		} else if (!strcmp(argv[0], "speed") && argc > 1 && parse_number(argv[1], &speed)) {
			set_speed(index, speed);
			argc--, argv++;
		} else if (!strcmp(argv[0], "alias") && argc > 1 && strlen(argv[1]) < ALIAS_SIZE) {
			add_attr(&req, IFLA_IFALIAS, argv[1], strlen(argv[1]));
			argc--, argv++;
		} else {
			return usage();
		}
	}
	return send_request(&req, NULL);
}

static int set_address(int argc, char **argv)
{
	unsigned int index = get_interface();
	int add = argc && !strcmp(argv[0], "add");
	struct request req;
	struct address addr;

	if (argc != 2 || (!add && strcmp(argv[0], "del")) || !parse_address(argv[1], &addr, 1))
		return usage();
	init_request(&req, add ? RTM_NEWADDR : RTM_DELADDR, add ? NLM_F_CREATE | NLM_F_EXCL : 0, sizeof(req.addr));
	req.addr.ifa_family = addr.family;
	req.addr.ifa_prefixlen = addr.prefix;
	req.addr.ifa_index = index;
	add_attr(&req, IFA_LOCAL, addr.data, addr.size);
	add_attr(&req, IFA_ADDRESS, addr.data, addr.size);
	if (addr.family == AF_INET && addr.prefix < 31) {
		uint32_t broadcast;

		memcpy(&broadcast, addr.data, 4);
		broadcast |= htonl(addr.prefix ? (1u << (32 - addr.prefix)) - 1 : ~0u);
		add_attr(&req, IFA_BROADCAST, &broadcast, 4);
	}
	return send_request(&req, NULL);
}

/* A new route goes in front of those that are as good as it, so that a VPN can take over. */
static void init_route(struct request *req, int add, const struct address *addr)
{
	init_request(req, add ? RTM_NEWROUTE : RTM_DELROUTE, add ? NLM_F_CREATE : 0, sizeof(req->route));
	req->route.rtm_family = addr->family;
	req->route.rtm_dst_len = addr->prefix;
	req->route.rtm_table = RT_TABLE_MAIN;
	req->route.rtm_type = RTN_UNICAST;
	req->route.rtm_protocol = add ? RTPROT_STATIC : RTPROT_UNSPEC;
	req->route.rtm_scope = add ? RT_SCOPE_LINK : RT_SCOPE_NOWHERE;
	if (addr->prefix)
		add_attr(req, RTA_DST, addr->data, addr->size);
}

static int set_route(int argc, char **argv)
{
	unsigned int index = get_interface();
	int add = argc && !strcmp(argv[0], "add");
	struct address addr, via;
	struct request req;
	uint32_t metric;

	if (argc < 2 || (!add && strcmp(argv[0], "del")) || !parse_address(argv[1], &addr, 1))
		return usage();
	init_route(&req, add, &addr);
	add_attr(&req, RTA_OIF, &index, sizeof(index));
	for (argc -= 2, argv += 2; argc > 1; argc -= 2, argv += 2) {
		if (!strcmp(argv[0], "via") && parse_address(argv[1], &via, 0) && via.family == addr.family) {
			add_attr(&req, RTA_GATEWAY, via.data, via.size);
			req.route.rtm_scope = add ? RT_SCOPE_UNIVERSE : RT_SCOPE_NOWHERE;
			/* Windows doesn't ask whether the gateway can be reached */
			if (add)
				req.route.rtm_flags = RTNH_F_ONLINK;
		} else if (!strcmp(argv[0], "metric") && parse_number(argv[1], &metric)) {
			add_attr(&req, RTA_PRIORITY, &metric, sizeof(metric));
		} else {
			return usage();
		}
	}
	return argc ? usage() : send_request(&req, NULL);
}

/* A route to one address, exactly as the kernel would go there anyway. */
static int set_bypass(int argc, char **argv)
{
	int add = argc && !strcmp(argv[0], "add"), len, ret;
	unsigned int own = get_interface();
	struct request req, reply;
	struct address addr;
	struct rtattr *attr;

	if (argc != 2 || (!add && strcmp(argv[0], "del")) || !parse_address(argv[1], &addr, 0))
		return usage();

	if (!add) {
		/* only what was made below */
		init_route(&req, 0, &addr);
		req.route.rtm_protocol = RTPROT_BYPASS;
		return send_request(&req, NULL);
	}

	init_request(&req, RTM_GETROUTE, 0, sizeof(req.route));
	req.route.rtm_family = addr.family;
	req.route.rtm_dst_len = addr.prefix;
	add_attr(&req, RTA_DST, addr.data, addr.size);
	ret = send_request(&req, &reply);
	if (ret)
		return ret;
	if (reply.route.rtm_type != RTN_UNICAST)
		return EINVAL;

	init_route(&req, 1, &addr);
	req.route.rtm_protocol = RTPROT_BYPASS;
	len = reply.hdr.nlmsg_len - NLMSG_LENGTH(sizeof(reply.route));
	for (attr = (struct rtattr *)((char *)&reply + NLMSG_SPACE(sizeof(reply.route))); RTA_OK(attr, len);
	     attr = RTA_NEXT(attr, len)) {
		if (attr->rta_type == RTA_GATEWAY) {
			add_attr(&req, RTA_GATEWAY, RTA_DATA(attr), RTA_PAYLOAD(attr));
			req.route.rtm_scope = RT_SCOPE_UNIVERSE;
		} else if (attr->rta_type == RTA_OIF) {
			if (*(unsigned int *)RTA_DATA(attr) == own)
				return EINVAL;	/* too late */
			add_attr(&req, RTA_OIF, RTA_DATA(attr), RTA_PAYLOAD(attr));
		}
	}
	return send_request(&req, NULL);
}

static int set_neighbour(int argc, char **argv)
{
	unsigned int index = get_interface(), i, byte;
	int add = argc && !strcmp(argv[0], "add"), pos = 0, len;
	unsigned char mac[32];
	struct request req;
	struct address addr;

	if (argc != 3 || (!add && strcmp(argv[0], "del")) || !parse_address(argv[1], &addr, 0))
		return usage();
	for (i = 0; argv[2][pos]; i++) {
		if (i == sizeof(mac) || sscanf(argv[2] + pos, i ? ":%2x%n" : "%2x%n", &byte, &len) != 1)
			return usage();
		mac[i] = byte;
		pos += len;
	}
	init_request(&req, add ? RTM_NEWNEIGH : RTM_DELNEIGH, add ? NLM_F_CREATE | NLM_F_REPLACE : 0, sizeof(req.neigh));
	req.neigh.ndm_family = addr.family;
	req.neigh.ndm_ifindex = index;
	req.neigh.ndm_state = NUD_PERMANENT;
	add_attr(&req, NDA_DST, addr.data, addr.size);
	if (add)
		add_attr(&req, NDA_LLADDR, mac, i);
	return send_request(&req, NULL);
}

/* what is started next gets the capability, too */
static void keep_capability(void)
{
	struct __user_cap_header_struct header = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct data[_LINUX_CAPABILITY_U32S_3];

	if (syscall(SYS_capget, &header, data))
		return;
	data[0].inheritable |= 1u << CAP_NET_ADMIN;
	if (!syscall(SYS_capset, &header, data))
		prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_NET_ADMIN, 0, 0);
}

static int run_resolvectl(char *const *args)
{
	static char *const environment[] = { "PATH=/usr/bin:/bin", NULL };
	int status;
	pid_t pid = fork();

	if (pid == -1)
		return errno;
	if (!pid) {
		int null = open("/dev/null", O_RDWR);

		dup2(null, 0);
		dup2(null, 1);
		dup2(null, 2);
		close(TUN_FD);
		keep_capability();
		execve("/usr/bin/resolvectl", args, environment);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) != pid)
		return errno;
	if (WIFEXITED(status) && !WEXITSTATUS(status))
		return 0;
	return WIFEXITED(status) && WEXITSTATUS(status) == 127 ? ENOENT : EIO;
}

static int is_domain(const char *str)
{
	return *str && *str != '-' &&
	       !str[strspn(str, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.~")];
}

static int set_dns(int argc, char **argv)
{
	char name[IF_NAMESIZE], *args[40];
	unsigned int index = get_interface();
	struct address addr;
	int ret, count = 3;

	if (!if_indextoname(index, name))
		return errno;
	if (argc > 32)
		return usage();
	args[0] = "resolvectl";
	args[2] = name;

	args[1] = "dns";
	for (; argc && strcmp(argv[0], "search"); argc--, argv++) {
		if (!parse_address(argv[0], &addr, 0))
			return usage();
		args[count++] = argv[0];
	}
	if (count == 3)
		args[count++] = "";	/* no longer any */
	args[count] = NULL;
	ret = run_resolvectl(args);
	if (ret)
		return ret;

	args[1] = "domain";
	for (count = 3; argc > 1; argc--, argv++) {
		if (!is_domain(argv[1]))
			return usage();
		args[count++] = argv[1];
	}
	if (count == 3)
		args[count++] = "";
	args[count] = NULL;
	return run_resolvectl(args);
}

int send_files(const int *fds, unsigned int count)
{
	union {
		struct cmsghdr hdr;
		char data[CMSG_SPACE(16 * sizeof(int))];
	} control = { .hdr = { CMSG_LEN(count * sizeof(int)), SOL_SOCKET, SCM_RIGHTS } };
	char byte = 0;
	struct iovec iov = { &byte, 1 };
	struct msghdr msg = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = &control, .msg_controllen = CMSG_SPACE(count * sizeof(int))
	};

	memcpy(CMSG_DATA(&control.hdr), fds, count * sizeof(int));
	return sendmsg(TUN_FD, &msg, MSG_NOSIGNAL) == 1 ? 0 : errno;
}

static int frames(int argc, char **argv)
{
	/* nothing arrives until the driver has said what it wants */
	struct sock_filter nothing = BPF_STMT(BPF_RET | BPF_K, 0);
	struct sock_fprog filter = { 1, &nothing };
	struct sockaddr_ll addr = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL) };
	int fd, type, on = 1, size = 4 << 20;
	socklen_t len = sizeof(type);
	struct ifreq ifr = { 0 };
	uint32_t index;

	if (argc != 1 || !parse_number(argv[0], &index) || !index)
		return usage();
	if (getsockopt(TUN_FD, SOL_SOCKET, SO_TYPE, &type, &len) || type != SOCK_SEQPACKET)
		return EINVAL;
	fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, 0);
	if (fd == -1)
		return errno;
	if (!if_indextoname(index, ifr.ifr_name) || ioctl(fd, SIOCGIFHWADDR, &ifr))
		return errno;
	if (ifr.ifr_hwaddr.sa_family != ARPHRD_ETHER)
		return EOPNOTSUPP;
	addr.sll_ifindex = index;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &size, sizeof(size));
	setsockopt(fd, SOL_SOCKET, SO_SNDBUFFORCE, &size, sizeof(size));
	if (setsockopt(fd, SOL_PACKET, PACKET_VNET_HDR, &on, sizeof(on)) ||
	    setsockopt(fd, SOL_PACKET, PACKET_AUXDATA, &on, sizeof(on)) ||
	    setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &filter, sizeof(filter)) ||
	    bind(fd, (struct sockaddr *)&addr, sizeof(addr)))
		return errno;
	return send_files(&fd, 1);
}

/*
 * A prefix can be told that its drivers get no frames of the adapters: the
 * launcher and the session pass LSW_NET_ALLOW_L2=0 on to wineserver, and the
 * driver host inherits it (see net.allow_l2 in the configuration).
 */
static int layer2_allowed(void)
{
	const char *value = getenv("LSW_NET_ALLOW_L2");

	return !value || strcmp(value, "0");
}

int main(int argc, char **argv)
{
	static const struct {
		const char *name;
		int (*func)(int argc, char **argv);
	} commands[] = {
		{ "create", create },
		{ "set", set },
		{ "addr", set_address },
		{ "route", set_route },
		{ "bypass", set_bypass },
		{ "neigh", set_neighbour },
		{ "dns", set_dns },
		{ "capture", capture },
		{ "frames", frames },
		{ "divert", divert },
	};
	unsigned int i;

	for (i = 0; argc > 1 && i < sizeof(commands) / sizeof(commands[0]); i++)
		if (!strcmp(argv[1], commands[i].name)) {
			if ((!strcmp(argv[1], "frames") || !strcmp(argv[1], "capture") ||
			     !strcmp(argv[1], "divert")) && !layer2_allowed()) {
				fprintf(stderr, "lsw-net: layer 2 is disabled for this prefix\n");
				return EACCES;
			}
			return commands[i].func(argc - 2, argv + 2);
		}
	return usage();
}
