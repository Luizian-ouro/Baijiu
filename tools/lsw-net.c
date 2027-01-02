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
 *	lsw-net dns --reconcile
 *	lsw-net capture VERSION
 *	lsw-net frames INDEX
 *	lsw-net divert INDEX
 *
 * A bypass is for the server at the other end of a VPN, which must stay reachable the way it is now,
 * when a route to everything goes into the VPN.  The name servers are applied through systemd-resolved
 * (resolvectl), openresolv (resolvconf), or a marked block of /etc/resolv.conf, in that order; see
 * the section below.  "bju net status" says which one is in use.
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
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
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
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "lsw-net-dns.h"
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
	fprintf(stderr, "bju-net is started by the network drivers of LSW, with an interface\n");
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

/* ---- the name servers of the adapters -------------------------------- */

/*
 * A name server that a driver sets has to be applied by whatever resolves names on this machine.
 * In this order, the first that works is used:
 *
 *	1. systemd-resolved, through resolvectl (the behavior from before);
 *	2. openresolv, through "resolvconf -a lsw.IF" and "-d lsw.IF";
 *	3. a marked block in /etc/resolv.conf, if this program may really write it;
 *	4. nothing: the servers are recorded as not applied, with the reason.
 *
 * The helpers are short-lived, so which adapter wants which servers, and which mechanism took
 * them, is kept in a record per adapter under /run/lsw/<uid>/net-dns (the runtime directory, or
 * /tmp, when that is not writable).  Removing an adapter recomputes the block of /etc/resolv.conf
 * from the records that are left: the last one restores the file by taking the block out, and
 * entries of others are never touched or reordered.  The records do not outlive a reboot and the
 * block does, so every change reconciles it as well; a block that no record owns is one of an
 * earlier run and is removed instead of being left in front of the name servers just applied.
 *
 * Before the block is written the first time, the file without it is copied to
 * "resolv.conf.orig" in the state directory.  That copy is for an administrator who wants to look
 * at what was there; nothing reads it back, and it is removed when the last block goes.  Restoring
 * is done by removing the block from the file, so entries that others added while it was in place
 * stay where they are.
 *
 * Interface names and addresses come from drivers.  Both are validated, and the addresses are
 * rewritten in their canonical form, before any of them is used in an argument or a file name.
 * The variables that name the tools and the files are read with secure_getenv(), so they are
 * ignored when this program runs with file capabilities: a setcap binary cannot be pointed at
 * another program.
 */

#define DNS_MAX		32
#define DNS_SERVER	64
#define DNS_DOMAIN	256
#define DNS_TEXT	(DNS_MAX * (DNS_SERVER + 1))
#define DNS_REASON	512

struct dns_config {
	char servers[DNS_MAX][DNS_SERVER];
	char search[DNS_MAX][DNS_DOMAIN];
	int nservers, nsearch;
};

struct dns_record {
	char mechanism[32];
	int applied;
	char servers[DNS_TEXT];
	char search[DNS_TEXT];
	char reason[DNS_REASON];
};

enum dns_mechanism {
	DNS_NONE,
	DNS_RESOLVECTL,
	DNS_RESOLVCONF,
	DNS_RESOLVFILE,
};

struct buffer {
	char *data;
	size_t len, cap;
};

static int buffer_append(struct buffer *buf, const char *text)
{
	size_t need, cap;
	char *data;

	if (!text)
		return 1;
	need = buf->len + strlen(text) + 1;
	if (need > buf->cap) {
		cap = buf->cap ? buf->cap : 256;
		while (cap < need)
			cap *= 2;
		data = realloc(buf->data, cap);
		if (!data)
			return 0;
		buf->data = data;
		buf->cap = cap;
	}
	strcpy(buf->data + buf->len, text);
	buf->len += strlen(text);
	return 1;
}

static void reason_add(char *reason, size_t size, const char *text)
{
	size_t len = strlen(reason);

	if (len && len + 2 < size) {
		reason[len++] = ';';
		reason[len++] = ' ';
		reason[len] = 0;
	}
	if (len < size - 1 && text && *text)
		snprintf(reason + len, size - len, "%.*s", (int)(size - len - 1), text);
}

/* An absolute override is taken as it is even when it is missing, so that a test can say that
 * there is no tool.  Otherwise the usual places are tried. */
static int tool_path(const char *variable, const char *const *candidates, char *out, size_t size)
{
	const char *override = secure_getenv(variable);

	if (override) {
		if (override[0] != '/' || strlen(override) >= size)
			return 0;
		snprintf(out, size, "%s", override);
		return !access(out, X_OK);
	}
	for (; *candidates; candidates++) {
		if (!access(*candidates, X_OK)) {
			snprintf(out, size, "%s", *candidates);
			return 1;
		}
	}
	return 0;
}

static int resolvectl_path(char *out, size_t size)
{
	static const char *const candidates[] = { "/usr/bin/resolvectl", "/bin/resolvectl", NULL };

	return tool_path("LSW_NET_RESOLVECTL", candidates, out, size);
}

static int resolvconf_path(char *out, size_t size)
{
	static const char *const candidates[] = {
		"/usr/sbin/resolvconf", "/sbin/resolvconf", "/usr/bin/resolvconf", NULL
	};

	return tool_path("LSW_NET_RESOLVCONF", candidates, out, size);
}

static void resolv_conf_path(char *out, size_t size)
{
	const char *override = secure_getenv("LSW_NET_RESOLV_CONF");

	if (override && override[0] == '/' && strlen(override) < size)
		snprintf(out, size, "%s", override);
	else
		snprintf(out, size, "/etc/resolv.conf");
}

/* mkdir -p; the last directory gets mode, the others 0755 */
static int make_directories(const char *path, mode_t mode)
{
	char copy[PATH_MAX], *slash;

	if (strlen(path) >= sizeof(copy))
		return ENAMETOOLONG;
	strcpy(copy, path);
	for (slash = copy + 1; *slash; slash++)
		if (*slash == '/') {
			*slash = 0;
			if (mkdir(copy, 0755) && errno != EEXIST)
				return errno;
			*slash = '/';
		}
	if (mkdir(copy, mode) && errno != EEXIST)
		return errno;
	return 0;
}

