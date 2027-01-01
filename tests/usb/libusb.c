// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A libusb with nothing but the device of device.c, for tests on machines without vhci-hcd or without the
 * right to use it:
 *
 *   LSW_USBIP=/tmp/usbip LD_PRELOAD=.../libusb-1.0.so.0 LSW_USB_DEVICE=.../usb_device lsw usb64.exe
 *
 * LSW_USBIP is a socket.  The device connects to it, says 'a', and speaks the USB/IP protocol from then on,
 * as it does with the kernel.  'd' pulls it out.  There is a root hub, too, and the files of sysfs that
 * wineusb.sys wants to read.  Only what wineusb.sys uses is here.
 *
 * LSW_USB_ROOT_DESCRIPTORS=large makes the root hub's descriptors larger than the 512 bytes that
 * wineusb.sys reads first, as those of a device with many interfaces are; see spin.sh.  A test
 * that must not pass without the device writes the name of a file to LSW_USB_EVIDENCE, and every
 * read of descriptors into a buffer larger than 512 bytes is a line of it: the driver has to ask
 * again with room for them, or nothing is exercised.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libusb-1.0/libusb.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))
#define SYSFS "/sys/bus/usb/devices/"

enum { CMD_SUBMIT = 1, CMD_UNLINK, RET_SUBMIT, RET_UNLINK };

/* see device.c */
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

struct libusb_device {
	int refs, sock, gone;
	uint8_t address, port, config;
	uint8_t descriptors[4096];
	unsigned int descriptors_size;
	char strings[4][128];
	pthread_mutex_t send_mutex;
};

struct libusb_device_handle {
	libusb_device *device;
};

/* in front of struct libusb_transfer */
struct urb {
	struct urb *next;
	uint32_t seqnum, unlink_seqnum;
	uint64_t deadline;
	int timed_out, done;
	libusb_device *device;
	struct libusb_transfer transfer;
};

struct event {
	struct event *next;
	libusb_device *device;
	libusb_hotplug_event type;
};

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;	/* for all below */
static pthread_cond_t cond;		/* something for the thread that handles the events */
static pthread_cond_t sync_cond;	/* a request of this library has ended */
static struct urb *pending, *completed;
static struct event *events;
static uint32_t last_seqnum;
static int interrupted, listener = -1;
static uint8_t last_address = 1;
static libusb_hotplug_callback_fn hotplug_cb;
static void *hotplug_data;
static libusb_device *current;

static libusb_device root_hub = {
	.refs = 1, .sock = -1, .address = 1, .config = 1, .descriptors_size = 18 + 25,
	.descriptors = {
		18, 1, 0x00, 0x02, 9, 0, 1, 64, 0x6b, 0x1d, 0x02, 0x00, 0x00, 0x06, 3, 2, 1, 1,
		9, 2, 25, 0, 1, 1, 0, 0xe0, 0,
		9, 4, 0, 0, 1, 9, 0, 0, 0,
		7, 5, 0x81, 3, 4, 0, 12
	},
	.strings = { "", "Linux vhci_hcd", "USB/IP Virtual Host Controller", "lsw" },
	.send_mutex = PTHREAD_MUTEX_INITIALIZER,
};

/*
 * Devices can have more descriptors than the 512 bytes that wineusb.sys reads first, as a camera
 * with many interfaces does.  LSW_USB_ROOT_DESCRIPTORS=large gives the root hub such a set: 64
 * interfaces of 9 bytes, 585 bytes of configuration.  The driver of the bus must ask again with a
 * larger buffer, and must not ask again and again with the same one.
 */
#define LARGE_INTERFACES 64

static void make_root_descriptors_large(void)
{
	uint8_t *config = root_hub.descriptors + 18, *interface;
	const char *value = getenv("LSW_USB_ROOT_DESCRIPTORS");
	unsigned int i, size = 9 + 9 * LARGE_INTERFACES;

	if (!value || strcmp(value, "large"))
		return;
	root_hub.descriptors_size = 18 + size;
	config[2] = size;
	config[3] = size >> 8;
	config[4] = LARGE_INTERFACES;	/* bNumInterfaces */
	memset(config + 9, 0, size - 9);
	for (i = 0; i < LARGE_INTERFACES; i++) {
		interface = config + 9 + 9 * i;
		interface[0] = 9;	/* bLength */
		interface[1] = 4;	/* USB_INTERFACE_DESCRIPTOR_TYPE */
		interface[2] = i;	/* bInterfaceNumber */
		if (!i)
			interface[5] = 9;	/* the class of a hub */
	}
}

