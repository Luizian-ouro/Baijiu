// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * USB devices for tests/win/usb.c.
 *
 *   device single|composite     plug the device in; the program works until it is pulled out
 *   device stop                 pull it out
 *
 * The device is at a port of Linux's virtual host controller (the module vhci-hcd), which is meant for
 * devices of other computers and speaks the USB/IP protocol.  This program is the other computer.  See
 * Documentation/usb/usbip_protocol.rst.  If LSW_USBIP is set, the device goes to libusb.c instead, over the
 * socket of that name.
 *
 * "single" has one interface, which says with version 1.0 of Microsoft's descriptors that it wants WinUSB.
 * "composite" has four functions:  the same interface, which says it with version 2.0; an interface with
 * two settings, where the second one has isochronous endpoints; one that no driver is for; and one with two
 * interfaces, where the data for each come back from the other.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "device.h"

#define VHCI "/sys/devices/platform/vhci_hcd.0/"
#define VENDOR_CODE 0xcd
#define PACKET_SIZE 512

/* the protocol, all of it is big endian */

enum { CMD_SUBMIT = 1, CMD_UNLINK, RET_SUBMIT, RET_UNLINK };

struct header {
	uint32_t command, seqnum, devid, direction, ep;
	union {
		struct {
			uint32_t flags, length, start_frame, packets, interval;
			uint8_t setup[8];
		} submit;
		struct {
			uint32_t status, length, start_frame, packets, errors;
		} submitted;
		uint32_t unlink_seqnum;
		uint32_t unlink_status;
		uint32_t pad[7];
	};
};

struct iso_packet {
	uint32_t offset, length, actual, status;
};

#define FLAG_ZERO_PACKET 0x40

struct urb {
	struct urb *next;
	uint32_t seqnum, flags, length, actual, packets;
	int in, status;
	uint8_t setup[8];
	uint64_t due;			/* when it is done, if the device takes its time */
	struct iso_packet *iso;
	uint8_t data[];
};

/* what an endpoint has to send */
struct job {
	struct job *next;
	enum { SEND, HALT } type;
	uint32_t size, done;
	uint8_t *data;			/* a sequence of bytes if this is NULL */
};

struct endpoint {
	enum { NONE, JOBS, LOG, SOURCE, SINK, LOOP, ISOCH } type;
	int halted;
	unsigned int count;		/* bytes or packets */
	uint64_t next_time;
	struct urb *urbs;
	struct job *jobs;
};

static struct endpoint eps[32];		/* with 16 for IN */
static struct test_log bulk_log, isoch_log;
static unsigned int transfer_size;	/* of the current transfer for bulk_log */
static uint8_t configuration, settings[8];
static int sock, composite;

static void die(const char *what)
{
	perror(what);
	exit(1);
}

static uint64_t now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000ull + ts.tv_nsec / 1000;
}

static struct endpoint *get_ep(uint8_t address)
{
	return &eps[(address & 15) + (address & 0x80 ? 16 : 0)];
}

/* descriptors */

#define WORD(x) (uint8_t)(x), (uint8_t)((x) >> 8)
#define DWORD(x) WORD(x), WORD((x) >> 16)
#define CONFIG(size, interfaces) 9, USB_DT_CONFIG, WORD(size), interfaces, 1, 0, 0xa0, 50
#define INTERFACE(number, setting, eps, name) 9, USB_DT_INTERFACE, number, setting, eps, 0xff, 0, 0, name
#define ENDPOINT(address, type, size, interval) 7, USB_DT_ENDPOINT, address, type, WORD(size), interval
#define BULK_PAIR(out, in) ENDPOINT(out, 2, PACKET_SIZE, 0), ENDPOINT(in, 2, PACKET_SIZE, 0)