static int state_dir(char *out, size_t size)
{
	const char *override = secure_getenv("LSW_NET_STATE_DIR"), *runtime;
	char path[PATH_MAX];
	struct stat st;

	if (override) {
		if (override[0] != '/' || strlen(override) >= size)
			return 0;
		snprintf(out, size, "%s", override);
		return !make_directories(out, 0700);
	}
	snprintf(path, sizeof(path), "/run/lsw/%u/net-dns", (unsigned)getuid());
	if (!make_directories(path, 0700)) {
		snprintf(out, size, "%s", path);
		return 1;
	}
	runtime = secure_getenv("XDG_RUNTIME_DIR");
	if (runtime && runtime[0] == '/') {
		snprintf(path, sizeof(path), "%s/lsw/net-dns", runtime);
		if (!make_directories(path, 0700)) {
			snprintf(out, size, "%s", path);
			return 1;
		}
	}
	snprintf(path, sizeof(path), "/tmp/lsw-net-dns-%u", (unsigned)getuid());
	if (!make_directories(path, 0700) && !lstat(path, &st) && S_ISDIR(st.st_mode) &&
	    st.st_uid == getuid()) {
		snprintf(out, size, "%s", path);
		return 1;
	}
	return 0;
}

static void record_path(const char *state, const char *iface, char *out, size_t size)
{
	snprintf(out, size, "%s/if-%s", state, iface);
}

static void join_list(const char *const list[], int count, char *out, size_t size)
{
	struct buffer buf = { 0 };
	int i;

	for (i = 0; i < count; i++) {
		if (i)
			buffer_append(&buf, " ");
		buffer_append(&buf, list[i]);
	}
	snprintf(out, size, "%.*s", size ? (int)(size - 1) : 0, buf.data ? buf.data : "");
	free(buf.data);
}

static void join_servers(const struct dns_config *cfg, char *out, size_t size)
{
	const char *list[DNS_MAX];
	int i;

	for (i = 0; i < cfg->nservers; i++)
		list[i] = cfg->servers[i];
	join_list(list, cfg->nservers, out, size);
}

static void join_search(const struct dns_config *cfg, char *out, size_t size)
{
	const char *list[DNS_MAX];
	int i;

	for (i = 0; i < cfg->nsearch; i++)
		list[i] = cfg->search[i];
	join_list(list, cfg->nsearch, out, size);
}

/* A record is replaced atomically, so that another helper never reads half of one. */
static int record_write(const char *state, const char *iface, const char *mechanism, int applied,
                        const struct dns_config *cfg, const char *reason)
{
	char path[PATH_MAX], *temp, servers[DNS_TEXT], search[DNS_TEXT];
	int fd, ret = 0;

	if (!state[0])
		return 0;
	join_servers(cfg, servers, sizeof(servers));
	join_search(cfg, search, sizeof(search));
	record_path(state, iface, path, sizeof(path));
	if (asprintf(&temp, "%s.%d", path, (int)getpid()) < 0)
		return ENOMEM;
	if ((fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) == -1) {
		ret = errno;
		goto out;
	}
	if (dprintf(fd, "mechanism=%s\napplied=%d\nservers=%s\nsearch=%s\nreason=%s\n",
	            mechanism, applied, servers, search, reason) < 0)
		ret = errno;
	if (close(fd) && !ret)
		ret = errno;
	if (!ret && rename(temp, path))
		ret = errno;
out:
	if (ret)
		unlink(temp);
	free(temp);
	return ret;
}

static int record_read(const char *state, const char *iface, struct dns_record *record)
{
	char path[PATH_MAX], line[4096];
	FILE *file;

	memset(record, 0, sizeof(*record));
	if (!state[0])
		return 0;
	record_path(state, iface, path, sizeof(path));
	if (!(file = fopen(path, "re")))
		return 0;
	while (fgets(line, sizeof(line), file)) {
		line[strcspn(line, "\n")] = 0;
		if (!strncmp(line, "mechanism=", 10))
			snprintf(record->mechanism, sizeof(record->mechanism), "%.*s",
			         (int)sizeof(record->mechanism) - 1, line + 10);
		else if (!strncmp(line, "applied=", 8))
			record->applied = atoi(line + 8);
		else if (!strncmp(line, "servers=", 8))
			snprintf(record->servers, sizeof(record->servers), "%.*s",
			         (int)sizeof(record->servers) - 1, line + 8);
		else if (!strncmp(line, "search=", 7))
			snprintf(record->search, sizeof(record->search), "%.*s",
			         (int)sizeof(record->search) - 1, line + 7);
		else if (!strncmp(line, "reason=", 7))
			snprintf(record->reason, sizeof(record->reason), "%.*s",
			         (int)sizeof(record->reason) - 1, line + 7);
	}
	fclose(file);
	return record->mechanism[0] != 0;
}

static void record_delete(const char *state, const char *iface)
{
	char path[PATH_MAX];

	if (!state[0])
		return;
	record_path(state, iface, path, sizeof(path));
	unlink(path);
}

static const char *mechanism_name(int mechanism)
{
	switch (mechanism) {
	case DNS_RESOLVECTL: return "resolvectl";
	case DNS_RESOLVCONF: return "resolvconf";
	case DNS_RESOLVFILE: return "resolv.conf";
	default: return "none";
	}
}

static int mechanism_id(const char *name)
{
	if (!strcmp(name, "resolvectl"))
		return DNS_RESOLVECTL;
	if (!strcmp(name, "resolvconf"))
		return DNS_RESOLVCONF;
	if (!strcmp(name, "resolv.conf"))
		return DNS_RESOLVFILE;
	return DNS_NONE;
}

static char *tool_env[3];
static char tool_env_log[PATH_MAX + 32];
static int tool_status, tool_timed_out, tool_timeout_used;
static long long tool_deadline_ms;
static int tool_deadline_active;

/* A resolver that hangs must not hold the driver: one deadline covers the whole change, so the
 * helpers (resolvectl dns and domain, then openresolv) share it instead of each getting half a
 * minute of their own.  Nothing here waits for a person, and resolvectl talks to a daemon over
 * D-Bus, so half a minute is far beyond a slow helper and still bounded. */
