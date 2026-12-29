/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Interface of testinput.sys, a filter of keyboards and mice, for inputfilter.c. */
#ifndef TESTINPUT_H
#define TESTINPUT_H

#define INPUT_IOCTL(n) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_INPUT_GET_STATE INPUT_IOCTL(0)	/* struct input_state */
#define IOCTL_INPUT_SET_MODE INPUT_IOCTL(1)	/* struct input_modes, also clears the state */
#define IOCTL_INPUT_ADD_KEYS INPUT_IOCTL(2)	/* packets */
#define IOCTL_INPUT_ADD_MOUSE INPUT_IOCTL(3)	/* packets */
#define IOCTL_INPUT_ATTACH INPUT_IOCTL(4)	/* ULONG: get above the class device, or away from there */
#define IOCTL_INPUT_CHECK INPUT_IOCTL(5)	/* returns text, empty if everything is right */
#define IOCTL_INPUT_FIND_DRIVERS INPUT_IOCTL(6)	/* the same */

enum input_mode {
	MODE_PASS,
	MODE_CHANGE,	/* A gets B, the mouse moves the other way with its buttons swapped */
	MODE_SWALLOW,
	MODE_DOUBLE,	/* another key after each one, a step more for each motion */
	MODE_LATER,	/* swallow, and send it from a DPC */
};

struct input_modes {
	ULONG keyboard;
	ULONG mouse;
	ULONG above;	/* for what is read above the class device */
};

#define INPUT_LOG 32
struct input_state {
	ULONG keyboards, mice;		/* devices that the filter has been attached to */
	ULONG connections;
	ULONG bad_irql;			/* calls of the service at another level than DISPATCH_LEVEL */
	ULONG key_count, mouse_count, above_count;
	KEYBOARD_INPUT_DATA keys[INPUT_LOG], above[INPUT_LOG];
	MOUSE_INPUT_DATA motion[INPUT_LOG];
};

#endif