static const uint8_t device_desc[] = {
	18, USB_DT_DEVICE, WORD(0x200), 0, 0, 0, 64, WORD(TEST_VID), WORD(TEST_PID_SINGLE), WORD(0x123), 1, 2, 3, 1
};
static const uint8_t composite_desc[] = {
	18, USB_DT_DEVICE, WORD(0x210), 0, 0, 0, 64, WORD(TEST_VID), WORD(TEST_PID_COMPOSITE), WORD(0x123), 1, 2, 3, 1
};
static const uint8_t qualifier[] = { 10, USB_DT_DEVICE_QUALIFIER, WORD(0x200), 0, 0, 0, 64, 1, 0 };

#define REQUEST_INTERFACE \
	INTERFACE(0, 0, 3, 4), BULK_PAIR(0x01, 0x82), ENDPOINT(0x83, 3, 32, 6)

static const uint8_t config_desc[] = { CONFIG(9 + 30, 1), REQUEST_INTERFACE };
static const uint8_t composite_config_desc[] = {
	CONFIG(9 + 30 + 23 + 37 + 23 + 8 + 23 + 23, 5),
	REQUEST_INTERFACE,
	INTERFACE(1, 0, 2, 0), BULK_PAIR(0x04, 0x84),
	INTERFACE(1, 1, 4, 0), BULK_PAIR(0x04, 0x84),
		ENDPOINT(0x05, 5, PACKET_SIZE | 1 << 11, 4), ENDPOINT(0x85, 5, PACKET_SIZE | 1 << 11, 4),
	INTERFACE(2, 0, 2, 0), BULK_PAIR(0x06, 0x86),
	8, USB_DT_INTERFACE_ASSOCIATION, 3, 2, 0xff, 0, 0, 5,
	INTERFACE(3, 0, 2, 0), BULK_PAIR(0x07, 0x87),
	INTERFACE(4, 0, 2, 0), BULK_PAIR(0x08, 0x88),
};

static const char *const strings[] = { "", "LSW", "LSW test", TEST_SERIAL, "LSW test interface", "LSW pair" };