#define TOOL_TIMEOUT 30

/* The bound for a test that cannot wait half a minute.  It is read with secure_getenv(), like
 * the paths of the tools, so a helper with file capabilities does not take it from a program
 * of the Windows side. */
static int tool_timeout(void)
{
	const char *value = secure_getenv("LSW_NET_TOOL_TIMEOUT");
	char *end;
	long seconds;

	if (!value || !*value || strlen(value) >= 8)
		return TOOL_TIMEOUT;
	errno = 0;
	seconds = strtol(value, &end, 10);
	if (errno || *end || seconds < 1 || seconds > 3600)
		return TOOL_TIMEOUT;
	return (int)seconds;
}

static long long monotonic_ms(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* The one deadline of this dns change. */
static void tool_deadline_begin(void)
{
	int timeout = tool_timeout();

	tool_timeout_used = timeout;
	tool_deadline_ms = monotonic_ms() + (long long)timeout * 1000;
	tool_deadline_active = 1;
}

static int tool_remaining_ms(void)
{
	long long remaining = tool_deadline_ms - monotonic_ms();

	if (remaining <= 0)
		return 0;
	if (remaining > INT_MAX)
		return INT_MAX;
	return (int)remaining;
}

static char *const *tool_environment(void)
{
	const char *log = secure_getenv("LSW_NET_TEST_LOG");

	tool_env[0] = "PATH=/usr/bin:/bin";
	if (log && *log && strlen(log) < PATH_MAX) {
		snprintf(tool_env_log, sizeof(tool_env_log), "LSW_NET_TEST_LOG=%s", log);
		tool_env[1] = tool_env_log;
	} else {
		tool_env[1] = NULL;
	}
	tool_env[2] = NULL;
	return tool_env;
}

/* A helper is given its input on stdin, and may exit before it has read any of it.  SIGPIPE is
 * ignored only while the parent writes: the disposition of the child was decided at the fork,
 * so it stays the default there, and a program that the helper starts does not inherit ours. */
static void write_input(int fd, const char *input)
{
	struct sigaction ignore = { .sa_handler = SIG_IGN }, old;
	size_t len = strlen(input), done = 0;
	ssize_t written;
	int changed = !sigaction(SIGPIPE, &ignore, &old);

	while (done < len && (written = write(fd, input + done, len - done)) > 0)
		done += written;
	if (changed)
		sigaction(SIGPIPE, &old, NULL);
}

/* Waits for the helper for at most @milliseconds.  Returns 1 when it exited, 0 when it was
 * killed, and -1 when the wait itself failed. */
static int wait_tool(pid_t pid, int *status, int milliseconds)
{
	long long deadline = monotonic_ms() + milliseconds;
	struct timespec tick;

	for (;;) {
		pid_t done = waitpid(pid, status, WNOHANG);
		long long left;

		if (done == pid)
			return 1;
		if (done == -1 && errno != EINTR)
			return -1;
		left = deadline - monotonic_ms();
		if (left <= 0)
			break;
		if (left > 50)
			left = 50;
		tick.tv_sec = 0;
		tick.tv_nsec = (long)(left * 1000 * 1000);
		nanosleep(&tick, NULL);	/* interrupted: look again */
	}
	kill(-pid, SIGKILL);
	kill(pid, SIGKILL);
	while (waitpid(pid, status, 0) == -1 && errno == EINTR);
	return 0;
}

static int run_tool(const char *path, char *const *args, const char *input)
{
	char *const *environment = tool_environment();
	int pipes[2] = { -1, -1 }, status, waited;
	pid_t pid;

	tool_timed_out = 0;
	if (!tool_deadline_active)
		tool_deadline_begin();
	if (tool_remaining_ms() <= 0) {
		tool_status = -1;
		tool_timed_out = 1;
		return ETIMEDOUT;
	}
	if (input && pipe2(pipes, O_CLOEXEC))
		return errno;
	pid = fork();
	if (pid == -1) {
		if (input) {
			close(pipes[0]);
			close(pipes[1]);
		}
		return errno;
	}
	if (!pid) {
		int null;

		setpgid(0, 0);
		if (input) {
			dup2(pipes[0], 0);
			close(pipes[0]);
			close(pipes[1]);
		} else if ((null = open("/dev/null", O_RDONLY | O_CLOEXEC)) != -1) {
			dup2(null, 0);
			if (null > 2)
				close(null);
		}
		if ((null = open("/dev/null", O_WRONLY | O_CLOEXEC)) != -1) {
			dup2(null, 1);
			dup2(null, 2);
			if (null > 2)
				close(null);
		}
		close(TUN_FD);
		keep_capability();
		execve(path, args, environment);
		_exit(127);
	}
	setpgid(pid, pid);
	if (input) {
		close(pipes[0]);
		write_input(pipes[1], input);
		close(pipes[1]);
	}
	waited = wait_tool(pid, &status, tool_remaining_ms());
	if (waited < 0) {
		tool_status = -1;
		return errno;
	}
	if (!waited) {
		tool_status = -1;
		tool_timed_out = 1;
		return ETIMEDOUT;
	}
	if (WIFEXITED(status)) {
		tool_status = WEXITSTATUS(status);
		if (!tool_status)
			return 0;
		return tool_status == 127 ? ENOENT : EIO;
	}
	tool_status = -1;
	return EIO;
}

static void tool_note(char *note, size_t size, const char *what, int ret)
{
	if (ret == ETIMEDOUT && tool_timed_out)
		snprintf(note, size, "%s did not finish within %d s", what, tool_timeout_used);
	else if (ret == ENOENT)
		snprintf(note, size, "%s could not be started", what);
	else if (tool_status >= 0)
		snprintf(note, size, "%s exited with status %d", what, tool_status);
	else
		snprintf(note, size, "%s failed", what);
}

static int is_domain(const char *str)
{
	return *str && *str != '-' &&
	       !str[strspn(str, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.~")];
}

static int server_known(const struct dns_config *cfg, const char *server)
{
	int i;

	for (i = 0; i < cfg->nservers; i++)
		if (!strcmp(cfg->servers[i], server))
			return 1;
	return 0;
}

static int search_known(const struct dns_config *cfg, const char *domain)
{
	int i;

	for (i = 0; i < cfg->nsearch; i++)
		if (!strcmp(cfg->search[i], domain))
			return 1;
	return 0;
}

static int parse_dns_arguments(int argc, char **argv, struct dns_config *cfg)
{
	int after_search = 0, i;

	memset(cfg, 0, sizeof(*cfg));
	if (argc > 2 * DNS_MAX)
		return 0;
	for (i = 0; i < argc; i++) {
		struct address addr;

		if (!after_search && !strcmp(argv[i], "search")) {
			after_search = 1;
			continue;
		}
		if (!after_search) {
			char text[INET6_ADDRSTRLEN];

			if (cfg->nservers == DNS_MAX || !parse_address(argv[i], &addr, 0) ||
			    !inet_ntop(addr.family, addr.data, text, sizeof(text)))
				return 0;
			if (!server_known(cfg, text))
				snprintf(cfg->servers[cfg->nservers++], DNS_SERVER, "%s", text);
		} else {
			if (cfg->nsearch == DNS_MAX || !is_domain(argv[i]) ||
			    strlen(argv[i]) >= DNS_DOMAIN)
				return 0;
			if (!search_known(cfg, argv[i]))
				snprintf(cfg->search[cfg->nsearch++], DNS_DOMAIN, "%s", argv[i]);
		}
	}
	return 1;
}

static int valid_interface_name(const char *name)
{
	size_t i, len = strlen(name);

	if (!len || len >= IF_NAMESIZE || strncmp(name, PREFIX, strlen(PREFIX)) ||
	    strstr(name, ".."))
		return 0;
	for (i = 0; i < len; i++)
		if (!isalnum((unsigned char)name[i]) && name[i] != '_' && name[i] != '-' &&
		    name[i] != '.')
			return 0;
	return 1;
}

static int dns_interface_name(char *out, size_t size)
{
	const char *override = secure_getenv("LSW_NET_IFACE");
	unsigned int index;

	if (override) {
		if (!valid_interface_name(override) || strlen(override) >= size)
			return EINVAL;
		snprintf(out, size, "%s", override);
		return 0;
	}
	index = get_interface();
	if (!if_indextoname(index, out) || !valid_interface_name(out))
		return EINVAL;
	return 0;
}

static int resolvectl_apply(const char *path, const char *iface, const struct dns_config *cfg,
                            int remove, char *note, size_t nnote)
{
	char *args[3 + DNS_MAX + 1];
	int i, n, ret;

	note[0] = 0;
	n = 0;
	args[n++] = "resolvectl";
	args[n++] = "dns";
	args[n++] = (char *)iface;
	if (!remove)
		for (i = 0; i < cfg->nservers; i++)
			args[n++] = (char *)cfg->servers[i];
	if (n == 3)
		args[n++] = "";	/* no longer any */
	args[n] = NULL;
	ret = run_tool(path, args, NULL);
	if (ret) {
		tool_note(note, nnote, "resolvectl", ret);
		return ret;
	}

	n = 0;
	args[n++] = "resolvectl";
	args[n++] = "domain";
	args[n++] = (char *)iface;
	if (!remove)
		for (i = 0; i < cfg->nsearch; i++)
			args[n++] = (char *)cfg->search[i];
	if (n == 3)
		args[n++] = "";
	args[n] = NULL;
	ret = run_tool(path, args, NULL);
	if (ret && tool_status >= 0)
		snprintf(note, nnote, "the name servers are applied, but the search list is not "
		         "(exit status %d)", tool_status);
	else if (ret == ETIMEDOUT && tool_timed_out)
		snprintf(note, nnote, "the name servers are applied, but the search list is not "
		         "(resolvectl did not finish within %d s)", tool_timeout_used);
	else if (ret)
		snprintf(note, nnote, "the name servers are applied, but the search list is not");
	return 0;
}

static int resolvconf_apply(const char *path, const char *iface, const struct dns_config *cfg,
                            int remove, char *note, size_t nnote)
{
	char key[IF_NAMESIZE + 8], *args[4];
	struct buffer input = { 0 };
	int i, ret, any;

	note[0] = 0;
	snprintf(key, sizeof(key), "lsw.%s", iface);
	args[0] = "resolvconf";
	args[2] = key;
	args[3] = NULL;
	if (remove) {
		args[1] = "-d";
		ret = run_tool(path, args, NULL);
	} else {
		args[1] = "-a";
		for (i = 0; i < cfg->nservers; i++)
			if (!buffer_append(&input, "nameserver ") ||
			    !buffer_append(&input, cfg->servers[i]) ||
			    !buffer_append(&input, "\n"))
				goto nomem;
		any = 0;
		for (i = 0; i < cfg->nsearch; i++) {
			/* "~." is a routing domain of systemd, not a search domain */
			if (cfg->search[i][0] == '~')
				continue;
			if (!any && !buffer_append(&input, "search "))
				goto nomem;
			else if (any && !buffer_append(&input, " "))
				goto nomem;
			if (!buffer_append(&input, cfg->search[i]))
				goto nomem;
			any = 1;
		}
		if (any && !buffer_append(&input, "\n"))
			goto nomem;
		ret = run_tool(path, args, input.data ? input.data : "");
	}
	free(input.data);
	if (ret)
		tool_note(note, nnote, "resolvconf", ret);
	return ret;

nomem:
	free(input.data);
	return ENOMEM;
}

static int read_file(const char *path, char **data, size_t *size)
{
	struct stat st;
	size_t done = 0;
	ssize_t got = 0;
	int fd, ret = 0;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
		return errno;
	if (fstat(fd, &st)) {
		ret = errno;
		goto out;
	}
	if (!S_ISREG(st.st_mode)) {
		ret = EINVAL;
		goto out;
	}
	if (st.st_size > (1 << 22)) {
		ret = EFBIG;
		goto out;
	}
	if (!(*data = malloc((size_t)st.st_size + 1))) {
		ret = ENOMEM;
		goto out;
	}
	while (done < (size_t)st.st_size &&
	       (got = read(fd, *data + done, (size_t)st.st_size - done)) > 0)
		done += (size_t)got;
	if (got < 0) {
		ret = errno;
		free(*data);
		*data = NULL;
		goto out;
	}
	(*data)[done] = 0;
	*size = done;
out:
	close(fd);
	return ret;
}

/* Everything from the begin marker of the block to its end marker is ours; a line is one of
 * them only when it is exactly one (see lsw-net-dns.h), so a file of another program that has a
 * line starting with ours keeps everything it has.  A block without its end is left alone:
 * refusing to write is better than deleting somebody's entries. */
static char *strip_block(const char *text, size_t size, size_t *out_size)
{
	size_t i = 0, used = 0;
	char *out = malloc(size + 1);
	int inside = 0;

	if (!out) {
		errno = ENOMEM;
		return NULL;
	}
	while (i < size) {
		size_t start = i, end, line;

		while (i < size && text[i] != '\n')
			i++;
		line = i - start;
		end = i;
		if (i < size)
			end = ++i;
		if (!inside && dns_mark(text + start, line) == DNS_BLOCK_BEGIN) {
			inside = 1;
		} else if (inside && dns_mark(text + start, line) == DNS_BLOCK_END) {
			inside = 0;
		} else if (!inside) {
			memcpy(out + used, text + start, end - start);
			used += end - start;
		}
	}
	if (inside) {
		free(out);
		errno = EINVAL;
		return NULL;
	}
	out[used] = 0;
	*out_size = used;
	return out;
}

/* Whether the file has a line of the marked block.  It is only ever changed through
 * direct_recompute(), which proves that the block is one of ours; this is for the decisions
 * that come before that, where a file with nothing of ours must not count as an error. */
static int block_present(const char *path)
{
	char *text = NULL;
	size_t size = 0, i = 0;
	int found = 0;

	if (read_file(path, &text, &size))
		return 0;
	while (i < size && !found) {
		size_t start = i;

		while (i < size && text[i] != '\n')
			i++;
		if (dns_mark(text + start, i - start) == DNS_BLOCK_BEGIN)
			found = 1;
		if (i < size)
			i++;
	}
	free(text);
	return found;
}

static void directory_of(const char *path, char *out, size_t size)
{
	char copy[PATH_MAX], *slash;

	snprintf(copy, sizeof(copy), "%s", path);
	if ((slash = strrchr(copy, '/'))) {
		*slash = 0;
		snprintf(out, size, "%s", *copy ? copy : "/");
	} else {
		snprintf(out, size, ".");
	}
}

static int state_lock(const char *state, int *fd)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/lock", state);
	if ((*fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600)) == -1)
		return errno;
	if (flock(*fd, LOCK_EX)) {
		int ret = errno;

		close(*fd);
		*fd = -1;
		return ret;
	}
	return 0;
}

static int write_atomic(const char *path, const struct stat *st, const char *data, size_t size,
                        char *note, size_t nnote)
{
	char dir[PATH_MAX], base[NAME_MAX + 1], *temp, *slash, copy[PATH_MAX];
	size_t done = 0;
	ssize_t written;
	int fd, ret = 0;

	snprintf(copy, sizeof(copy), "%.*s", (int)sizeof(copy) - 1, path);
	if ((slash = strrchr(copy, '/'))) {
		*slash = 0;
		snprintf(dir, sizeof(dir), "%.*s", (int)sizeof(dir) - 1, *copy ? copy : "/");
		snprintf(base, sizeof(base), "%.*s", (int)sizeof(base) - 1, slash + 1);
	} else {
		snprintf(dir, sizeof(dir), ".");
		snprintf(base, sizeof(base), "%.*s", (int)sizeof(base) - 1, copy);
	}
	if (asprintf(&temp, "%s/.%s.lsw.XXXXXX", dir, base) < 0)
		return ENOMEM;
	if ((fd = mkstemp(temp)) == -1) {
		ret = errno;
		snprintf(note, nnote, "cannot write in %.200s: %.200s", dir, strerror(ret));
		free(temp);
		return ret;
	}
	if (fchmod(fd, st->st_mode & 07777) ||
	    (geteuid() == 0 && fchown(fd, st->st_uid, st->st_gid))) {
		ret = errno;
		snprintf(note, nnote, "cannot set the permissions of %.200s: %.200s", temp,
		         strerror(ret));
		goto out;
	}
	while (done < size && (written = write(fd, data + done, size - done)) > 0)
		done += (size_t)written;
	if (done < size) {
		ret = errno ? errno : EIO;
		snprintf(note, nnote, "cannot write %.200s: %.200s", temp, strerror(ret));
		goto out;
	}
	if (fsync(fd) || close(fd)) {
		fd = -1;
		ret = errno;
		snprintf(note, nnote, "cannot write %.200s: %.200s", temp, strerror(ret));
		goto out;
	}
	fd = -1;
	if (rename(temp, path)) {
		ret = errno;
		snprintf(note, nnote, "cannot replace %.200s: %.200s", path, strerror(ret));
		goto out;
	}
	free(temp);
	return 0;
out:
	if (fd != -1)
		close(fd);
	unlink(temp);
	free(temp);
	return ret;
}

static void backup_write(const char *state, const char *data, size_t size)
{
	char path[PATH_MAX], *temp;
	size_t done = 0;
	ssize_t written;
	int fd;

	snprintf(path, sizeof(path), "%s/resolv.conf.orig", state);
	if (!access(path, F_OK))
		return;	/* the first one is the original */
	if (asprintf(&temp, "%s.%d", path, (int)getpid()) < 0)
		return;
	if ((fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) == -1) {
		free(temp);
		return;
	}
	while (done < size && (written = write(fd, data + done, size - done)) > 0)
		done += (size_t)written;
	if (close(fd) || done < size)
		unlink(temp);
	else
		rename(temp, path);
	free(temp);
}

static void backup_remove(const char *state)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/resolv.conf.orig", state);
	unlink(path);
}

