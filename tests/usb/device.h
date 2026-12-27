/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What device.c and tests/win/usb.c have to agree about */
#ifndef LSW_USB_DEVICE_H
#define LSW_USB_DEVICE_H

#define TEST_VID           0x1209	/* these are for tests, see https://pid.codes/1209/0001/ */
#define TEST_PID_SINGLE    0x0001
#define TEST_PID_COMPOSITE 0x0002
#define TEST_SERIAL        "LSW0001"
#define TEST_GUID          "{6b1f7ac5-53a8-4a0f-9d0e-5c1e0a7d9f21}"	/* the interface with the requests */
#define TEST_GUID_PAIR     "{6b1f7ac5-53a8-4a0f-9d0e-5c1e0a7d9f23}"	/* the function with two interfaces */

/* vendor requests for an interface */
enum {
	REQUEST_STORE = 1,		/* keep some data */
	REQUEST_LOAD,			/* return them */
	REQUEST_ECHO,			/* returns wValue bytes that begin with the request itself */
	REQUEST_LOG,			/* returns struct test_log for the bulk pipe and clears it */
	REQUEST_ISOCH_LOG,		/* the same for packets of the isochronous pipe */
	REQUEST_SEND_BULK,		/* send that many bytes (32 bits) as one transfer to the host */
	REQUEST_SEND_INTERRUPT,
	REQUEST_HALT_BULK,		/* the pipe stalls after what is in the queue */
	REQUEST_RESTART,		/* forget the queues, the data start at 0 again */
	REQUEST_DELAY,			/* answers after wValue ms */
};

/* transfers from the host that have ended */
struct test_log {
	unsigned int count, total, last_size, sum;
};

/* The interface with settings: each packet of the isochronous pipe begins with its number.  Some of them
 * are short, and some get lost. */
#define ISOCH_SIZE		1024	/* two transactions */
#define ISOCH_LENGTH(n)		(ISOCH_SIZE - (n) % 5 * 100)
#define ISOCH_IS_LOST(n)	((n) % 7 == 3)

#endif