static uint64_t now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000ull + ts.tv_nsec / 1000000;
}

static struct urb *get_urb(struct libusb_transfer *transfer)
{
	return (struct urb *)((char *)transfer - offsetof(struct urb, transfer));
}

static int receive(int sock, void *data, size_t size)
{
	return !size || recv(sock, data, size, MSG_WAITALL) == (ssize_t)size;
}

static int send_all(int sock, const void *data, size_t size)
{
	ssize_t ret;

	while (size) {
		ret = send(sock, data, size, MSG_NOSIGNAL);
		if (ret <= 0)
			return 0;
		data = (const char *)data + ret;
		size -= ret;
	}
	return 1;
}

/* threads of this library mustn't get the signals of Wine */
static void start_thread(void *(*func)(void *), void *arg)
{
	sigset_t all, old;
	pthread_t thread;

	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	if (!pthread_create(&thread, NULL, func, arg))
		pthread_detach(thread);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static void add_event(libusb_device *device, libusb_hotplug_event type)
{
	struct event *event = calloc(1, sizeof(*event)), **p;

	event->device = libusb_ref_device(device);
	event->type = type;
	for (p = &events; *p; p = &(*p)->next);
	*p = event;
	pthread_cond_broadcast(&cond);
}

static void remove_urb(struct urb *urb)
{
	struct urb **p;

	for (p = &pending; *p && *p != urb; p = &(*p)->next);
	if (*p)
		*p = urb->next;
	urb->next = NULL;
}

static void complete(struct urb *urb, enum libusb_transfer_status status)
{
	struct urb **p;

	remove_urb(urb);
	if (status == LIBUSB_TRANSFER_CANCELLED && urb->timed_out)
		status = LIBUSB_TRANSFER_TIMED_OUT;
	urb->transfer.status = status;
	urb->done = 1;
	if (!urb->transfer.callback) {
		pthread_cond_broadcast(&sync_cond);
		return;
	}
	for (p = &completed; *p; p = &(*p)->next);
	*p = urb;
	pthread_cond_broadcast(&cond);
}

static enum libusb_transfer_status get_status(int error)
{
	switch (error) {
	case 0:			return LIBUSB_TRANSFER_COMPLETED;
	case -EPIPE:		return LIBUSB_TRANSFER_STALL;
	case -EOVERFLOW:	return LIBUSB_TRANSFER_OVERFLOW;
	case -ENOENT:
	case -ECONNRESET:	return LIBUSB_TRANSFER_CANCELLED;
	case -ENODEV:
	case -ESHUTDOWN:	return LIBUSB_TRANSFER_NO_DEVICE;
	default:		return LIBUSB_TRANSFER_ERROR;
	}
}

static int submitted(libusb_device *device, struct urb *urb, const struct header *h)
{
	struct libusb_transfer *t = &urb->transfer;
	unsigned int i, offset, pos, actual = ntohl(h->submitted.length), packets = ntohl(h->submitted.packets);
	int in = t->endpoint & 0x80, control = t->type == LIBUSB_TRANSFER_TYPE_CONTROL;
	uint8_t *data = t->buffer + (control ? 8 : 0), *copy;
	struct iso_packet *iso;

	if (control)
		in = t->buffer[0] & 0x80;
	if (actual > (unsigned int)t->length || packets > (unsigned int)t->num_iso_packets)
		return 0;
	if (!packets) {
		if (in && !receive(device->sock, data, actual))
			return 0;
	} else {
		/* the data come without the gaps */
		copy = malloc(actual + 1);
		iso = calloc(packets, sizeof(*iso));
		if ((in && !receive(device->sock, copy, actual)) || !receive(device->sock, iso, packets * sizeof(*iso)))
			return 0;
		for (i = offset = pos = 0; i < packets; i++) {
			unsigned int size = ntohl(iso[i].actual);

			if (size > t->iso_packet_desc[i].length || size > actual - pos)
				return 0;
			if (in)
				memcpy(data + offset, copy + pos, size);
			t->iso_packet_desc[i].actual_length = size;
			t->iso_packet_desc[i].status = get_status(ntohl(iso[i].status));
			offset += t->iso_packet_desc[i].length;
			pos += size;
		}
		free(copy);
		free(iso);
	}
	t->actual_length = actual;
	pthread_mutex_lock(&mutex);
	complete(urb, get_status(ntohl(h->submitted.status)));
	pthread_mutex_unlock(&mutex);
	return 1;
}

static void *read_answers(void *arg)
{
	libusb_device *device = arg;
	struct header h;
	struct urb *urb;

	while (receive(device->sock, &h, sizeof(h))) {
		pthread_mutex_lock(&mutex);
		for (urb = pending; urb; urb = urb->next)
			if (urb->device == device &&
			    (h.command == htonl(RET_SUBMIT) ? urb->seqnum : urb->unlink_seqnum) == ntohl(h.seqnum))
				break;
		if (urb && h.command == htonl(RET_UNLINK) && h.unlink_status)
			complete(urb, LIBUSB_TRANSFER_CANCELLED);
		pthread_mutex_unlock(&mutex);
		if (h.command == htonl(RET_SUBMIT) && (!urb || !submitted(device, urb, &h)))
			break;
	}

	pthread_mutex_lock(&mutex);
	device->gone = 1;
	shutdown(device->sock, SHUT_RDWR);
	for (;;) {
		for (urb = pending; urb && urb->device != device; urb = urb->next);
		if (!urb)
			break;
		complete(urb, LIBUSB_TRANSFER_NO_DEVICE);
	}
	if (current == device) {
		current = NULL;
		add_event(device, LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT);
	}
	pthread_mutex_unlock(&mutex);
	libusb_unref_device(device);
	return NULL;
}

static int submit(struct urb *urb)
{
	struct libusb_transfer *t = &urb->transfer;
	libusb_device *device = urb->device;
	int in = !!(t->endpoint & 0x80), length = t->length, i, ret;
	struct header h = { htonl(CMD_SUBMIT) };
	uint8_t *data = t->buffer;
	struct iso_packet *iso;
	uint32_t offset;

	if (t->type == LIBUSB_TRANSFER_TYPE_CONTROL) {
		if (length < 8)
			return LIBUSB_ERROR_INVALID_PARAM;
		memcpy(h.submit.setup, data, 8);
		in = !!(data[0] & 0x80);
		data += 8;
		length -= 8;
	}
	urb->timed_out = urb->done = 0;
	urb->unlink_seqnum = 0;
	urb->deadline = t->timeout ? now() + t->timeout : 0;
	t->actual_length = 0;

	pthread_mutex_lock(&device->send_mutex);
	pthread_mutex_lock(&mutex);
	if (device->gone || device->sock == -1) {
		pthread_mutex_unlock(&mutex);
		pthread_mutex_unlock(&device->send_mutex);
		return LIBUSB_ERROR_NO_DEVICE;
	}
	urb->seqnum = ++last_seqnum;
	urb->next = pending;
	pending = urb;
	pthread_cond_broadcast(&cond);	/* for the timeout */
	pthread_mutex_unlock(&mutex);

	h.seqnum = htonl(urb->seqnum);
	h.direction = htonl(in);
	h.ep = htonl(t->endpoint & 15);
	h.submit.flags = htonl(t->flags & LIBUSB_TRANSFER_ADD_ZERO_PACKET ? FLAG_ZERO_PACKET : 0);
	h.submit.length = htonl(length);
	h.submit.packets = htonl(t->num_iso_packets);
	ret = send_all(device->sock, &h, sizeof(h)) && (in || send_all(device->sock, data, length));
	if (ret && t->num_iso_packets) {
		iso = calloc(t->num_iso_packets, sizeof(*iso));
		for (i = offset = 0; i < t->num_iso_packets; i++) {
			iso[i].offset = htonl(offset);
			iso[i].length = htonl(t->iso_packet_desc[i].length);
			offset += t->iso_packet_desc[i].length;
		}
		send_all(device->sock, iso, t->num_iso_packets * sizeof(*iso));
		free(iso);
	}
	/* if this has failed, the other thread finds that out, too */
	pthread_mutex_unlock(&device->send_mutex);
	return 0;
}

/* called with the mutex held, returns without it */
static int unlink_urb(struct urb *urb)
{
	libusb_device *device = urb->device;
	struct header h = { htonl(CMD_UNLINK) };

	if (urb->done || urb->unlink_seqnum) {
		pthread_mutex_unlock(&mutex);
		return LIBUSB_ERROR_NOT_FOUND;
	}
	urb->unlink_seqnum = ++last_seqnum;
	h.seqnum = htonl(urb->unlink_seqnum);
	h.unlink_seqnum = htonl(urb->seqnum);
	libusb_ref_device(device);
	pthread_mutex_unlock(&mutex);

	pthread_mutex_lock(&device->send_mutex);
	send_all(device->sock, &h, sizeof(h));
	pthread_mutex_unlock(&device->send_mutex);
	libusb_unref_device(device);
	return 0;
}

/* returns the size or a negative error */
static int control(libusb_device *device, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
		   void *data, uint16_t size)
{
	uint8_t buffer[8 + 4096] = { type, request, value, value >> 8, index, index >> 8, size, size >> 8 };
	struct urb urb = { .device = device };

	urb.transfer.type = LIBUSB_TRANSFER_TYPE_CONTROL;
	urb.transfer.buffer = buffer;
	urb.transfer.length = 8 + size;
	if (submit(&urb))
		return LIBUSB_ERROR_NO_DEVICE;
	pthread_mutex_lock(&mutex);
	while (!urb.done)
		pthread_cond_wait(&sync_cond, &mutex);
	pthread_mutex_unlock(&mutex);
	if (urb.transfer.status == LIBUSB_TRANSFER_NO_DEVICE)
		return LIBUSB_ERROR_NO_DEVICE;
	if (urb.transfer.status)
		return LIBUSB_ERROR_PIPE;
	if (type & 0x80)
		memcpy(data, buffer + 8, urb.transfer.actual_length);
	return urb.transfer.actual_length;
}

static void attach(int sock)
{
	libusb_device *device = calloc(1, sizeof(*device));
	uint8_t buffer[256];
	int i, j, size;

	device->refs = 2;	/* one is for the thread */
	device->sock = sock;
	device->port = 1;
	device->address = ++last_address;
	pthread_mutex_init(&device->send_mutex, NULL);
	start_thread(read_answers, device);

	/* what the kernel does */
	size = control(device, 0x80, 6, 1 << 8, 0, device->descriptors, 18);
	if (size == 18 && (size = control(device, 0x80, 6, 2 << 8, 0, device->descriptors + 18, 4000)) > 0) {
		device->descriptors_size = 18 + size;
		for (i = 1; i < 4; i++) {
			size = control(device, 0x80, 6, 3 << 8 | device->descriptors[13 + i], 0x409, buffer, 255);
			for (j = 2; j < size; j += 2)
				device->strings[i][j / 2 - 1] = buffer[j];
		}
		device->config = device->descriptors[18 + 5];
		control(device, 0, 9, device->config, 0, NULL, 0);
		pthread_mutex_lock(&mutex);
		if (!device->gone && !current) {
			current = libusb_ref_device(device);
			add_event(device, LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED);
		}
		pthread_mutex_unlock(&mutex);
	}
	libusb_unref_device(device);
}

static void *accept_devices(void *arg)
{
	char command;
	int sock;

	(void)arg;
	while ((sock = accept4(listener, NULL, NULL, SOCK_CLOEXEC)) != -1) {
		command = 0;
		receive(sock, &command, 1);
		if (command == 'a') {
			attach(sock);
			continue;
		}
		pthread_mutex_lock(&mutex);
		if (command == 'd' && current)
			shutdown(current->sock, SHUT_RDWR);
		pthread_mutex_unlock(&mutex);
		close(sock);
	}
	return NULL;
}

/* the functions of libusb */

EXPORT int libusb_init(libusb_context **ctx)
{
	struct sockaddr_un addr = { AF_UNIX };
	const char *path = getenv("LSW_USBIP");
	pthread_condattr_t attr;

	(void)ctx;
	if (!path || strlen(path) >= sizeof(addr.sun_path))
		return LIBUSB_ERROR_NOT_SUPPORTED;
	make_root_descriptors_large();
	strcpy(addr.sun_path, path);
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&cond, &attr);
	pthread_cond_init(&sync_cond, NULL);
	listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	unlink(path);
	if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) || listen(listener, 5))
		return LIBUSB_ERROR_IO;
	start_thread(accept_devices, NULL);
	return 0;
}