struct direct_entry {
	char name[IF_NAMESIZE];
	char servers[DNS_TEXT];
	char search[DNS_TEXT];
};

static int direct_compare(const void *a, const void *b)
{
	return strcmp(((const struct direct_entry *)a)->name,
	              ((const struct direct_entry *)b)->name);
}

/* The adapters whose servers are in the block, in a stable order. */
static int direct_collect(const char *state, struct direct_entry *entries, int max)
{
	DIR *dir;
	struct dirent *entry;
	int count = 0;

	if (!(dir = opendir(state)))
		return 0;
	while (count < max && (entry = readdir(dir))) {
		struct dns_record record;
		const char *iface;

		if (strncmp(entry->d_name, "if-", 3) ||
		    !valid_interface_name(iface = entry->d_name + 3))
			continue;
		if (!record_read(state, iface, &record) ||
		    strcmp(record.mechanism, mechanism_name(DNS_RESOLVFILE)) || !record.applied)
			continue;
		snprintf(entries[count].name, sizeof(entries[count].name), "%s", iface);
		snprintf(entries[count].servers, sizeof(entries[count].servers), "%s", record.servers);
		snprintf(entries[count].search, sizeof(entries[count].search), "%s", record.search);
		count++;
	}
	closedir(dir);
	qsort(entries, count, sizeof(*entries), direct_compare);
	return count;
}

