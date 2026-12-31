// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * lsw-net capture - the packets of this machine for the drivers of Windows programs
 *
 * Callouts of the Windows Filtering Platform see each packet and decide on it: this is what
 * firewalls, packet filters such as WinDivert and traffic shapers do.  Here netfilter hands the
 * packets to a queue, this program passes them to the driver's process, and back comes a verdict.
 * The rules are in a table that belongs to our socket and so goes away with us, whatever happens.
 *
 * File descriptor 3 is a socket that keeps the boundaries of messages, see struct capture_msg.
 *
 * A driver that changes a packet doesn't return it, but takes it out and sends another one a
 * little later.  To let the packet keep what the kernel knows about it (its socket, the
 * interface, the connection), one that was taken out waits for a while.  If something similar is
 * then sent in the same direction it goes on with the new content.  What has no such predecessor
 * is sent with a raw socket, or received from a TUN interface.  Traffic control moves the latter
 * to the interface that the packet is for: sockets can be bound to that, and rules can be about it.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_ether.h>
#include <linux/if_tun.h>
#include <linux/netfilter.h>
#include <linux/netfilter/nf_tables.h>
#include <linux/netfilter/nf_tables_compat.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nfnetlink_queue.h>
#include <linux/netlink.h>
#include <linux/pkt_cls.h>
#include <linux/pkt_sched.h>
#include <linux/rtnetlink.h>
#include <linux/tc_act/tc_mirred.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "capture.h"
#include "lsw.h"

#define HOST_FD		3
#define FIRST_QUEUE	0x4c00
#define MAX_QUEUED	4096	/* packets that the kernel keeps for us */
#define MAX_ENTRIES	8192	/* a power of 2 */
#define PRIORITY	0x4c530000	/* of packets that a raw socket sends, with the number of the queue */
#define HOLD_TIME	100	/* ms */
#define LONG_HOLD_TIME	5000	/* if there is no other way to send a packet */
#define ARRIVAL_TIME	1000	/* of packets that are written to a TUN interface */
#define MAX_TUNS	9
#define ANSWER_TIME	2000	/* a driver that hangs must not take the network away */
#define LOOPBACK	1	/* interface */

#ifndef NFT_TABLE_F_OWNER
#define NFT_TABLE_F_OWNER 0x2
#endif

/* what makes a packet similar to another one */
struct packet_key {
	uint8_t family, proto;
	uint16_t size, ip_id;
	uint32_t ports;
	uint32_t seq, ack;
	uint8_t addrs[32];
};

enum state { FREE, PENDING, HELD };

struct entry {
	struct entry *next, *prev;
	uint32_t id;
	enum state state;
	uint8_t hook;
	uint64_t time;
	struct packet_key key;
};

static struct entry entries[MAX_ENTRIES];
static struct entry pending = { .next = &pending, .prev = &pending };	/* the oldest is the first */
static struct entry held = { .next = &held, .prev = &held };
static int nft_fd = -1, queue_fd = -1, raw_fd = -1, raw6_fd = -1;
static unsigned int queue_num, config, seq;
static uint32_t last_id;	/* of a packet */
static int compat;	/* there is no "queue" expression but the iptables target */

/* What is written to such an interface is received by the machine, in the name of another
 * interface.  The first one is for packets that only come from this one. */
static struct tun {
	int fd;
	unsigned int index, target;
} tuns[MAX_TUNS];
static unsigned int nb_tuns;

/* packets that arrive a second time in this way */
static struct {
	uint64_t time;
	uint32_t hash;
	unsigned int size;
} expected[64];
static unsigned int nb_expected;

static uint64_t now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000ull + ts.tv_nsec / 1000000;
}

/*
 * netlink messages
 */

struct buffer {
	size_t size;
	char data[16384] __attribute__((aligned(8)));
};

static void *reserve(struct buffer *buf, size_t size)
{
	void *ret = buf->data + buf->size;

	if (buf->size + NLMSG_ALIGN(size) > sizeof(buf->data))
		_exit(ENOBUFS);
	memset(ret, 0, NLMSG_ALIGN(size));
	buf->size += NLMSG_ALIGN(size);
	return ret;
}

static struct nlmsghdr *begin_message(struct buffer *buf, int type, int flags, int family, int res_id)
{
	struct nlmsghdr *hdr = reserve(buf, NLMSG_HDRLEN);
	struct nfgenmsg *gen = reserve(buf, sizeof(*gen));

	hdr->nlmsg_type = type;
	hdr->nlmsg_flags = NLM_F_REQUEST | flags;
	hdr->nlmsg_seq = ++seq;
	gen->nfgen_family = family;
	gen->version = NFNETLINK_V0;
	gen->res_id = htons(res_id);
	return hdr;
}

static void end_message(struct buffer *buf, struct nlmsghdr *hdr)
{
	hdr->nlmsg_len = buf->data + buf->size - (char *)hdr;
}

static void put(struct buffer *buf, int type, const void *data, size_t size)
{
	struct nlattr *attr = reserve(buf, NLA_HDRLEN + size);

	attr->nla_type = type;
	attr->nla_len = NLA_HDRLEN + size;
	memcpy(attr + 1, data, size);
}

static void put_str(struct buffer *buf, int type, const char *str)
{
	put(buf, type, str, strlen(str) + 1);
}

