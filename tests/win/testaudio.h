/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* what audio.c and testaudio.cpp have in common */
#define DRIVER		"lswtestaudio"
#define HARDWARE_ID	"Root\\LswTestAudio"
#define DEVICE_NAME	"LSW test cables"

/* the only format of the device */
#define RATE		48000
#define CHANNELS	2
#define BITS		16

/* the volume node of the topology filters, in steps of 1/65536 dB */
#define VOLUME_MIN	(-48 * 65536)
#define VOLUME_MAX	0
#define VOLUME_STEP	32768