static int direct_block(struct direct_entry *entries, int count, struct buffer *out)
{
	char servers[DNS_MAX][DNS_SERVER], search[DNS_MAX][DNS_DOMAIN];
	char text[DNS_TEXT], *token, *save;
	int nservers = 0, nsearch = 0, i, j;

	for (i = 0; i < count; i++) {
		snprintf(text, sizeof(text), "%s", entries[i].servers);
		for (token = strtok_r(text, " ", &save); token; token = strtok_r(NULL, " ", &save)) {
			for (j = 0; j < nservers && strcmp(servers[j], token); j++);
			if (j == nservers && nservers < DNS_MAX)
				snprintf(servers[nservers++], DNS_SERVER, "%s", token);
		}
	}
	for (i = 0; i < count; i++) {
		snprintf(text, sizeof(text), "%s", entries[i].search);
		for (token = strtok_r(text, " ", &save); token; token = strtok_r(NULL, " ", &save)) {
			if (token[0] == '~')	/* a routing domain of systemd */
				continue;
			for (j = 0; j < nsearch && strcmp(search[j], token); j++);
			if (j == nsearch && nsearch < DNS_MAX)
				snprintf(search[nsearch++], DNS_DOMAIN, "%s", token);
		}
	}
	if (!nservers && !nsearch)
		return 1;
	if (!buffer_append(out, DNS_MARK_BEGIN "\n"))
		return 0;
	for (i = 0; i < nservers; i++)
		if (!buffer_append(out, "nameserver ") || !buffer_append(out, servers[i]) ||
		    !buffer_append(out, "\n"))
			return 0;
	if (nsearch) {
		if (!buffer_append(out, "search"))
			return 0;
		for (i = 0; i < nsearch; i++)
			if (!buffer_append(out, " ") || !buffer_append(out, search[i]))
				return 0;
		if (!buffer_append(out, "\n"))
			return 0;
	}
	return buffer_append(out, DNS_MARK_END "\n");
}