static void put_be32(struct buffer *buf, int type, uint32_t value)
{
	value = htonl(value);
	put(buf, type, &value, sizeof(value));
}

static void put_be16(struct buffer *buf, int type, uint16_t value)
{
	value = htons(value);
	put(buf, type, &value, sizeof(value));
}

static struct nlattr *nest(struct buffer *buf, int type)
{
	struct nlattr *attr = reserve(buf, NLA_HDRLEN);

	attr->nla_type = type | NLA_F_NESTED;
	return attr;
}

static void end_nest(struct buffer *buf, struct nlattr *attr)
{
	attr->nla_len = buf->data + buf->size - (char *)attr;
}

static int open_netfilter(void)
{
	struct sockaddr_nl addr = { .nl_family = AF_NETLINK };
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);

	if (fd != -1 && bind(fd, (struct sockaddr *)&addr, sizeof(addr))) {
		close(fd);
		fd = -1;
	}
	return fd;
}

/*
 * Returns the first error for the messages.  The kernel is done with them when they have been sent, and
 * the answers are there.  Before 6.10 it doesn't answer the messages around the others at all.
 */
static int send_messages(int fd, struct buffer *buf)
{
	struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
	char reply[8192];
	int ret = 0;

	if (sendto(fd, buf->data, buf->size, 0, (struct sockaddr *)&kernel, sizeof(kernel)) == -1)
		return errno;
	for (;;) {
		struct nlmsghdr *hdr = (struct nlmsghdr *)reply;
		int size = recv(fd, reply, sizeof(reply), MSG_DONTWAIT);

		if (size == -1) {
			if (errno == EINTR)
				continue;
			if (!ret && errno != EAGAIN)
				ret = errno;
			return ret;
		}
		for (; NLMSG_OK(hdr, (unsigned int)size); hdr = NLMSG_NEXT(hdr, size))
			if (hdr->nlmsg_type == NLMSG_ERROR && !ret)
				ret = -((struct nlmsgerr *)NLMSG_DATA(hdr))->error;
	}
}

/*
 * rules
 */

static const struct {
	const char *name;
	int hook, priority;
} chains[CAPTURE_HOOKS] = {
	[CAPTURE_IN] = { "in", NF_INET_LOCAL_IN, 10 },
	[CAPTURE_FORWARD] = { "forward", NF_INET_FORWARD, 10 },
	/* before connections are tracked, as a driver may change the addresses */
	[CAPTURE_OUT] = { "out", NF_INET_LOCAL_OUT, -250 },
};

static const char *table_name(void)
{
	static char name[32];

	if (!name[0])
		snprintf(name, sizeof(name), "lsw-capture-%u", queue_num - FIRST_QUEUE);
	return name;
}

struct expr {
	struct nlattr *elem, *data;
};

static struct expr begin_expr(struct buffer *buf, const char *name)
{
	struct expr expr;

	expr.elem = nest(buf, NFTA_LIST_ELEM);
	put_str(buf, NFTA_EXPR_NAME, name);
	expr.data = nest(buf, NFTA_EXPR_DATA);
	return expr;
}

static void end_expr(struct buffer *buf, struct expr expr)
{
	end_nest(buf, expr.data);
	end_nest(buf, expr.elem);
}

struct rule {
	struct nlmsghdr *hdr;
	struct nlattr *exprs;
};

static struct rule begin_rule(struct buffer *buf, int chain)
{
	struct rule rule;

	rule.hdr = begin_message(buf, NFNL_SUBSYS_NFTABLES << 8 | NFT_MSG_NEWRULE, NLM_F_CREATE | NLM_F_APPEND,
				 NFPROTO_INET, 0);
	put_str(buf, NFTA_RULE_TABLE, table_name());
	put_str(buf, NFTA_RULE_CHAIN, chains[chain].name);
	rule.exprs = nest(buf, NFTA_RULE_EXPRESSIONS);
	return rule;
}

static void end_rule(struct buffer *buf, struct rule rule)
{
	end_nest(buf, rule.exprs);
	end_message(buf, rule.hdr);
}

/* go on if a property of the packet has this value */
static void put_match(struct buffer *buf, int key, const void *value, size_t size)
{
	struct expr expr = begin_expr(buf, "meta");
	struct nlattr *data;

	put_be32(buf, NFTA_META_DREG, NFT_REG_1);
	put_be32(buf, NFTA_META_KEY, key);
	end_expr(buf, expr);

	expr = begin_expr(buf, "cmp");
	put_be32(buf, NFTA_CMP_SREG, NFT_REG_1);
	put_be32(buf, NFTA_CMP_OP, NFT_CMP_EQ);
	data = nest(buf, NFTA_CMP_DATA);
	put(buf, NFTA_DATA_VALUE, value, size);
	end_nest(buf, data);
	end_expr(buf, expr);
}

static void add_accept_rule(struct buffer *buf, int chain, int key, uint32_t value)
{
	struct rule rule = begin_rule(buf, chain);
	struct nlattr *data, *verdict;
	struct expr expr;

	put_match(buf, key, &value, sizeof(value));
	expr = begin_expr(buf, "immediate");
	put_be32(buf, NFTA_IMMEDIATE_DREG, NFT_REG_VERDICT);
	data = nest(buf, NFTA_IMMEDIATE_DATA);
	verdict = nest(buf, NFTA_DATA_VERDICT);
	put_be32(buf, NFTA_VERDICT_CODE, NF_ACCEPT);
	end_nest(buf, verdict);
	end_nest(buf, data);
	end_expr(buf, expr);
	end_rule(buf, rule);
}