/* Microsoft's descriptors, version 1.0 */
static const uint8_t compat_id[] = {
	DWORD(40), WORD(0x100), WORD(4), 1, 0, 0, 0, 0, 0, 0, 0,
	0, 1, 'W', 'I', 'N', 'U', 'S', 'B', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

struct buffer {
	unsigned int size;
	uint8_t data[4096];
};

static void add(struct buffer *b, const void *data, unsigned int size)
{
	memcpy(b->data + b->size, data, size);
	b->size += size;
}

static void add_word(struct buffer *b, unsigned int value)
{
	uint8_t data[] = { WORD(value) };

	add(b, data, 2);
}

static void add_dword(struct buffer *b, unsigned int value)
{
	uint8_t data[] = { DWORD(value) };

	add(b, data, 4);
}

static void add_string(struct buffer *b, const char *str)
{
	do
		add_word(b, *str);
	while (*str++);
}

static void put_word(struct buffer *b, unsigned int pos, unsigned int value)
{
	b->data[pos] = value;
	b->data[pos + 1] = value >> 8;
}

static struct buffer get_properties(void)
{
	static const char name[] = "DeviceInterfaceGUID";
	struct buffer b = { 0 };
	unsigned int size = 14 + 2 * sizeof(name) + 2 * sizeof(TEST_GUID);

	add_dword(&b, 10 + size);
	add_word(&b, 0x100);
	add_word(&b, 5);
	add_word(&b, 1);
	add_dword(&b, size);
	add_dword(&b, 1);	/* REG_SZ */
	add_word(&b, 2 * sizeof(name));
	add_string(&b, name);
	add_dword(&b, 2 * sizeof(TEST_GUID));
	add_string(&b, TEST_GUID);
	return b;
}

/* version 2.0 */
static void add_function(struct buffer *b, uint8_t interface, const char *guid)
{
	static const char name[] = "DeviceInterfaceGUIDs";
	unsigned int start = b->size, size = 2 * strlen(guid) + 4;

	add_word(b, 8);
	add_word(b, 2);		/* function subset */
	add_word(b, interface);
	add_word(b, 0);
	add_word(b, 20);
	add_word(b, 3);		/* compatible ID */
	add(b, "WINUSB\0\0\0\0\0\0\0\0\0\0", 16);
	add_word(b, 10 + 2 * sizeof(name) + size);
	add_word(b, 4);		/* registry property */
	add_word(b, 7);		/* REG_MULTI_SZ */
	add_word(b, 2 * sizeof(name));
	add_string(b, name);
	add_word(b, size);
	add_string(b, guid);
	add_word(b, 0);
	put_word(b, start + 6, b->size - start);
}

static struct buffer get_msos20(void)
{
	struct buffer b = { 0 };

	add_word(&b, 10);
	add_word(&b, 0);	/* the header */
	add_dword(&b, 0x06030000);
	add_word(&b, 0);
	add_word(&b, 8);
	add_word(&b, 1);	/* configuration subset */
	add_word(&b, 0);
	add_word(&b, 0);
	add_function(&b, 0, TEST_GUID);
	add_function(&b, 3, TEST_GUID_PAIR);
	put_word(&b, 8, b.size);
	put_word(&b, 16, b.size - 10);
	return b;
}

static struct buffer get_bos(void)
{
	static const uint8_t uuid[] = {
		0xdf, 0x60, 0xdd, 0xd8, 0x89, 0x45, 0xc7, 0x4c, 0x9c, 0xd2, 0x65, 0x9d, 0x9e, 0x64, 0x8a, 0x9f
	};
	struct buffer b = { 0 };

	add(&b, (uint8_t[]){ 5, USB_DT_BOS, WORD(33), 1, 28, USB_DT_DEVICE_CAPABILITY, 5, 0 }, 9);
	add(&b, uuid, 16);
	add_dword(&b, 0x06030000);
	add_word(&b, get_msos20().size);
	add(&b, (uint8_t[]){ VENDOR_CODE, 0 }, 2);
	return b;
}

static int get_descriptor(uint8_t type, uint8_t index, struct buffer *b)
{
	const char *str;

	switch (type) {
	case USB_DT_DEVICE:
		add(b, composite ? composite_desc : device_desc, sizeof(device_desc));
		return 0;
	case USB_DT_CONFIG:
	case USB_DT_OTHER_SPEED_CONFIG:
		if (index)
			break;
		if (composite)
			add(b, composite_config_desc, sizeof(composite_config_desc));
		else
			add(b, config_desc, sizeof(config_desc));
		b->data[1] = type;
		return 0;
	case USB_DT_DEVICE_QUALIFIER:
		add(b, qualifier, sizeof(qualifier));
		return 0;
	case USB_DT_BOS:
		if (!composite)
			break;
		*b = get_bos();
		return 0;
	case USB_DT_STRING:
		add_word(b, USB_DT_STRING << 8);
		if (!index)
			add_word(b, 0x409);
		else if (index == 0xee && !composite) {
			for (str = "MSFT100"; *str; str++)
				add_word(b, *str);
			add_word(b, VENDOR_CODE);
		} else if (index < sizeof(strings) / sizeof(strings[0])) {
			for (str = strings[index]; *str; str++)
				add_word(b, *str);
		} else
			break;
		b->data[0] = b->size;
		return 0;
	}
	return -EPIPE;
}

/* answers */

static void send_all(const void *data, size_t size)
{
	ssize_t ret;

	while (size) {
		ret = send(sock, data, size, MSG_NOSIGNAL);
		if (ret <= 0)
			exit(0);	/* unplugged */
		data = (const char *)data + ret;
		size -= ret;
	}
}

static void finish_urb(struct urb *urb, int status)
{
	struct header h = { htonl(RET_SUBMIT), urb->seqnum };
	unsigned int i, errors = 0;

	for (i = 0; i < urb->packets; i++)
		errors += !!urb->iso[i].status;
	h.submitted.status = htonl(status);
	h.submitted.length = htonl(urb->actual);
	h.submitted.packets = htonl(urb->packets);
	h.submitted.errors = htonl(errors);
	send_all(&h, sizeof(h));
	if (urb->in)
		send_all(urb->data, urb->actual);
	if (urb->packets)
		send_all(urb->iso, urb->packets * sizeof(*urb->iso));
	free(urb->iso);
	free(urb);
}

static void add_job(struct endpoint *ep, int type, const void *data, unsigned int size)
{
	struct job *job = calloc(1, sizeof(*job)), **p;

	job->type = type;
	job->size = size;
	if (data) {
		job->data = malloc(size + 1);
		memcpy(job->data, data, size);
	}
	for (p = &ep->jobs; *p; p = &(*p)->next);
	*p = job;
}

static void remove_job(struct endpoint *ep)
{
	struct job *job = ep->jobs;

	ep->jobs = job->next;
	free(job->data);
	free(job);
}

/* returns nonzero if the request has ended, and that needs a short packet unless the buffer is full */
static int fill_urb(struct endpoint *ep, struct urb *urb)
{
	unsigned int size, i;
	struct job *job;

	if (!urb->length)
		return 1;
	while ((job = ep->jobs)) {
		if (job->type == HALT) {
			ep->halted = 1;
			remove_job(ep);
			urb->status = -EPIPE;
			return 1;
		}
		size = job->size - job->done;
		if (size > PACKET_SIZE)
			size = PACKET_SIZE;
		if (size > urb->length - urb->actual) {
			urb->status = -EOVERFLOW;
			job->done += size;
		} else {
			for (i = 0; i < size; i++)
				urb->data[urb->actual++] = job->data ? job->data[job->done++] : (job->done++, ep->count++);
		}
		if (job->done == job->size)
			remove_job(ep);
		if (urb->status || size < PACKET_SIZE || urb->actual == urb->length)
			return 1;
	}
	return 0;
}

static void add_to_log(struct test_log *log, const uint8_t *data, unsigned int size)
{
	unsigned int i;

	log->total += size;
	for (i = 0; i < size; i++)
		log->sum = log->sum * 31 + data[i];
}

/* This is like a program that reads up to 64 KB at a time:  it gets something when its buffer is full or when
 * there is a short packet. */
static void log_transfer(struct urb *urb)
{
	unsigned int pos = 0, size;
	int end = urb->length % PACKET_SIZE || !urb->length || (urb->flags & FLAG_ZERO_PACKET);

	do {
		size = urb->length - pos;
		if (size > 65536 - transfer_size)
			size = 65536 - transfer_size;
		add_to_log(&bulk_log, urb->data + pos, size);
		transfer_size += size;
		pos += size;
		if (transfer_size == 65536 || (pos == urb->length && end)) {
			bulk_log.count++;
			bulk_log.last_size = transfer_size;
			transfer_size = 0;
		}
	} while (pos < urb->length);
}

static void do_isoch(struct endpoint *ep, struct urb *urb)
{
	unsigned int i, j, n, size, offset;

	for (i = 0; i < urb->packets; i++) {
		offset = ntohl(urb->iso[i].offset);
		size = ntohl(urb->iso[i].length);
		urb->iso[i].status = 0;
		n = ep->count++;
		if (!urb->in) {
			if (offset > urb->length || size > urb->length - offset)
				size = 0;
			add_to_log(&isoch_log, urb->data + offset, size);
			isoch_log.count++;
			isoch_log.last_size = size;
		} else if (ISOCH_IS_LOST(n)) {
			urb->iso[i].status = htonl(-EXDEV);
			size = 0;
		} else {
			if (size > ISOCH_LENGTH(n))
				size = ISOCH_LENGTH(n);
			if (size > urb->length - urb->actual)
				size = urb->length - urb->actual;
			for (j = 0; j < size; j++)
				urb->data[urb->actual + j] = j < 4 ? n >> 8 * j : n + j;
		}
		urb->iso[i].actual = htonl(size);
		urb->actual += size;
	}
}

/* control requests */

static struct buffer stored;

static void clear_queue(struct endpoint *ep)
{
	while (ep->jobs)
		remove_job(ep);
	ep->count = 0;
}

static int vendor_request(const struct usb_ctrlrequest *req, struct urb *urb, struct buffer *b)
{
	struct test_log *log = req->bRequest == REQUEST_ISOCH_LOG ? &isoch_log : &bulk_log;
	unsigned int i, size;

	if (req->bRequest == VENDOR_CODE) {
		if (composite && req->wIndex == 7)
			*b = get_msos20();
		else if (!composite && req->wIndex == 4)
			add(b, compat_id, sizeof(compat_id));
		else if (!composite && req->wIndex == 5)
			*b = get_properties();
		else
			return -EPIPE;
		return urb->in ? 0 : -EPIPE;
	}
	if ((req->bRequestType & USB_RECIP_MASK) != USB_RECIP_INTERFACE)
		return -EPIPE;

	switch (req->bRequest | (urb->in ? 0x100 : 0)) {
	case REQUEST_STORE:
		if (urb->length > sizeof(stored.data))
			return -EPIPE;
		stored.size = 0;
		add(&stored, urb->data, urb->length);
		return 0;
	case REQUEST_LOAD | 0x100:
		*b = stored;
		return 0;
	case REQUEST_ECHO | 0x100:
		if (req->wValue > sizeof(b->data))
			return -EPIPE;
		add(b, req, sizeof(*req));
		for (i = 8; i < req->wValue; i++)
			b->data[b->size++] = i;
		return 0;
	case REQUEST_LOG | 0x100:
	case REQUEST_ISOCH_LOG | 0x100:
		add(b, log, sizeof(*log));
		memset(log, 0, sizeof(*log));
		return 0;
	case REQUEST_SEND_BULK:
	case REQUEST_SEND_INTERRUPT:
	case REQUEST_HALT_BULK:
		if (urb->length != 4)
			return -EPIPE;
		memcpy(&size, urb->data, 4);
		add_job(get_ep(req->bRequest == REQUEST_SEND_INTERRUPT ? 0x83 : 0x82),
			req->bRequest == REQUEST_HALT_BULK ? HALT : SEND, NULL, size);
		return 0;
	case REQUEST_RESTART:
		clear_queue(get_ep(0x82));
		clear_queue(get_ep(0x83));
		return 0;
	case REQUEST_DELAY | 0x100:
		if (req->wLength > sizeof(b->data))
			return -EPIPE;
		urb->due = now() + req->wValue * 1000;
		b->size = req->wLength;
		memset(b->data, 0x5a, b->size);
		return 0;
	}
	return -EPIPE;
}

static int standard_request(const struct usb_ctrlrequest *req, struct buffer *b)
{
	struct endpoint *ep = get_ep(req->wIndex);

	switch (req->bRequest) {
	case USB_REQ_GET_DESCRIPTOR:
		return get_descriptor(req->wValue >> 8, req->wValue, b);
	case USB_REQ_GET_CONFIGURATION:
		add(b, &configuration, 1);
		return 0;
	case USB_REQ_SET_CONFIGURATION:
		configuration = req->wValue;
		memset(settings, 0, sizeof(settings));
		return 0;
	case USB_REQ_GET_INTERFACE:
		add(b, &settings[req->wIndex & 7], 1);
		return 0;
	case USB_REQ_SET_INTERFACE:
		if (req->wValue > (composite && req->wIndex == 1))
			return -EPIPE;
		settings[req->wIndex & 7] = req->wValue;
		return 0;
	case USB_REQ_GET_STATUS:
		add_word(b, (req->bRequestType & USB_RECIP_MASK) == USB_RECIP_ENDPOINT && ep->halted);
		return 0;
	case USB_REQ_CLEAR_FEATURE:
	case USB_REQ_SET_FEATURE:
		if ((req->bRequestType & USB_RECIP_MASK) != USB_RECIP_ENDPOINT || req->wValue != USB_ENDPOINT_HALT)
			return -EPIPE;
		ep->halted = req->bRequest == USB_REQ_SET_FEATURE;
		return 0;
	}
	return -EPIPE;
}

static void control_request(struct urb *urb)
{
	struct usb_ctrlrequest req;
	struct buffer b = { 0 };

	memcpy(&req, urb->setup, sizeof(req));
	if ((req.bRequestType & USB_TYPE_MASK) == USB_TYPE_VENDOR)
		urb->status = vendor_request(&req, urb, &b);
	else if ((req.bRequestType & USB_TYPE_MASK) == USB_TYPE_STANDARD)
		urb->status = standard_request(&req, &b);
	else
		urb->status = -EPIPE;
	if (urb->status)
		return;
	urb->actual = urb->length;
	if (!urb->in)
		return;
	if (urb->actual > b.size)
		urb->actual = b.size;
	memcpy(urb->data, b.data, urb->actual);
}

/* returns nonzero if the first request in the queue has ended */
static int handle_urb(struct endpoint *ep, struct urb *urb)
{
	unsigned int i;

	if (urb->due)
		return now() >= urb->due;
	if (ep == eps) {
		control_request(urb);
		return !urb->due;
	}
	if (ep->halted) {
		urb->status = -EPIPE;
		return 1;
	}

	switch (ep->type) {
	case NONE:
		urb->status = -EPIPE;
		return 1;
	case JOBS:
		return fill_urb(ep, urb);
	case LOG:
		log_transfer(urb);
		break;
	case SOURCE:
		for (i = 0; i < urb->length; i++)
			urb->data[i] = ep->count++;
		break;
	case SINK:
		break;
	case LOOP:
		add_job(get_ep((ep - eps) ^ 0x8f), SEND, urb->data, urb->length);
		break;
	case ISOCH:
		do_isoch(ep, urb);
		if (ep->next_time < now())
			ep->next_time = now();
		ep->next_time += urb->packets * 1000;
		urb->due = ep->next_time;
		return 0;
	}
	urb->actual = urb->length;
	return 1;
}

static void handle_urbs(void)
{
	struct urb *urb;
	unsigned int i;

	for (i = 0; i < 32; i++) {
		while ((urb = eps[i].urbs) && handle_urb(&eps[i], urb)) {
			eps[i].urbs = urb->next;
			finish_urb(urb, urb->status);
		}
	}
}

/* requests from the kernel */

static void receive(void *data, size_t size)
{
	if (size && recv(sock, data, size, MSG_WAITALL) != (ssize_t)size)
		exit(0);	/* unplugged */
}

static void submit(const struct header *h)
{
	uint32_t length = ntohl(h->submit.length), packets = ntohl(h->submit.packets), number = ntohl(h->ep);
	int in = !!h->direction;
	struct endpoint *ep = &eps[(number & 15) + (in && number ? 16 : 0)];
	struct urb *urb, **p;

	if (length > 16 << 20)
		exit(1);
	if (!(urb = calloc(1, sizeof(*urb) + length)))
		exit(1);
	urb->seqnum = h->seqnum;
	urb->flags = ntohl(h->submit.flags);
	urb->length = length;
	urb->in = in;
	memcpy(urb->setup, h->submit.setup, sizeof(urb->setup));
	if (!in)
		receive(urb->data, length);
	if (ep->type == ISOCH && packets <= 1024) {
		urb->packets = packets;
		urb->iso = calloc(packets, sizeof(*urb->iso));
		receive(urb->iso, packets * sizeof(*urb->iso));
	}
	for (p = &ep->urbs; *p; p = &(*p)->next);
	*p = urb;
}

static void unlink_urb(const struct header *h)
{
	struct header ret = { htonl(RET_UNLINK), h->seqnum };
	struct urb *urb, **p;
	unsigned int i;

	for (i = 0; i < 32; i++) {
		for (p = &eps[i].urbs; (urb = *p); p = &urb->next) {
			if (urb->seqnum != h->unlink_seqnum)
				continue;
			*p = urb->next;
			free(urb->iso);
			free(urb);
			ret.unlink_status = htonl(-ECONNRESET);
			goto done;
		}
	}
done:
	send_all(&ret, sizeof(ret));
}

static int write_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY), ret;

	if (fd < 0)
		return -1;
	ret = write(fd, text, strlen(text));
	close(fd);
	return ret < 0 ? -1 : 0;
}

