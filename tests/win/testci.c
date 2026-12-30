// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver that has the signatures of files checked, by the functions of ci.dll
 * that such drivers use.  They aren't documented; the structures are those that
 * published drivers have for them.
 */
#include <ntifs.h>
#include <ntddk.h>
#include "testci.h"

typedef struct {
	int size;
	void *data;
} BLOB;

typedef struct {
	char *name;
	short length, unknown;
} NAME;

typedef struct {
	int digest_algorithm, digest_size;
	UCHAR digest[64];
	NAME subject, issuer;
	BLOB certificate;
} MEMBER;

typedef struct {
	int size;
	BLOB *keys;
	int key_count;
	BLOB *ekus;
	int eku_count;
	MEMBER *members;
	int member_count, unknown;
	BLOB attributes;
} CHAIN;

typedef struct {
	int size;
	NTSTATUS status;
	int flags;
	CHAIN *chain;
	LARGE_INTEGER revoked, not_before, not_after;
} POLICY_INFO;

NTSTATUS NTAPI CiCheckSignedFile(const void *, int, int, const void *, int, POLICY_INFO *, LARGE_INTEGER *, POLICY_INFO *);
void *NTAPI CiFreePolicyInfo(POLICY_INFO *);
NTSTATUS NTAPI CiValidateFileObject(FILE_OBJECT *, int, int, POLICY_INFO *, POLICY_INFO *, LARGE_INTEGER *, UCHAR *, int *, int *);

static UNICODE_STRING device_name, link_name;

#define WRONG(cond) do { if ((cond) && !result->wrong) result->wrong = __LINE__; } while (0)

/* everything has to be within the block */
static int inside(const CHAIN *chain, const void *data, SIZE_T size)
{
	SIZE_T pos = (const char *)data - (const char *)chain;

	return pos >= sizeof(*chain) && pos <= (SIZE_T)chain->size && size <= chain->size - pos;
}

static void copy_name(struct ci_result *result, const CHAIN *chain, char *dst, const NAME *name)
{
	WRONG(!inside(chain, name->name, name->length));
	RtlCopyMemory(dst, name->name, min(name->length, 63));
}

static void look_at_chain(struct ci_result *result, const CHAIN *chain)
{
	int i;

	WRONG(!inside(chain, chain->members, chain->member_count * sizeof(MEMBER)));
	WRONG(!inside(chain, chain->keys, chain->key_count * sizeof(BLOB)));
	WRONG(!inside(chain, chain->ekus, chain->eku_count * sizeof(BLOB)));
	WRONG(!inside(chain, chain->attributes.data, chain->attributes.size) && chain->attributes.size);
	WRONG(chain->member_count < 1);
	for (i = 0; i < chain->key_count; i++) {
		WRONG(!inside(chain, chain->keys[i].data, chain->keys[i].size) || chain->keys[i].size < 50);
		WRONG(*(UCHAR *)chain->keys[i].data != 0x30);
	}
	for (i = 0; i < chain->eku_count; i++)
		WRONG(!inside(chain, chain->ekus[i].data, chain->ekus[i].size));
	for (i = 0; i < chain->member_count; i++) {
		const MEMBER *member = &chain->members[i];

		WRONG(!inside(chain, member->certificate.data, member->certificate.size) || member->certificate.size < 100);
		WRONG(*(UCHAR *)member->certificate.data != 0x30);
		WRONG(!inside(chain, member->subject.name, member->subject.length) || !member->subject.length);
	}
}

static void collect(struct ci_result *result, POLICY_INFO *signer, POLICY_INFO *stamp)
{
	const CHAIN *chain = signer->chain;

	result->signer_status = signer->status;
	result->signer_size = signer->size;
	result->stamp_status = stamp->status;
	result->stamp_size = stamp->size;
	result->not_before = signer->not_before.QuadPart;
	result->not_after = signer->not_after.QuadPart;
	if (chain) {
		look_at_chain(result, chain);
		result->members = chain->member_count;
		result->keys = chain->key_count;
		result->ekus = chain->eku_count;
		if (chain->eku_count)
			RtlCopyMemory(result->eku, chain->ekus[0].data, min(chain->ekus[0].size, 16));
		result->attributes = chain->attributes.size;
		result->member_digest_algorithm = chain->members[0].digest_algorithm;
		result->member_digest_size = chain->members[0].digest_size;
		result->certificate_size = chain->members[0].certificate.size;
		copy_name(result, chain, result->subject, &chain->members[0].subject);
		copy_name(result, chain, result->issuer, &chain->members[0].issuer);
		copy_name(result, chain, result->root, &chain->members[chain->member_count - 1].subject);
	}
	if (stamp->chain) {
		look_at_chain(result, stamp->chain);
		result->stamp_members = stamp->chain->member_count;
		copy_name(result, stamp->chain, result->stamp_subject, &stamp->chain->members[0].subject);
	}
	WRONG(CiFreePolicyInfo(signer) != signer || signer->chain || signer->size || signer->not_after.QuadPart);
	WRONG(CiFreePolicyInfo(signer) != signer);
	WRONG(CiFreePolicyInfo(stamp) != stamp || stamp->chain);
}