/* If nobody listens to the queue any more the packets just go on. */
static void add_queue_rule(struct buffer *buf, int chain, uint8_t family)
{
	struct rule rule = begin_rule(buf, chain);
	struct expr expr;

	put_match(buf, NFT_META_NFPROTO, &family, sizeof(family));
	if (compat) {
		struct {
			uint16_t num, total, flags, pad;
		} info = { queue_num, 1, 1 /* NFQ_FLAG_BYPASS */, 0 };

		expr = begin_expr(buf, "target");
		put_str(buf, NFTA_TARGET_NAME, "NFQUEUE");
		put_be32(buf, NFTA_TARGET_REV, 3);
		put(buf, NFTA_TARGET_INFO, &info, sizeof(info));
	} else {
		expr = begin_expr(buf, "queue");
		put_be16(buf, NFTA_QUEUE_NUM, queue_num);
		put_be16(buf, NFTA_QUEUE_TOTAL, 1);
		put_be16(buf, NFTA_QUEUE_FLAGS, NFT_QUEUE_FLAG_BYPASS);
	}
	end_expr(buf, expr);
	end_rule(buf, rule);
}

static void put_batch(struct buffer *buf, int type)
{
	end_message(buf, begin_message(buf, type, 0, AF_UNSPEC, NFNL_SUBSYS_NFTABLES));
}

static int create_table(void)
{
	struct buffer buf = { 0 };
	struct nlmsghdr *hdr;
	struct nlattr *hook;
	int i;

	put_batch(&buf, NFNL_MSG_BATCH_BEGIN);
	hdr = begin_message(&buf, NFNL_SUBSYS_NFTABLES << 8 | NFT_MSG_NEWTABLE, NLM_F_CREATE | NLM_F_EXCL, NFPROTO_INET, 0);
	put_str(&buf, NFTA_TABLE_NAME, table_name());
	put_be32(&buf, NFTA_TABLE_FLAGS, NFT_TABLE_F_OWNER);
	end_message(&buf, hdr);
	for (i = 0; i < CAPTURE_HOOKS; i++) {
		hdr = begin_message(&buf, NFNL_SUBSYS_NFTABLES << 8 | NFT_MSG_NEWCHAIN, NLM_F_CREATE, NFPROTO_INET, 0);
		put_str(&buf, NFTA_CHAIN_TABLE, table_name());
		put_str(&buf, NFTA_CHAIN_NAME, chains[i].name);
		hook = nest(&buf, NFTA_CHAIN_HOOK);
		put_be32(&buf, NFTA_HOOK_HOOKNUM, chains[i].hook);
		put_be32(&buf, NFTA_HOOK_PRIORITY, chains[i].priority);
		end_nest(&buf, hook);
		put_str(&buf, NFTA_CHAIN_TYPE, "filter");
		end_message(&buf, hdr);
	}
	put_batch(&buf, NFNL_MSG_BATCH_END);
	return send_messages(nft_fd, &buf);
}

static int set_rules(unsigned int layers)
{
	struct buffer buf = { 0 };
	struct nlmsghdr *hdr;
	int i;

	put_batch(&buf, NFNL_MSG_BATCH_BEGIN);
	for (i = 0; i < CAPTURE_HOOKS; i++) {
		hdr = begin_message(&buf, NFNL_SUBSYS_NFTABLES << 8 | NFT_MSG_DELRULE, 0, NFPROTO_INET, 0);
		put_str(&buf, NFTA_RULE_TABLE, table_name());
		put_str(&buf, NFTA_RULE_CHAIN, chains[i].name);
		end_message(&buf, hdr);

		if (!(layers & (CAPTURE_LAYER(i, 0) | CAPTURE_LAYER(i, 1))))
			continue;
		if (i == CAPTURE_OUT)
			add_accept_rule(&buf, i, NFT_META_PRIORITY, PRIORITY | queue_num);
		if (i == CAPTURE_IN && !(layers & CAPTURE_LOOPBACK))
			add_accept_rule(&buf, i, NFT_META_IIF, LOOPBACK);	/* these were seen when they were sent */
		if (i != CAPTURE_OUT && nb_tuns)
			add_accept_rule(&buf, i, NFT_META_IIF, tuns[0].index);
		if (layers & CAPTURE_LAYER(i, 0))
			add_queue_rule(&buf, i, NFPROTO_IPV4);
		if (layers & CAPTURE_LAYER(i, 1))
			add_queue_rule(&buf, i, NFPROTO_IPV6);
	}
	put_batch(&buf, NFNL_MSG_BATCH_END);
	return send_messages(nft_fd, &buf);
}

static int configure(unsigned int layers)
{
	int ret = set_rules(layers);

	if (ret && !compat) {
		compat = 1;
		if (set_rules(layers))
			compat = 0;
		else
			ret = 0;
	}
	if (!ret)
		config = layers;
	return ret;
}

/*
 * the queue
 */