/* the other end is libusb.c */
static int connect_to(const char *path, char command)
{
	struct sockaddr_un addr = { AF_UNIX };
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);

	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) || write(fd, &command, 1) != 1)
		die(path);
	return fd;
}

static void plug_in(void)
{
	const char *path = getenv("LSW_USBIP");
	int fds[2], size = 1 << 20;
	char buf[64];

	if (path) {
		sock = connect_to(path, 'a');
		return;
	}
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds))
		die("socketpair");
	setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
	setsockopt(fds[1], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
	sock = fds[0];
	/* port, socket, number of the device there, speed */
	snprintf(buf, sizeof(buf), "0 %d %d %d", fds[1], 1 << 16 | 2, USB_SPEED_HIGH);
	if (write_file(VHCI "attach", buf))
		die(VHCI "attach");
	close(fds[1]);
}

int main(int argc, char **argv)
{
	struct pollfd pfd = { .events = POLLIN };
	uint64_t due, time;
	struct header h;
	unsigned int i;
	int timeout;

	if (argc == 2 && !strcmp(argv[1], "stop") && getenv("LSW_USBIP"))
		return close(connect_to(getenv("LSW_USBIP"), 'd'));
	if (argc == 2 && !strcmp(argv[1], "stop"))
		return write_file(VHCI "detach", "0") ? 1 : 0;
	if (argc != 2 || (strcmp(argv[1], "single") && strcmp(argv[1], "composite"))) {
		fprintf(stderr, "usage: %s single|composite|stop\n", argv[0]);
		return 2;
	}
	composite = !strcmp(argv[1], "composite");
	get_ep(0x01)->type = LOG;
	get_ep(0x82)->type = get_ep(0x83)->type = JOBS;
	if (composite) {
		get_ep(0x04)->type = get_ep(0x06)->type = SINK;
		get_ep(0x84)->type = get_ep(0x86)->type = SOURCE;
		get_ep(0x05)->type = get_ep(0x85)->type = ISOCH;
		get_ep(0x07)->type = get_ep(0x08)->type = LOOP;
		get_ep(0x87)->type = get_ep(0x88)->type = JOBS;
	}

	plug_in();
	pfd.fd = sock;
	for (;;) {
		handle_urbs();
		for (i = due = 0; i < 32; i++)
			if (eps[i].urbs && eps[i].urbs->due && (!due || eps[i].urbs->due < due))
				due = eps[i].urbs->due;
		time = now();
		timeout = !due ? -1 : due <= time ? 0 : (int)((due - time + 999) / 1000);
		if (!poll(&pfd, 1, timeout))
			continue;
		receive(&h, sizeof(h));
		if (h.command == htonl(CMD_SUBMIT))
			submit(&h);
		else if (h.command == htonl(CMD_UNLINK))
			unlink_urb(&h);
		else
			return 1;
	}
}
