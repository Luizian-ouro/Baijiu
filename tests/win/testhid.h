/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What wdfhid.c and testhid.c say to each other. */
#ifndef TESTHID_H
#define TESTHID_H

#define TESTHID_VENDOR		0x1209	/* of pid.codes, whose first product is for tests */
#define TESTHID_PRODUCT		0x0001
#define TESTHID_VERSION_UM	0x0201	/* the driver's framework */
#define TESTHID_VERSION_KM	0x0101
#define TESTHID_STRING		5	/* an index that has a string */

#define TESTHID_REPORT_SIZE	8	/* input and output, without the id */
#define TESTHID_FEATURE_SIZE	16

/* the input report for IOCTL_HID_GET_INPUT_REPORT says what the last request with an output report was */
struct testhid_last {
	unsigned char function;		/* of the control code */
	unsigned char id;
	unsigned char size;
	unsigned char first, last;	/* bytes of the report, after the id */
	unsigned char unused[3];
};

#endif