static int configure_queue(int type, const void *data, size_t size)
{
	struct buffer buf = { 0 };
	struct nlmsghdr *hdr;

	hdr = begin_message(&buf, NFNL_SUBSYS_QUEUE << 8 | NFQNL_MSG_CONFIG, NLM_F_ACK, AF_UNSPEC, queue_num);
	put(&buf, type, data, size);
	if (type == NFQA_CFG_FLAGS)
		put_be32(&buf, NFQA_CFG_MASK, ntohl(*(const uint32_t *)data));
	end_message(&buf, hdr);
	return send_messages(queue_fd, &buf);
}

static int create_queue(void)
{
	struct nfqnl_msg_config_cmd cmd = { .command = NFQNL_CFG_CMD_BIND };
	struct nfqnl_msg_config_params params = { .copy_range = htonl(CAPTURE_MAX_PACKET), .copy_mode = NFQNL_COPY_PACKET };
	uint32_t max = htonl(MAX_QUEUED), flags = htonl(NFQA_CFG_F_FAIL_OPEN);
	int ret, size = 16 << 20, one = 1;

	setsockopt(queue_fd, SOL_SOCKET, SO_RCVBUFFORCE, &size, sizeof(size));
	setsockopt(queue_fd, SOL_NETLINK, NETLINK_NO_ENOBUFS, &one, sizeof(one));
	for (queue_num = FIRST_QUEUE; queue_num < FIRST_QUEUE + 256; queue_num++) {
		ret = configure_queue(NFQA_CFG_CMD, &cmd, sizeof(cmd));
		if (ret != EBUSY && ret != EPERM && ret != EEXIST)
			break;
		if (ret == EPERM && queue_num > FIRST_QUEUE + 8)
			break;	/* it isn't about the queue */
	}
	if (!ret)
		ret = configure_queue(NFQA_CFG_QUEUE_MAXLEN, &max, sizeof(max));
	if (!ret)
		ret = configure_queue(NFQA_CFG_FLAGS, &flags, sizeof(flags));
	if (!ret)
		ret = configure_queue(NFQA_CFG_PARAMS, &params, sizeof(params));
	return ret;
}

static void send_verdict(uint32_t id, int verdict, const void *data, unsigned int size)
{
	struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
	struct nfqnl_msg_verdict_hdr vh = { htonl(verdict), htonl(id) };
	struct nlattr attr = { NLA_HDRLEN + size, NFQA_PAYLOAD };
	struct buffer buf = { 0 };
	struct nlmsghdr *hdr;
	char pad[4] = { 0 };
	struct iovec iov[4] = {
		{ buf.data, 0 }, { &attr, sizeof(attr) }, { (void *)data, size }, { pad, NLA_ALIGN(size) - size }
	};
	struct msghdr msg = { &kernel, sizeof(kernel), iov, data ? 4 : 1, NULL, 0, 0 };

	hdr = begin_message(&buf, NFNL_SUBSYS_QUEUE << 8 | NFQNL_MSG_VERDICT, 0, AF_UNSPEC, queue_num);
	put(&buf, NFQA_VERDICT_HDR, &vh, sizeof(vh));
	end_message(&buf, hdr);
	iov[0].iov_len = buf.size;
	if (data)
		hdr->nlmsg_len += NLA_HDRLEN + NLA_ALIGN(size);
	sendmsg(queue_fd, &msg, 0);
}

static void unlink_entry(struct entry *entry)
{
	entry->next->prev = entry->prev;
	entry->prev->next = entry->next;
	entry->state = FREE;
}

static void link_entry(struct entry *list, struct entry *entry, enum state state)
{
	entry->next = list;
	entry->prev = list->prev;
	list->prev->next = entry;
	list->prev = entry;
	entry->state = state;
	entry->time = now();
}

static struct entry *get_entry(uint32_t id)
{
	return &entries[id & (MAX_ENTRIES - 1)];
}

/* one that has waited for too long */
static void expire_entry(struct entry *entry)
{
	enum state state = entry->state;

	unlink_entry(entry);
	send_verdict(entry->id, state == PENDING ? NF_ACCEPT : NF_DROP, NULL, 0);
}

/*
 * packets
 */

static int is_ipv6(const uint8_t *data)
{
	return data[0] >> 4 == 6;
}

static int get_key(struct packet_key *key, const uint8_t *data, unsigned int size)
{
	unsigned int pos;

	memset(key, 0, sizeof(*key));
	key->size = size;
	if (size >= 40 && is_ipv6(data)) {
		key->family = AF_INET6;
		key->proto = data[6];
		memcpy(key->addrs, data + 8, 32);
		pos = 40;
	} else if (size >= 20 && data[0] >> 4 == 4) {
		key->family = AF_INET;
		key->proto = data[9];
		memcpy(&key->ip_id, data + 4, 2);
		memcpy(key->addrs, data + 12, 8);
		pos = (data[0] & 15) * 4;
	} else {
		return 0;
	}
	if ((key->proto == IPPROTO_TCP || key->proto == IPPROTO_UDP) && size >= pos + 4)
		memcpy(&key->ports, data + pos, 4);
	if (key->proto == IPPROTO_TCP && size >= pos + 12) {
		memcpy(&key->seq, data + pos + 4, 4);
		memcpy(&key->ack, data + pos + 8, 4);
	}
	return 1;
}