EXPORT void libusb_exit(libusb_context *ctx)
{
	(void)ctx;
	shutdown(listener, SHUT_RDWR);
	unlink(getenv("LSW_USBIP"));
}

EXPORT int libusb_hotplug_register_callback(libusb_context *ctx, int mask, int flags, int vendor, int product,
					    int class, libusb_hotplug_callback_fn cb, void *data,
					    libusb_hotplug_callback_handle *handle)
{
	(void)ctx, (void)mask, (void)flags, (void)vendor, (void)product, (void)class;
	hotplug_cb = cb;
	hotplug_data = data;
	*handle = 1;
	cb(NULL, &root_hub, LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED, data);
	return 0;
}

EXPORT void libusb_hotplug_deregister_callback(libusb_context *ctx, libusb_hotplug_callback_handle handle)
{
	(void)ctx, (void)handle;
	pthread_mutex_lock(&mutex);
	hotplug_cb = NULL;
	pthread_mutex_unlock(&mutex);
}

EXPORT void libusb_interrupt_event_handler(libusb_context *ctx)
{
	(void)ctx;
	pthread_mutex_lock(&mutex);
	interrupted = 1;
	pthread_cond_broadcast(&cond);
	pthread_mutex_unlock(&mutex);
}

EXPORT int libusb_handle_events_timeout(libusb_context *ctx, struct timeval *tv)
{
	uint64_t end = now() + tv->tv_sec * 1000ull + tv->tv_usec / 1000, due, time;
	libusb_hotplug_callback_fn cb;
	struct event *event;
	struct timespec ts;
	struct urb *urb;

	(void)ctx;
	pthread_mutex_lock(&mutex);
	while (!interrupted && !completed && !events) {
		time = now();
		due = end;
		for (urb = pending; urb; urb = urb->next) {
			if (!urb->deadline || urb->unlink_seqnum)
				continue;
			if (urb->deadline <= time)
				break;
			if (urb->deadline < due)
				due = urb->deadline;
		}
		if (urb) {
			urb->timed_out = 1;
			unlink_urb(urb);
			pthread_mutex_lock(&mutex);
			continue;
		}
		if (time >= end)
			break;
		ts.tv_sec = due / 1000;
		ts.tv_nsec = due % 1000 * 1000000;
		pthread_cond_timedwait(&cond, &mutex, &ts);
	}
	interrupted = 0;
	while ((urb = completed)) {
		completed = urb->next;
		pthread_mutex_unlock(&mutex);
		urb->transfer.callback(&urb->transfer);
		pthread_mutex_lock(&mutex);
	}
	while ((event = events)) {
		events = event->next;
		cb = hotplug_cb;
		pthread_mutex_unlock(&mutex);
		if (cb)
			cb(NULL, event->device, event->type, hotplug_data);
		libusb_unref_device(event->device);
		if (event->type == LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT)
			libusb_unref_device(event->device);	/* the one of "current" */
		free(event);
		pthread_mutex_lock(&mutex);
	}
	pthread_mutex_unlock(&mutex);
	return 0;
}