/* Rewrites the block from the records; with none left, the rest of the file is the original. */
static int direct_recompute(const char *state, const char *conf, char *note, size_t nnote)
{
	struct direct_entry entries[64];
	struct buffer content = { 0 }, block = { 0 };
	char dir[PATH_MAX], *current = NULL, *base = NULL;
	size_t current_size = 0, base_size = 0;
	struct stat st;
	int count, lock = -1, ret = 0;

	note[0] = 0;
	if (!state[0]) {
		snprintf(note, nnote, "%.200s: there is no state directory to remember a block", conf);
		return ENOTSUP;
	}
	if ((ret = state_lock(state, &lock))) {
		snprintf(note, nnote, "cannot lock %.200s: %.200s", state, strerror(ret));
		return ret;
	}
	if (lstat(conf, &st)) {
		ret = errno;
		snprintf(note, nnote, "%.200s: %.200s", conf, strerror(ret));
		goto out;
	}
	if (S_ISLNK(st.st_mode)) {
		snprintf(note, nnote, "%.200s is a symbolic link, which another resolver owns", conf);
		ret = ENOTSUP;
		goto out;
	}
	if (!S_ISREG(st.st_mode)) {
		snprintf(note, nnote, "%.200s is not a regular file", conf);
		ret = ENOTSUP;
		goto out;
	}
	if ((ret = read_file(conf, &current, &current_size))) {
		snprintf(note, nnote, "%.200s: %.200s", conf, strerror(ret));
		goto out;
	}
	if (!(base = strip_block(current, current_size, &base_size))) {
		ret = errno ? errno : ENOMEM;
		if (ret == EINVAL)
			snprintf(note, nnote, "%.200s has a lsw block without its end, so it is "
			         "left alone", conf);
		else
			snprintf(note, nnote, "%.200s: %.200s", conf, strerror(ret));
		goto out;
	}
	count = direct_collect(state, entries, 64);
	if (count && !direct_block(entries, count, &block)) {
		ret = ENOMEM;
		goto out;
	}
	if (!buffer_append(&content, count ? block.data : "") || !buffer_append(&content, base)) {
		ret = ENOMEM;
		goto out;
	}
	if (content.len == current_size && !memcmp(content.data, current, current_size)) {
		ret = 0;	/* nothing to write, so no permission is needed either */
		goto out;
	}
	if (access(conf, W_OK)) {
		snprintf(note, nnote, "%.200s is not writable", conf);
		ret = EACCES;
		goto out;
	}
	directory_of(conf, dir, sizeof(dir));
	if (access(dir, W_OK)) {
		snprintf(note, nnote, "%.200s is not writable", dir);
		ret = EACCES;
		goto out;
	}
	if ((ret = write_atomic(conf, &st, content.data, content.len, note, nnote)))
		goto out;
	if (count)
		backup_write(state, base, base_size);
	else
		backup_remove(state);
out:
	if (lock != -1)
		close(lock);
	free(content.data);
	free(block.data);
	free(base);
	free(current);
	return ret;
}