static int same_connection(const struct packet_key *a, const struct packet_key *b)
{
	return a->ports == b->ports && !memcmp(a->addrs, b->addrs, sizeof(a->addrs));
}

/* if a driver has only changed the addresses, for a redirection */
static int same_content(const struct packet_key *a, const struct packet_key *b)
{
	return a->size == b->size && a->ip_id == b->ip_id && a->seq == b->seq && a->ack == b->ack;
}

static struct entry *find_held(int hook, const struct packet_key *key)
{
	struct entry *entry;

	for (entry = held.next; entry != &held; entry = entry->next)
		if (entry->hook == hook && entry->key.family == key->family && entry->key.proto == key->proto &&
		    same_connection(&entry->key, key))
			return entry;
	for (entry = held.next; entry != &held; entry = entry->next)
		if (entry->hook == hook && entry->key.family == key->family && entry->key.proto == key->proto &&
		    same_content(&entry->key, key))
			return entry;
	return NULL;
}

static void open_raw_sockets(void)
{
	int on = 1, priority = PRIORITY | queue_num, size = 4 << 20;

	raw_fd = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_RAW);
	raw6_fd = socket(AF_INET6, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_RAW);
	if (raw_fd != -1) {
		setsockopt(raw_fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
		setsockopt(raw_fd, SOL_SOCKET, SO_SNDBUFFORCE, &size, sizeof(size));
		setsockopt(raw_fd, SOL_SOCKET, SO_PRIORITY, &priority, sizeof(priority));
	}
	if (raw6_fd != -1) {
		setsockopt(raw6_fd, SOL_SOCKET, SO_SNDBUFFORCE, &size, sizeof(size));
		setsockopt(raw6_fd, SOL_SOCKET, SO_PRIORITY, &priority, sizeof(priority));
	}
}

/* The kernel doesn't do this for packets with their own header.  It computes the checksums. */
static void send_fragments(const uint8_t *data, unsigned int size, const struct sockaddr_in *addr)
{
	unsigned int header = (data[0] & 15) * 4, pos, len, mtu = 1500, offset;
	socklen_t mtu_size = sizeof(mtu);
	uint8_t buffer[65536];
	int fd;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd != -1) {
		if (connect(fd, (const struct sockaddr *)addr, sizeof(*addr)) ||
		    getsockopt(fd, IPPROTO_IP, 14 /* IP_MTU */, &mtu, &mtu_size))
			mtu = 1500;
		close(fd);
	}
	if (mtu < header + 8)
		return;
	memcpy(buffer, data, header);
	if (!buffer[4] && !buffer[5])
		buffer[4] = seq >> 8, buffer[5] = ++seq | 1;	/* all of them need the same */
	offset = (data[6] << 8 | data[7]);
	for (pos = header; pos < size; pos += len) {
		unsigned int field = offset + (pos - header) / 8;

		len = (mtu - header) & ~7u;
		if (len >= size - pos)
			len = size - pos;
		else
			field |= 0x2000;	/* more of them follow */
		buffer[2] = (header + len) >> 8;
		buffer[3] = header + len;
		buffer[6] = field >> 8;
		buffer[7] = field;
		memcpy(buffer + header, data + pos, len);
		sendto(raw_fd, buffer, header + len, 0, (const struct sockaddr *)addr, sizeof(*addr));
	}
}

static void send_raw(const uint8_t *data, unsigned int size, unsigned int index)
{
	if (is_ipv6(data)) {
		struct sockaddr_in6 addr = { .sin6_family = AF_INET6 };

		memcpy(&addr.sin6_addr, data + 24, 16);
		if (IN6_IS_ADDR_LINKLOCAL(&addr.sin6_addr) || IN6_IS_ADDR_MC_LINKLOCAL(&addr.sin6_addr))
			addr.sin6_scope_id = index;
		sendto(raw6_fd, data, size, 0, (struct sockaddr *)&addr, sizeof(addr));
	} else {
		struct sockaddr_in addr = { .sin_family = AF_INET };

		memcpy(&addr.sin_addr, data + 16, 4);
		if (sendto(raw_fd, data, size, 0, (struct sockaddr *)&addr, sizeof(addr)) == -1 &&
		    errno == EMSGSIZE && !(data[6] & 0x40))
			send_fragments(data, size, &addr);
	}
}

static void write_setting(const char *family, const char *interface, const char *name, const char *value)
{
	char path[128];
	int fd;

	snprintf(path, sizeof(path), "/proc/sys/net/%s/conf/%s/%s", family, interface, name);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd == -1)
		return;
	if (write(fd, value, strlen(value)) == -1)
		fprintf(stderr, "bju-net: can't set %s: %s\n", path, strerror(errno));
	close(fd);
}

static struct nlmsghdr *begin_traffic(struct buffer *buf, int type, int flags, struct tcmsg tc)
{
	struct nlmsghdr *hdr = reserve(buf, NLMSG_HDRLEN);

	hdr->nlmsg_type = type;
	hdr->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | flags;
	hdr->nlmsg_seq = ++seq;
	memcpy(reserve(buf, sizeof(tc)), &tc, sizeof(tc));
	return hdr;
}