EXPORT libusb_device *libusb_ref_device(libusb_device *device)
{
	__atomic_add_fetch(&device->refs, 1, __ATOMIC_SEQ_CST);
	return device;
}

EXPORT void libusb_unref_device(libusb_device *device)
{
	if (__atomic_sub_fetch(&device->refs, 1, __ATOMIC_SEQ_CST))
		return;
	close(device->sock);
	free(device);
}

EXPORT uint8_t libusb_get_bus_number(libusb_device *device)
{
	(void)device;
	return 1;
}

EXPORT uint8_t libusb_get_device_address(libusb_device *device)
{
	return device->address;
}

EXPORT int libusb_get_device_speed(libusb_device *device)
{
	(void)device;
	return LIBUSB_SPEED_HIGH;
}

EXPORT int libusb_get_port_numbers(libusb_device *device, uint8_t *ports, int count)
{
	if (!device->port || count < 1)
		return 0;
	ports[0] = device->port;
	return 1;
}

EXPORT int libusb_open(libusb_device *device, libusb_device_handle **handle)
{
	if (device->gone)
		return LIBUSB_ERROR_NO_DEVICE;
	*handle = calloc(1, sizeof(**handle));
	(*handle)->device = libusb_ref_device(device);
	return 0;
}

EXPORT void libusb_close(libusb_device_handle *handle)
{
	libusb_unref_device(handle->device);
	free(handle);
}

