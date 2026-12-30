/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What ci.c asks testci.sys to do: check the signature of a file. */
#ifndef TESTCI_H
#define TESTCI_H

#define TESTCI_NAME "lswtestci"
#define IOCTL_CI_VALIDATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x950, METHOD_BUFFERED, FILE_ANY_ACCESS)	/* ULONG64 (handle) */
#define IOCTL_CI_CHECK CTL_CODE(FILE_DEVICE_UNKNOWN, 0x951, METHOD_BUFFERED, FILE_ANY_ACCESS)	/* struct ci_check */

struct ci_check {
	ULONG digest_size, algorithm;
	UCHAR digest[64];
	UCHAR table[16];	/* and more */
};

struct ci_result {
	LONG status, signer_status, stamp_status;
	ULONG digest_size, algorithm;
	UCHAR digest[64];
	LONGLONG time, not_before, not_after;
	ULONG signer_size, stamp_size;
	/* of the chains */
	ULONG members, keys, ekus, attributes, stamp_members;
	ULONG member_digest_algorithm, member_digest_size, certificate_size;
	UCHAR eku[16];
	char subject[64], issuer[64], stamp_subject[64], root[64];
	ULONG wrong;	/* the first line with a problem that the driver has seen itself */
};

#endif
