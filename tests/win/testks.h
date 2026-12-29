/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* what ks.c and testks.c have in common */
#define DRIVER		"lswtestks"
#define HARDWARE_ID	"Root\\LswTestCamera"
#define DEVICE_NAME	"LSW test camera"

/* the sizes of the camera's pictures */
#define MIN_WIDTH	32
#define MIN_HEIGHT	16
#define MAX_WIDTH	640
#define MAX_HEIGHT	480
#define STEP		16
#define FRAME_TIME	100000	/* 100 pictures in a second */

/* the range of its brightness */
#define MIN_BRIGHTNESS	-20
#define MAX_BRIGHTNESS	100
#define BRIGHTNESS_STEP	5
#define BRIGHTNESS	40

/* a set of properties, methods and events of our own */
#define TEST_SET	0x7d1f6a30, 0x54e2, 0x4c0b, 0xa1, 0x3e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x01
/* the format of the filter with two pins, bytes without a meaning, and its category */
#define BYTES_TYPE	0x7d1f6a30, 0x54e2, 0x4c0b, 0xa1, 0x3e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x02
#define INVERT_CATEGORY	0x7d1f6a30, 0x54e2, 0x4c0b, 0xa1, 0x3e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x03
#define NODE_TYPE	0x7d1f6a30, 0x54e2, 0x4c0b, 0xa1, 0x3e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x04
#define COMPONENT	0x7d1f6a30, 0x54e2, 0x4c0b, 0xa1, 0x3e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x05

enum test_property {
	TEST_STATS,	/* struct test_stats */
	TEST_MODE,	/* enum test_mode, for the next start */
	TEST_SELFTEST,	/* struct test_result */
	TEST_NODE,	/* a ULONG of the node */
};

enum test_method {
	TEST_ADD,	/* KSMETHOD with two numbers behind it, returns the sum */
};

enum test_event {
	TEST_STOPPED,	/* the pin has gone to the state STOP */
};

/* how the camera gets at its buffers */
enum test_mode {
	MODE_TIMEOUT,	/* clones with a timeout, which programs can cancel */
	MODE_LOCKED,	/* locked clones, which it finishes in a DPC */
	MODE_LEADING,	/* the leading edge, in a DPC */
	MODE_NEVER,	/* clones that it never finishes by itself */
};

struct test_stats {
	LONG filters, pins;		/* that are open now */
	LONG frames;			/* pictures, with those that nobody wanted */
	LONG cancelled;			/* clones */
	LONG clones;			/* that exist now */
	LONG starts, stops;		/* of the pin: to RUN, to STOP */
	LONG formats;			/* that it has been asked for */
	LONG removed;			/* the device has heard of its surprising removal */
};

struct test_result {
	LONG checks, failures;
	char failure[200];		/* the first one */
};

/* byte I of the picture N; its number is in the first four */
#define PICTURE_BYTE(n, i)	((unsigned char)((n) * 7 + (i) + (i) / 251))