EXPORT int libusb_set_auto_detach_kernel_driver(libusb_device_handle *handle, int enable)
{
	(void)handle, (void)enable;
	return 0;
}

EXPORT int libusb_detach_kernel_driver(libusb_device_handle *handle, int interface)
{
	(void)handle, (void)interface;
	return LIBUSB_ERROR_NOT_FOUND;
}

EXPORT int libusb_claim_interface(libusb_device_handle *handle, int interface)
{
	(void)interface;
	return handle->device->gone ? LIBUSB_ERROR_NO_DEVICE : 0;
}

EXPORT int libusb_release_interface(libusb_device_handle *handle, int interface)
{
	return control(handle->device, 1, 11, 0, interface, NULL, 0) < 0 ? LIBUSB_ERROR_NO_DEVICE : 0;
}

EXPORT int libusb_get_configuration(libusb_device_handle *handle, int *config)
{
	*config = handle->device->config;
	return handle->device->gone ? LIBUSB_ERROR_NO_DEVICE : 0;
}

EXPORT int libusb_set_configuration(libusb_device_handle *handle, int config)
{
	int ret = control(handle->device, 0, 9, config < 0 ? 0 : config, 0, NULL, 0);

	if (ret >= 0)
		handle->device->config = config < 0 ? 0 : config;
	return ret < 0 ? ret : 0;
}