/* The block outlives the records: they are under /run or /tmp and go away with a reboot, the
 * block is in a file that does not.  So a change that does not use the block has to take it
 * back as well, or a block of an earlier run stays in front of the name servers of the
 * mechanism that was just used.  Returns 0 when there is no block to reconcile, which also
 * keeps a file of another resolver (a symbolic link, or one that cannot be read) from making
 * a change fail when nothing of ours is in it. */
static int reconcile_block(const char *state, const char *conf, char *note, size_t nnote)
{
	if (!state[0] || !block_present(conf))
		return 0;
	return direct_recompute(state, conf, note, nnote);
}

/* Whether any adapter has a record in @state.  A valid record is a live owner: the boot
 * cleanup leaves the block alone and lets the next change of the resolver reconcile it. */
static int records_present(const char *state)
{
	DIR *dir;
	struct dirent *entry;
	int found = 0;

	if (!state[0] || !(dir = opendir(state)))
		return 0;
	while (!found && (entry = readdir(dir))) {
		struct dns_record record;
		const char *iface;

		if (strncmp(entry->d_name, "if-", 3) ||
		    !valid_interface_name(iface = entry->d_name + 3))
			continue;
		if (record_read(state, iface, &record))
			found = 1;
	}
	closedir(dir);
	return found;
}

/* A state directory of another uid is as live as our own.  The boot cleanup runs as root,
 * while the adapters are recorded under the uid of the user that started the driver. */
static int other_records_under(const char *base, const char *subdir)
{
	DIR *dir;
	struct dirent *entry;
	int found = 0;

	if (!(dir = opendir(base)))
		return 0;
	while (!found && (entry = readdir(dir))) {
		char path[PATH_MAX];

		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		snprintf(path, sizeof(path), "%s/%s/%s", base, entry->d_name, subdir);
		found = records_present(path);
	}
	closedir(dir);
	return found;
}

static int tmp_records_present(void)
{
	DIR *dir;
	struct dirent *entry;
	int found = 0;

	if (!(dir = opendir("/tmp")))
		return 0;
	while (!found && (entry = readdir(dir))) {
		char path[PATH_MAX], *end;
		struct stat st;
		unsigned long uid;

		if (strncmp(entry->d_name, "lsw-net-dns-", 12))
			continue;
		errno = 0;
		uid = strtoul(entry->d_name + 12, &end, 10);
		if (errno || *end || !*end)
			continue;
		snprintf(path, sizeof(path), "/tmp/%s", entry->d_name);
		if (lstat(path, &st) || !S_ISDIR(st.st_mode) || st.st_uid != (uid_t)uid)
			continue;
		found = records_present(path);
	}
	closedir(dir);
	return found;
}

/* Live records anywhere that this program keeps them.  An explicit state directory is the
 * whole world for a test, as it is for the helper that wrote the block. */
static int any_records(const char *own)
{
	const char *override = secure_getenv("LSW_NET_STATE_DIR");

	if (override)
		return records_present(own);
	if (records_present(own))
		return 1;
	if (other_records_under("/run/lsw", "net-dns"))
		return 1;
	if (other_records_under("/run/user", "lsw/net-dns"))
		return 1;
	return tmp_records_present();
}

/* Boot-time cleanup of a block whose records are gone with /run: it runs from a systemd unit
 * before any adapter exists.  It removes only exact, complete marker blocks from a regular file
 * (the security checks of direct_recompute); a file with live records is left alone, and so is
 * one with nothing of ours in it. */
static int dns_reconcile(void)
{
	char state[PATH_MAX], conf[PATH_MAX], note[DNS_REASON];
	int ret;

	resolv_conf_path(conf, sizeof(conf));
	if (!block_present(conf))
		return 0;
	if (!state_dir(state, sizeof(state)))
		state[0] = 0;
	if (state[0] && any_records(state))
		return 0;
	ret = direct_recompute(state, conf, note, sizeof(note));
	if (ret)
		fprintf(stderr, "bju-net: %s\n", note);
	return ret;
}

static int dns_remove(const char *iface, const char *state, const char *conf, int previous,
                      char *note, size_t nnote)
{
	char tool[PATH_MAX];
	int ret;

	note[0] = 0;
	switch (previous) {
	case DNS_RESOLVECTL:
		if (!resolvectl_path(tool, sizeof(tool))) {
			snprintf(note, nnote, "resolvectl is gone, so its entry cannot be removed");
			return ENOENT;
		}
		ret = resolvectl_apply(tool, iface, NULL, 1, note, nnote);
		break;
	case DNS_RESOLVCONF:
		if (!resolvconf_path(tool, sizeof(tool))) {
			snprintf(note, nnote, "resolvconf is gone, so its entry cannot be removed");
			return ENOENT;
		}
		ret = resolvconf_apply(tool, iface, NULL, 1, note, nnote);
		break;
	case DNS_RESOLVFILE:
		record_delete(state, iface);
		return direct_recompute(state, conf, note, nnote);
	default:
		/* Nothing was recorded.  That is what a reboot leaves behind, so taking the
		 * adapter out again must not fail just because there is no entry of it anywhere:
		 * the tools are asked anyway, in case an earlier record was lost, but a clear that
		 * changes nothing is not an error.  The one thing that this program owns and can
		 * still see is the block, so only a block that is left behind after the attempt
		 * fails. */
		if (resolvectl_path(tool, sizeof(tool)))
			resolvectl_apply(tool, iface, NULL, 1, note, nnote);
		if (resolvconf_path(tool, sizeof(tool)))
			resolvconf_apply(tool, iface, NULL, 1, note, nnote);
		return reconcile_block(state, conf, note, nnote);
	}
	if (ret)
		return ret;
	/* The entry of this adapter is out of the hands of the tool that had it, but a block of
	 * an earlier run is still ours: this changes the resolver file as much as any other
	 * change, so it reconciles the block too. */
	return reconcile_block(state, conf, note, nnote);
}