static NTSTATUS validate(HANDLE handle, struct ci_result *result)
{
	POLICY_INFO signer, stamp;
	LARGE_INTEGER time;
	FILE_OBJECT *file;
	int size = 64, algorithm = 1;
	NTSTATUS status;

	RtlFillMemory(&signer, sizeof(signer), 0xcc);
	RtlFillMemory(&stamp, sizeof(stamp), 0xcc);
	time.QuadPart = 5;
	if ((status = ObReferenceObjectByHandle(handle, FILE_READ_DATA, (POBJECT_TYPE)IoFileObjectType, UserMode, (void **)&file, NULL)))
		return status;
	result->status = CiValidateFileObject(file, 0, 0, &signer, &stamp, &time, result->digest, &size, &algorithm);
	result->digest_size = size;
	result->algorithm = algorithm;
	result->time = time.QuadPart;
	collect(result, &signer, &stamp);

	if (!result->status) {
		UCHAR digest[64];

		/* what isn't wanted, and no room */
		size = 64;
		status = CiValidateFileObject(file, 0, 0, NULL, NULL, NULL, digest, &size, &algorithm);
		WRONG(status || size != result->digest_size || RtlCompareMemory(digest, result->digest, size) != size);
		size = 19;
		digest[19] = 0x55;
		status = CiValidateFileObject(file, 0, 0, NULL, NULL, NULL, digest, &size, &algorithm);
		WRONG(status != STATUS_BUFFER_TOO_SMALL || digest[19] != 0x55);
	}
	ObDereferenceObject(file);
	return STATUS_SUCCESS;
}

static NTSTATUS check(const struct ci_check *check, ULONG size, struct ci_result *result)
{
	POLICY_INFO signer, stamp;
	LARGE_INTEGER time;

	RtlFillMemory(&signer, sizeof(signer), 0xcc);
	RtlFillMemory(&stamp, sizeof(stamp), 0xcc);
	time.QuadPart = 5;
	result->status = CiCheckSignedFile(check->digest, check->digest_size, check->algorithm, check->table, size, &signer,
					   &time, &stamp);
	result->time = time.QuadPart;
	collect(result, &signer, &stamp);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI dispatch(DEVICE_OBJECT *device, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG in = stack->Parameters.DeviceIoControl.InputBufferLength;
	void *buffer = irp->AssociatedIrp.SystemBuffer;
	struct ci_result *result;
	NTSTATUS status = STATUS_SUCCESS;

	irp->IoStatus.Information = 0;
	if (stack->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
		result = ExAllocatePoolWithTag(PagedPool, sizeof(*result), 'icst');
		RtlZeroMemory(result, sizeof(*result));
		if (stack->Parameters.DeviceIoControl.OutputBufferLength < sizeof(*result))
			status = STATUS_BUFFER_TOO_SMALL;
		else if (stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_CI_VALIDATE && in >= sizeof(ULONG64))
			status = validate((HANDLE)(ULONG_PTR)*(ULONG64 *)buffer, result);
		else if (stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_CI_CHECK &&
			 in >= FIELD_OFFSET(struct ci_check, table))
			status = check(buffer, in - FIELD_OFFSET(struct ci_check, table), result);
		else
			status = STATUS_INVALID_DEVICE_REQUEST;
		if (!status) {
			RtlCopyMemory(buffer, result, sizeof(*result));
			irp->IoStatus.Information = sizeof(*result);
		}
		ExFreePool(result);
	} else if (stack->MajorFunction != IRP_MJ_CREATE && stack->MajorFunction != IRP_MJ_CLOSE &&
		   stack->MajorFunction != IRP_MJ_CLEANUP) {
		status = STATUS_INVALID_DEVICE_REQUEST;
	}
	irp->IoStatus.Status = status;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

static void NTAPI unload(DRIVER_OBJECT *driver)
{
	IoDeleteSymbolicLink(&link_name);
	IoDeleteDevice(driver->DeviceObject);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	DEVICE_OBJECT *device;
	NTSTATUS status;
	int i;

	RtlInitUnicodeString(&device_name, L"\\Device\\" TESTCI_NAME);
	RtlInitUnicodeString(&link_name, L"\\DosDevices\\" TESTCI_NAME);
	if ((status = IoCreateDevice(driver, 0, &device_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device)))
		return status;
	if ((status = IoCreateSymbolicLink(&link_name, &device_name))) {
		IoDeleteDevice(device);
		return status;
	}
	for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
		driver->MajorFunction[i] = dispatch;
	driver->DriverUnload = unload;
	device->Flags &= ~DO_DEVICE_INITIALIZING;
	return STATUS_SUCCESS;
}