EXPORT int libusb_set_interface_alt_setting(libusb_device_handle *handle, int interface, int setting)
{
	int ret = control(handle->device, 1, 11, setting, interface, NULL, 0);

	return ret < 0 ? ret : 0;
}

EXPORT int libusb_clear_halt(libusb_device_handle *handle, unsigned char endpoint)
{
	int ret = control(handle->device, 2, 1, 0, endpoint, NULL, 0);

	return ret < 0 ? ret : 0;
}

EXPORT int libusb_reset_device(libusb_device_handle *handle)
{
	return libusb_set_configuration(handle, handle->device->config);
}

EXPORT struct libusb_transfer *libusb_alloc_transfer(int packets)
{
	struct urb *urb = calloc(1, sizeof(*urb) + packets * sizeof(struct libusb_iso_packet_descriptor));

	return urb ? &urb->transfer : NULL;
}

EXPORT void libusb_free_transfer(struct libusb_transfer *transfer)
{
	struct urb *urb = get_urb(transfer);

	if (urb->device)
		libusb_unref_device(urb->device);
	free(urb);
}

EXPORT int libusb_submit_transfer(struct libusb_transfer *transfer)
{
	struct urb *urb = get_urb(transfer);

	if (!urb->device)
		urb->device = libusb_ref_device(transfer->dev_handle->device);
	return submit(urb);
}

EXPORT int libusb_cancel_transfer(struct libusb_transfer *transfer)
{
	pthread_mutex_lock(&mutex);
	return unlink_urb(get_urb(transfer));
}

EXPORT const char *libusb_strerror(int error)
{
	static __thread char text[20];

	snprintf(text, sizeof(text), "error %d", error);
	return text;
}

/* sysfs */

/*
 * What the driver read into a buffer larger than the 512 bytes that it gives first, which is
 * what a device whose descriptors do not fit makes it do.  A buffer that is too small is read
 * from, but is not evidence: the driver of a bus may stop there.
 */
#define DESCRIPTOR_FDS 16
static pthread_mutex_t evidence_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct {
	int fd;
	dev_t dev;
	ino_t ino;
} descriptor_fds[DESCRIPTOR_FDS] = {
	[0 ... DESCRIPTOR_FDS - 1] = { .fd = -1 },
};

static void descriptor_fd_add(int fd)
{
	struct stat st;
	unsigned int i;
	int slot = -1;

	if (fd < 0 || fstat(fd, &st) || !st.st_ino)
		return;
	pthread_mutex_lock(&evidence_mutex);
	for (i = 0; i < DESCRIPTOR_FDS; i++) {
		if (descriptor_fds[i].fd == fd) {
			slot = i;
			break;
		}
		if (slot == -1 && descriptor_fds[i].fd == -1)
			slot = i;
	}
	if (slot != -1) {
		descriptor_fds[slot].fd = fd;
		descriptor_fds[slot].dev = st.st_dev;
		descriptor_fds[slot].ino = st.st_ino;
	}
	pthread_mutex_unlock(&evidence_mutex);
}