/* let what arrives at an interface arrive at another one */
static int redirect(unsigned int index, unsigned int target)
{
	struct tcmsg ingress = { .tcm_ifindex = index, .tcm_handle = TC_H_MAKE(TC_H_INGRESS, 0), .tcm_parent = TC_H_INGRESS };
	struct tcmsg filter = { .tcm_ifindex = index, .tcm_parent = TC_H_MAKE(TC_H_INGRESS, 0),
				.tcm_info = TC_H_MAKE(1 << 16, htons(ETH_P_ALL)) };
	struct {
		struct tc_u32_sel sel;
		struct tc_u32_key key;		/* that matches anything */
	} all = { .sel = { .flags = TC_U32_TERMINAL, .nkeys = 1 }, .key = { 0 } };
	struct tc_mirred mirred = { .action = TC_ACT_STOLEN, .eaction = TCA_INGRESS_REDIR, .ifindex = target };
	struct nlattr *options, *actions, *action, *parameters;
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE), ret;
	struct buffer buf = { 0 };
	struct nlmsghdr *hdr;

	if (fd == -1)
		return errno;
	hdr = begin_traffic(&buf, RTM_NEWQDISC, NLM_F_CREATE | NLM_F_EXCL, ingress);
	put_str(&buf, TCA_KIND, "ingress");
	end_message(&buf, hdr);
	ret = send_messages(fd, &buf);
	if (!ret) {
		buf.size = 0;
		hdr = begin_traffic(&buf, RTM_NEWTFILTER, NLM_F_CREATE | NLM_F_EXCL, filter);
		put_str(&buf, TCA_KIND, "u32");
		options = nest(&buf, TCA_OPTIONS);
		put(&buf, TCA_U32_SEL, &all, sizeof(all));
		actions = nest(&buf, TCA_U32_ACT);
		action = nest(&buf, 1);
		put_str(&buf, TCA_ACT_KIND, "mirred");
		parameters = nest(&buf, TCA_ACT_OPTIONS);
		put(&buf, TCA_MIRRED_PARMS, &mirred, sizeof(mirred));
		end_nest(&buf, parameters);
		end_nest(&buf, action);
		end_nest(&buf, actions);
		end_nest(&buf, options);
		end_message(&buf, hdr);
		ret = send_messages(fd, &buf);
	}
	close(fd);
	return ret;
}

/* A driver names interfaces by number; only the ones that we made are its business. */
static int is_lsw(unsigned int index)
{
	char name[IF_NAMESIZE] = "";

	if (!index)		/* which means the first one, that we make */
		return 1;
	if (if_indextoname(index, name) && !strncmp(name, PREFIX, strlen(PREFIX)))
		return 1;
	if (!name[0])
		snprintf(name, sizeof(name), "%u", index);
	fprintf(stderr, "bju-net: refusing to inject into %s\n", name);
	return 0;
}

static struct tun *open_tun(unsigned int target)
{
	struct ifreq ifr = { .ifr_name = "lswcap%d" };
	struct tun *tun = &tuns[nb_tuns];
	int fd, sock;

	if (!is_lsw(target))
		return NULL;

	fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC | O_NONBLOCK);
	if (fd == -1)
		return NULL;
	ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
	if (ioctl(fd, TUNSETIFF, &ifr)) {
		close(fd);
		return NULL;
	}
	write_setting("ipv6", ifr.ifr_name, "addr_gen_mode", "1");	/* none */
	write_setting("ipv6", ifr.ifr_name, "accept_ra", "0");
	write_setting("ipv4", ifr.ifr_name, "rp_filter", "0");
	write_setting("ipv4", ifr.ifr_name, "accept_local", "1");
	tun->fd = fd;
	tun->index = if_nametoindex(ifr.ifr_name);
	tun->target = target;
	if (target) {
		int err = redirect(tun->index, target);

		if (err) {
			fprintf(stderr, "bju-net: packets for interface %u come from another one: %s\n", target, strerror(err));
			tun->index = 0;
		}
	}
	sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (!ioctl(sock, SIOCGIFFLAGS, &ifr)) {
		ifr.ifr_flags |= IFF_UP | IFF_NOARP;
		ioctl(sock, SIOCSIFFLAGS, &ifr);
	}
	close(sock);
	nb_tuns++;
	if (!target)
		set_rules(config);
	return tun;
}

static struct tun *get_tun(unsigned int target)
{
	unsigned int i;

	if (!nb_tuns && !open_tun(0))
		return NULL;
	for (i = 1; target && i < nb_tuns; i++)
		if (tuns[i].target == target)
			return tuns[i].index ? &tuns[i] : &tuns[0];
	if (target && nb_tuns < MAX_TUNS && open_tun(target) && tuns[nb_tuns - 1].index)
		return &tuns[nb_tuns - 1];
	return &tuns[0];
}

static uint32_t get_hash(const uint8_t *data, unsigned int size)
{
	uint32_t hash = 0x811c9dc5;
	unsigned int i;

	for (i = 0; i < size; i++) {
		/* a packet that is sent gets an identification if it has none, and another checksum */
		if (!is_ipv6(data) && (i == 4 || i == 5 || i == 10 || i == 11))
			continue;
		hash = (hash ^ data[i]) * 0x1000193;
	}
	return hash;
}

static void expect(const uint8_t *data, unsigned int size)
{
	unsigned int i = nb_expected++ % 64;

	expected[i].time = now();
	expected[i].size = size;
	expected[i].hash = get_hash(data, size);
}

