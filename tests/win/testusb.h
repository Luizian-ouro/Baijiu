/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What usbdrv.c and testusb.c have to agree about */
#ifndef TESTUSB_H
#define TESTUSB_H

#define TEST_GUID_DRIVER "{6b1f7ac5-53a8-4a0f-9d0e-5c1e0a7d9f31}"	/* the function driver's interface */

#define TESTUSB_CTL(n, method)	CTL_CODE(0x8b12, 0x800 + (n), method, FILE_ANY_ACCESS)

/* for the filter: \\.\LswUsbFilter */
#define FILTER_GET_STATE	TESTUSB_CTL(0, METHOD_BUFFERED)		/* returns struct filter_state */
#define FILTER_GET_LOG		TESTUSB_CTL(1, METHOD_BUFFERED)		/* returns struct urb_record[] and forgets them */
#define FILTER_SET_MODE		TESTUSB_CTL(2, METHOD_BUFFERED)		/* gets one of MODE_* */
#define FILTER_GET_REPORT	TESTUSB_CTL(3, METHOD_BUFFERED)		/* checks in the driver that have failed, as text */
#define FILTER_ECHO		TESTUSB_CTL(4, METHOD_BUFFERED)		/* ask the device for that many bytes */

enum {
	MODE_PASS,
	MODE_CHANGE,	/* the bits of what bulk pipes read are inverted */
	MODE_FAIL,	/* transfers of bulk pipes don't get to the device */
};

struct filter_state {
	ULONG root_hubs;	/* that there is a filter for */
	ULONG children;		/* devices behind the hubs with a filter now */
	ULONG attached, started, surprised, removed;	/* how often it has happened to them */
	ULONG pending;		/* URBs on their way */
	ULONG ports;		/* of the last root hub */
	ULONG bandwidth;	/* of its bus */
	WCHAR hub_name[128], controller_name[128];
};

struct urb_record {
	USHORT product;
	USHORT function;
	UCHAR endpoint;		/* 0 if it's not for a pipe */
	ULONG asked, done;	/* bytes, 0 if the function has no data */
	LONG status, usbd_status;
};
#define MAX_RECORDS 512

/* for the function driver; ReadFile and WriteFile use the bulk pipes */
#define USB_GET_INFO		TESTUSB_CTL(10, METHOD_BUFFERED)	/* returns struct usb_info */
#define USB_CONTROL_IN		TESTUSB_CTL(11, METHOD_OUT_DIRECT)	/* gets struct usb_control and a buffer */
#define USB_CONTROL_OUT		TESTUSB_CTL(12, METHOD_IN_DIRECT)
#define USB_READ_INTERRUPT	TESTUSB_CTL(13, METHOD_OUT_DIRECT)
#define USB_ABORT_READS		TESTUSB_CTL(14, METHOD_BUFFERED)	/* returns the number of reads that are left */
#define USB_RESET_IN_PIPE	TESTUSB_CTL(15, METHOD_BUFFERED)
#define USB_RESET_DEVICE	TESTUSB_CTL(16, METHOD_BUFFERED)
#define USB_CONFIGURE		TESTUSB_CTL(17, METHOD_BUFFERED)	/* gets a ULONG, whether there shall be a configuration */

struct usb_control {
	UCHAR type, request;	/* type is 0x40 to 0x43 */
	USHORT value, index;
	ULONG timeout;		/* ms, or 0 */
};

struct usb_info {
	USHORT vendor, product, version;
	UCHAR configurations, interfaces, pipes;
	UCHAR endpoints[8];
	USHORT packet_sizes[8];
	UCHAR types[8];
	ULONG config_size;
	ULONG usbdi_version, port_status, hubs, address;
	UCHAR high_speed;	/* what the interface of the bus says */
	ULONG first_frame, second_frame;	/* 20 ms later */
	WCHAR serial[32];
};

#endif