static void descriptor_fd_remove(int fd)
{
	unsigned int i;

	if (fd < 0)
		return;
	pthread_mutex_lock(&evidence_mutex);
	for (i = 0; i < DESCRIPTOR_FDS; i++)
		if (descriptor_fds[i].fd >= 0 && descriptor_fds[i].fd == fd) {
			descriptor_fds[i].fd = -1;
			descriptor_fds[i].dev = 0;
			descriptor_fds[i].ino = 0;
		}
	pthread_mutex_unlock(&evidence_mutex);
}

static int descriptor_fd_has(int fd)
{
	struct stat st;
	unsigned int i;
	int found = 0;

	if (fd < 0 || fstat(fd, &st) || !st.st_ino)
		return 0;
	pthread_mutex_lock(&evidence_mutex);
	for (i = 0; i < DESCRIPTOR_FDS; i++)
		if (descriptor_fds[i].fd >= 0 && descriptor_fds[i].fd == fd &&
		    descriptor_fds[i].dev == st.st_dev && descriptor_fds[i].ino == st.st_ino)
			found = 1;
	pthread_mutex_unlock(&evidence_mutex);
	return found;
}

/* the line that spin.sh reads; it says how much was served and how much room was given */
static void served_descriptors(unsigned int size, ssize_t served)
{
	const char *path = getenv("LSW_USB_EVIDENCE");
	char text[128];
	int fd, len;

	if (!path || !*path)
		return;
	len = snprintf(text, sizeof(text), "descriptors read %zd bytes into %u bytes\n", served, size);
	if (len <= 0 || (fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644)) == -1)
		return;
	(void)!write(fd, text, len);
	close(fd);
}

static int open_attribute(const char *path)
{
	static const char *const names[] = { "", "manufacturer", "product", "serial" };
	libusb_device *device = NULL;
	const char *name;
	char text[128] = "";
	int fd, i;

	if (!(name = strchr(path, '/')))
		return -1;
	if (!strncmp(path, "usb1/", 5))
		device = libusb_ref_device(&root_hub);
	pthread_mutex_lock(&mutex);
	if (!strncmp(path, "1-1/", 4) && current)
		device = libusb_ref_device(current);
	pthread_mutex_unlock(&mutex);
	if (!device)
		return -1;
	name++;
	if (!strcmp(name, "bConfigurationValue"))
		sprintf(text, "%u\n", device->config);
	else if (!strcmp(name, "maxchild"))
		sprintf(text, "%u\n", device == &root_hub ? 8 : 0);
	for (i = 1; i < 4; i++)
		if (!strcmp(name, names[i]) && device->strings[i][0])
			sprintf(text, "%s\n", device->strings[i]);
	fd = -1;
	if ((text[0] || !strcmp(name, "descriptors")) && (fd = memfd_create("sysfs", MFD_CLOEXEC)) != -1) {
		if (text[0]) {
			(void)!write(fd, text, strlen(text));
		} else {
			(void)!write(fd, device->descriptors, device->descriptors_size);
			descriptor_fd_add(fd);
		}
		lseek(fd, 0, SEEK_SET);
	}
	libusb_unref_device(device);
	return fd;
}

#define OPEN(name) \
EXPORT int name(const char *path, int flags, ...) \
{ \
	static int (*next)(const char *, int, ...); \
	mode_t mode; \
	va_list args; \
	int fd; \
	\
	va_start(args, flags); \
	mode = va_arg(args, mode_t); \
	va_end(args); \
	if (!strncmp(path, SYSFS, strlen(SYSFS))) { \
		if ((fd = open_attribute(path + strlen(SYSFS))) == -1) \
			errno = ENOENT; \
		return fd; \
	} \
	if (!next) \
		next = dlsym(RTLD_NEXT, #name); \
	return next(path, flags, mode); \
}
OPEN(open)
OPEN(open64)

/* the driver reads the descriptors that open_attribute serves through these two */
EXPORT ssize_t read(int fd, void *buffer, size_t size)
{
	static ssize_t (*next)(int, void *, size_t);
	ssize_t ret;
	int watched = size > 512 && descriptor_fd_has(fd);

	if (!next)
		next = dlsym(RTLD_NEXT, "read");
	ret = next(fd, buffer, size);
	if (watched && ret > 0)
		served_descriptors(size, ret);
	return ret;
}

EXPORT int close(int fd)
{
	static int (*next)(int);

	descriptor_fd_remove(fd);
	if (!next)
		next = dlsym(RTLD_NEXT, "close");
	return next(fd);
}