static int is_expected(const uint8_t *data, unsigned int size)
{
	unsigned int i;
	uint32_t hash;

	for (i = 0; i < 64 && expected[i].size != size; i++)
		;
	if (i == 64)
		return 0;
	hash = get_hash(data, size);
	for (; i < 64; i++) {
		if (expected[i].size != size || expected[i].hash != hash)
			continue;
		expected[i].size = 0;
		if (now() - expected[i].time < ARRIVAL_TIME)
			return 1;
	}
	return 0;
}

/* The kernel puts fragments together, so that they would not be recognized later. */
static int is_fragment(const uint8_t *data)
{
	return is_ipv6(data) ? data[6] == 44 : (data[6] & 0x3f) || data[7];
}

static void receive_packet(int hook, unsigned int index, const uint8_t *data, unsigned int size)
{
	unsigned int target = hook == CAPTURE_IN && !is_fragment(data) ? index : 0;
	struct tun *tun;

	if (!is_lsw(target))
		return;
	tun = get_tun(target);

	if (!tun)
		return;
	if (tun != &tuns[0])
		expect(data, size);
	if (write(tun->fd, data, size) == -1 && errno != EAGAIN)
		fprintf(stderr, "bju-net: can't deliver a packet: %s\n", strerror(errno));
}

static void inject(int hook, unsigned int in_index, unsigned int out_index, const uint8_t *data, unsigned int size)
{
	struct packet_key key;
	struct entry *entry;

	if (hook >= CAPTURE_HOOKS || !is_lsw(in_index) || !is_lsw(out_index) ||
	    !get_key(&key, data, size))
		return;
	entry = find_held(hook, &key);
	if (entry && size <= 0xffff - NLA_HDRLEN) {
		unlink_entry(entry);
		send_verdict(entry->id, NF_ACCEPT, data, size);
	} else if (hook == CAPTURE_OUT) {
		send_raw(data, size, out_index);
	} else {
		receive_packet(hook, in_index, data, size);
	}
}

/*
 * messages
 */

static int send_host(const struct capture_msg *msg, const void *data, size_t size)
{
	struct iovec iov[2] = { { (void *)msg, sizeof(*msg) }, { (void *)data, size } };
	struct msghdr hdr = { .msg_iov = iov, .msg_iovlen = 2 };
	int ret;

	do
		ret = sendmsg(HOST_FD, &hdr, MSG_NOSIGNAL);
	while (ret == -1 && errno == EINTR);
	return ret != -1;
}

/*
 * The driver is gone.  The rules go first, and the packets that still wait go on.  If the table went with
 * packets in the queue, the kernel would drop them, some versions with a warning.
 */
static void __attribute__((noreturn)) finish(void)
{
	struct pollfd pfd = { .fd = queue_fd, .events = POLLIN };
	static char buffer[0x20000];
	int i;

	set_rules(0);
	while (held.next != &held)
		expire_entry(held.next);
	for (i = 0; i < 100; i++) {
		struct nfqnl_msg_verdict_hdr vh = { htonl(NF_ACCEPT), htonl(last_id + 0x100000) };
		struct buffer buf = { 0 };
		struct nlmsghdr *hdr;

		hdr = begin_message(&buf, NFNL_SUBSYS_QUEUE << 8 | NFQNL_MSG_VERDICT_BATCH, 0, AF_UNSPEC, queue_num);
		put(&buf, NFQA_VERDICT_HDR, &vh, sizeof(vh));
		end_message(&buf, hdr);
		send(queue_fd, buf.data, buf.size, 0);
		/* one may have been on its way */
		if (poll(&pfd, 1, 10) <= 0)
			break;
		while (recv(queue_fd, buffer, sizeof(buffer), MSG_DONTWAIT) > 0)
			;
	}
	_exit(0);
}

static void read_queue(void)
{
	static char buffer[0x20000] __attribute__((aligned(8)));
	struct nlmsghdr *hdr = (struct nlmsghdr *)buffer;
	int size = recv(queue_fd, buffer, sizeof(buffer), MSG_DONTWAIT);

	for (; size > 0 && NLMSG_OK(hdr, (unsigned int)size); hdr = NLMSG_NEXT(hdr, size)) {
		struct capture_msg msg = { .type = CAPTURE_PACKET };
		const uint8_t *data = NULL;
		unsigned int data_size = 0;
		int hook = -1, len, i;
		struct nlattr *attr;
		struct entry *entry;

		if (hdr->nlmsg_type != (NFNL_SUBSYS_QUEUE << 8 | NFQNL_MSG_PACKET))
			continue;
		attr = (struct nlattr *)((char *)NLMSG_DATA(hdr) + NLMSG_ALIGN(sizeof(struct nfgenmsg)));
		len = (char *)hdr + hdr->nlmsg_len - (char *)attr;
		while (len >= NLA_HDRLEN && attr->nla_len >= NLA_HDRLEN && attr->nla_len <= len) {
			void *value = (char *)attr + NLA_HDRLEN;

			switch (attr->nla_type & NLA_TYPE_MASK) {
			case NFQA_PACKET_HDR:
				msg.id = ntohl(((struct nfqnl_msg_packet_hdr *)value)->packet_id);
				hook = ((struct nfqnl_msg_packet_hdr *)value)->hook;
				break;
			case NFQA_IFINDEX_INDEV:
				msg.in_index = ntohl(*(uint32_t *)value);
				break;
			case NFQA_IFINDEX_OUTDEV:
				msg.out_index = ntohl(*(uint32_t *)value);
				break;
			case NFQA_PAYLOAD:
				data = value;
				data_size = attr->nla_len - NLA_HDRLEN;
				break;
			}
			len -= NLA_ALIGN(attr->nla_len);
			attr = (struct nlattr *)((char *)attr + NLA_ALIGN(attr->nla_len));
		}
		for (i = 0; i < CAPTURE_HOOKS; i++)
			if (chains[i].hook == hook)
				break;
		msg.hook = i;
		last_id = msg.id;
		entry = get_entry(msg.id);
		if (entry->state != FREE)
			expire_entry(entry);
		if (i == CAPTURE_HOOKS || !data || !get_key(&entry->key, data, data_size) ||
		    (i == CAPTURE_IN && is_expected(data, data_size))) {
			send_verdict(msg.id, NF_ACCEPT, NULL, 0);
			continue;
		}
		entry->id = msg.id;
		entry->hook = msg.hook;
		link_entry(&pending, entry, PENDING);
		if (!send_host(&msg, data, data_size))
			finish();
	}
}