/* The servers and domains of a record, for a removal that failed and has to keep them. */
static void config_from_record(const struct dns_record *record, struct dns_config *cfg)
{
	char text[DNS_TEXT], *token, *save;

	memset(cfg, 0, sizeof(*cfg));
	snprintf(text, sizeof(text), "%.*s", DNS_TEXT - 1, record->servers);
	for (token = strtok_r(text, " ", &save); token && cfg->nservers < DNS_MAX;
	     token = strtok_r(NULL, " ", &save))
		snprintf(cfg->servers[cfg->nservers++], DNS_SERVER, "%.*s", DNS_SERVER - 1, token);
	snprintf(text, sizeof(text), "%.*s", DNS_TEXT - 1, record->search);
	for (token = strtok_r(text, " ", &save); token && cfg->nsearch < DNS_MAX;
	     token = strtok_r(NULL, " ", &save))
		snprintf(cfg->search[cfg->nsearch++], DNS_DOMAIN, "%.*s", DNS_DOMAIN - 1, token);
}

static int set_dns(int argc, char **argv)
{
	char iface[IF_NAMESIZE], state[PATH_MAX], tool[PATH_MAX], conf[PATH_MAX];
	char note[DNS_REASON], reason[2 * DNS_REASON] = "";
	struct dns_config cfg;
	struct dns_record previous;
	int has_previous, remove, ret, applied = 0, chosen = DNS_NONE, last = ENOTSUP;

	if (argc == 1 && !strcmp(argv[0], "--reconcile"))
		return dns_reconcile();
	if (!parse_dns_arguments(argc, argv, &cfg))
		return usage();
	if (dns_interface_name(iface, sizeof(iface)))
		return usage();
	tool_deadline_begin();
	if (!state_dir(state, sizeof(state)))
		state[0] = 0;
	resolv_conf_path(conf, sizeof(conf));
	has_previous = state[0] && record_read(state, iface, &previous);
	remove = !cfg.nservers && !cfg.nsearch;

	if (remove) {
		int previous_mechanism = has_previous ? mechanism_id(previous.mechanism) : DNS_NONE;

		ret = dns_remove(iface, state, conf, previous_mechanism, note, sizeof(note));
		if (!ret) {
			record_delete(state, iface);
		} else if (state[0] && has_previous) {
			/* they are still there: keep what they were, so that status can say so */
			struct dns_config old;

			config_from_record(&previous, &old);
			record_write(state, iface, mechanism_name(previous_mechanism), 0, &old,
			             note);
		}
		return ret;
	}

	/* 1. systemd-resolved */
	if (resolvectl_path(tool, sizeof(tool))) {
		ret = resolvectl_apply(tool, iface, &cfg, 0, note, sizeof(note));
		if (!ret) {
			chosen = DNS_RESOLVECTL;
			applied = 1;
		} else {
			reason_add(reason, sizeof(reason), note);
			last = ret;
		}
	} else {
		reason_add(reason, sizeof(reason), "resolvectl is not installed");
	}

	/* 2. openresolv */
	if (!applied) {
		if (resolvconf_path(tool, sizeof(tool))) {
			ret = resolvconf_apply(tool, iface, &cfg, 0, note, sizeof(note));
			if (!ret) {
				chosen = DNS_RESOLVCONF;
				applied = 1;
			} else {
				reason_add(reason, sizeof(reason), note);
				last = ret;
			}
		} else {
			reason_add(reason, sizeof(reason), "resolvconf is not installed");
		}
	}

	/* 3. a marked block in /etc/resolv.conf */
	if (!applied) {
		if (state[0]) {
			/* the block is computed from the records, so this adapter has to be in them */
			record_write(state, iface, mechanism_name(DNS_RESOLVFILE), 1, &cfg, "");
			ret = direct_recompute(state, conf, note, sizeof(note));
			if (!ret) {
				chosen = DNS_RESOLVFILE;
				applied = 1;
			} else {
				reason_add(reason, sizeof(reason), note);
				last = ret;
			}
		} else {
			reason_add(reason, sizeof(reason),
			           "there is no state directory for a marked block");
		}
	}

	if (applied) {
		int previous_mechanism = has_previous ? mechanism_id(previous.mechanism) : DNS_NONE;

		if (state[0])
			record_write(state, iface, mechanism_name(chosen), 1, &cfg, note);
		if (previous_mechanism && previous_mechanism != chosen) {
			switch (previous_mechanism) {
			case DNS_RESOLVECTL:
				if (resolvectl_path(tool, sizeof(tool)))
					resolvectl_apply(tool, iface, NULL, 1, note, sizeof(note));
				break;
			case DNS_RESOLVCONF:
				if (resolvconf_path(tool, sizeof(tool)))
					resolvconf_apply(tool, iface, NULL, 1, note, sizeof(note));
				break;
			case DNS_RESOLVFILE:
				direct_recompute(state, conf, note, sizeof(note));
				break;
			}
		}
		if (state[0] && chosen != DNS_RESOLVFILE) {
			char rnote[DNS_REASON] = "";

			/* A block of an earlier run may be in the file, from before a reboot that
			 * took the records with it; it has to go, or its servers stay in front of
			 * the ones just applied.  If it cannot be taken back, the record says so,
			 * and "bju net status" shows it. */
			if (reconcile_block(state, conf, rnote, sizeof(rnote))) {
				reason_add(note, sizeof(note), rnote);
				record_write(state, iface, mechanism_name(chosen), 1, &cfg, note);
			}
		}
		return 0;
	}

	if (state[0]) {
		char rnote[DNS_REASON];

		/* nothing could be applied: take back a block of an earlier run all the same,
		 * so that its servers of a dead VPN do not outlive this attempt */
		reconcile_block(state, conf, rnote, sizeof(rnote));
		record_write(state, iface, mechanism_name(DNS_NONE), 0, &cfg, reason);
	}
	return last;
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
				fprintf(stderr, "bju-net: layer 2 is disabled for this prefix\n");
				return EACCES;
			}
			return commands[i].func(argc - 2, argv + 2);
		}
	return usage();
}