static void read_host(void)
{
	static char buffer[sizeof(struct capture_msg) + CAPTURE_MAX_PACKET] __attribute__((aligned(8)));
	struct capture_msg *msg = (struct capture_msg *)buffer;
	struct entry *entry;
	int size;

	size = recv(HOST_FD, buffer, sizeof(buffer), MSG_DONTWAIT);
	if (size == -1 && (errno == EAGAIN || errno == EINTR))
		return;
	if (size <= 0)
		finish();
	if (size < (int)sizeof(*msg))
		return;

	switch (msg->type) {
	case CAPTURE_CONFIGURE: {
		struct capture_msg reply = { .type = CAPTURE_CONFIGURED };

		reply.id = configure(msg->id & CAPTURE_ALL_LAYERS);
		send_host(&reply, NULL, 0);
		break;
	}
	case CAPTURE_VERDICT:
		entry = get_entry(msg->id);
		if (entry->id != msg->id || entry->state != PENDING)
			break;
		unlink_entry(entry);
		if (msg->verdict == CAPTURE_HOLD)
			link_entry(&held, entry, HELD);
		else
			send_verdict(msg->id, msg->verdict == CAPTURE_ACCEPT ? NF_ACCEPT : NF_DROP, NULL, 0);
		break;
	case CAPTURE_INJECT:
		inject(msg->hook, msg->in_index, msg->out_index, (uint8_t *)(msg + 1), size - sizeof(*msg));
		break;
	}
}

static int expire(struct entry *list, unsigned int limit, int timeout)
{
	uint64_t time = now();

	while (list->next != list) {
		uint64_t age = time - list->next->time;

		if (age < limit) {
			int left = limit - age;

			return timeout == -1 || left < timeout ? left : timeout;
		}
		expire_entry(list->next);
	}
	return timeout;
}

static void __attribute__((noreturn)) run(void)
{
	struct pollfd fds[2] = { { .fd = HOST_FD, .events = POLLIN }, { .fd = queue_fd, .events = POLLIN } };
	int hold_time = raw_fd == -1 ? LONG_HOLD_TIME : HOLD_TIME;

	for (;;) {
		int timeout = expire(&pending, ANSWER_TIME, -1);

		timeout = expire(&held, hold_time, timeout);
		if (poll(fds, 2, timeout) == -1 && errno != EINTR)
			_exit(errno);
		if (fds[0].revents)
			read_host();
		if (fds[1].revents)
			read_queue();
	}
}

static int start(void)
{
	int ret;

	queue_fd = open_netfilter();
	nft_fd = open_netfilter();
	if (queue_fd == -1 || nft_fd == -1)
		return errno;
	ret = create_queue();
	if (!ret)
		ret = create_table();
	if (!ret)
		open_raw_sockets();
	return ret;
}

/* Goes on in another process when everything is ready. */
int capture(int argc, char **argv)
{
	int type = 0, ret = 0, null, fds[2], size = 8 << 20;
	socklen_t len = sizeof(type);
	pid_t pid;

	if (argc != 1 || atoi(argv[0]) != CAPTURE_VERSION ||
	    getsockopt(HOST_FD, SOL_SOCKET, SO_TYPE, &type, &len) || type != SOCK_SEQPACKET)
		return EINVAL;
	if (pipe2(fds, O_CLOEXEC))
		return errno;
	pid = fork();
	if (pid == -1)
		return errno;
	if (pid) {
		close(fds[1]);
		if (read(fds[0], &ret, sizeof(ret)) != sizeof(ret))
			ret = EIO;
		return ret;
	}

	close(fds[0]);
	setsid();
	signal(SIGPIPE, SIG_IGN);
	null = open("/dev/null", O_RDWR | O_CLOEXEC);
	dup2(null, 0);
	dup2(null, 1);
	setsockopt(HOST_FD, SOL_SOCKET, SO_SNDBUFFORCE, &size, sizeof(size));
	ret = start();
	if (write(fds[1], &ret, sizeof(ret)) != sizeof(ret) || ret)
		_exit(ret);
	close(fds[1]);
	run();
}
