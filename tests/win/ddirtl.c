// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Functions of the runtime library, for memory, power and security
 */
#include <ntifs.h>
#include <ntddk.h>
#include <ntimage.h>
#include "testddi.h"

#define TAG 'lrdd'

typedef struct {
	char Version, Vector[129];
} VECTOR;

typedef struct {
	PHYSICAL_ADDRESS PhysicalAddress;
	SIZE_T NumberOfBytes;
} ADDRESS_LIST;

typedef struct {
	UNICODE_STRING Name;
	ULONGLONG Flags;
	int Unit, Type;
	union {
		struct {
			ULONG Count;
			void *States;
		} Discrete;
		struct {
			ULONGLONG Minimum, Maximum;
		} Range;
	};
} PERF_SET;

typedef struct {
	ULONG PerfStateSetsCount;
	PERF_SET PerfStateSets[2];
} PERF_INFO;

typedef struct {
	ULONG Set;
	union {
		ULONG StateIndex;
		ULONGLONG StateValue;
	};
} PERF_CHANGE;

typedef struct {
	ULONGLONG TransitionLatency, ResidencyRequirement;
	ULONG NominalPower;
} IDLE_STATE;

typedef struct {
	GUID Id;
	ULONG IdleStateCount, DeepestWakeableIdleState;
	IDLE_STATE *IdleStates;
} COMPONENT;

typedef struct {
	ULONG Version, ComponentCount;
	void *active, *idle, *idle_state, *required, *not_required, *control;
	void *DeviceContext;
	COMPONENT Components[1];
} FX_DEVICE;

typedef void (NTAPI *perf_callback)(void *, ULONG, BOOLEAN, void *);

NTSTATUS NTAPI RtlImageNtHeaderEx(ULONG, void *, ULONG64, IMAGE_NT_HEADERS **);
NTSTATUS NTAPI RtlInitStringEx(STRING *, const char *);
NTSTATUS NTAPI RtlDecompressBufferEx(USHORT, UCHAR *, ULONG, UCHAR *, ULONG, ULONG *, void *);
NTSTATUS NTAPI RtlDecompressBufferEx2(USHORT, UCHAR *, ULONG, UCHAR *, ULONG, ULONG, ULONG *, void *);
NTSTATUS NTAPI RtlDecompressFragmentEx(USHORT, UCHAR *, ULONG, UCHAR *, ULONG, ULONG, ULONG, ULONG *, void *);
NTSTATUS NTAPI RtlInitializeCorrelationVector(VECTOR *, int, const GUID *);
NTSTATUS NTAPI RtlIncrementCorrelationVector(VECTOR *);
NTSTATUS NTAPI RtlExtendCorrelationVector(VECTOR *);
NTSTATUS NTAPI RtlValidateCorrelationVector(VECTOR *);
NTSTATUS NTAPI RtlGetPersistedStateLocation(const WCHAR *, const WCHAR *, const WCHAR *, int, WCHAR *, ULONG, ULONG *);
NTSTATUS NTAPI RtlRaiseCustomSystemEventTrigger(void *);
NTSTATUS NTAPI MmAllocateMdlForIoSpace(ADDRESS_LIST *, SIZE_T, MDL **);
NTSTATUS NTAPI MmProtectDriverSection(void *, SIZE_T, ULONG);
ULONGLONG NTAPI MmGetMaximumFileSectionSize(void);
SIZE_T NTAPI MmGetMaximumNonPagedPoolInBytes(void);
ULONGLONG NTAPI PsGetProcessSequenceNumber(PEPROCESS);
NTSTATUS NTAPI PoFxRegisterDevice(DEVICE_OBJECT *, FX_DEVICE *, void **);
void NTAPI PoFxUnregisterDevice(void *);
void NTAPI PoFxStartDevicePowerManagement(void *);
NTSTATUS NTAPI PoFxRegisterComponentPerfStates(void *, ULONG, ULONGLONG, perf_callback, PERF_INFO *, PERF_INFO **);
void NTAPI PoFxIssueComponentPerfStateChange(void *, ULONG, ULONG, PERF_CHANGE *, void *);
void NTAPI PoFxIssueComponentPerfStateChangeMultiple(void *, ULONG, ULONG, ULONG, PERF_CHANGE *, void *);
NTSTATUS NTAPI PoFxQueryCurrentComponentPerfState(void *, ULONG, ULONG, ULONG, ULONGLONG *);
BOOLEAN NTAPI SeAccessCheckFromStateEx(void *, void *, void *, ACCESS_MASK, ACCESS_MASK, PRIVILEGE_SET **,
				       GENERIC_MAPPING *, KPROCESSOR_MODE, ACCESS_MASK *, NTSTATUS *);
BOOLEAN NTAPI SeTokenIsNoChildProcessRestrictionEnforced(void *, BOOLEAN *);
void NTAPI SeTokenGetNoChildProcessRestricted(void *, BOOLEAN *, BOOLEAN *, BOOLEAN *);
NTSTATUS NTAPI ZwPrivilegeCheck(HANDLE, PRIVILEGE_SET *, BOOLEAN *);
NTSTATUS NTAPI ZwCreateSectionEx(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *, LARGE_INTEGER *, ULONG, ULONG, HANDLE,
				 void *, ULONG);
#ifdef __i386__
#undef ExInterlockedCompareExchange64
LONGLONG __fastcall ExInterlockedCompareExchange64(LONGLONG *, LONGLONG *, LONGLONG *, KSPIN_LOCK *);
#endif

static void test_image_header(void)
{
	UCHAR *base = test_driver->DriverStart, *copy;
	IMAGE_NT_HEADERS *nt, *expected = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
	ULONG offset = ((IMAGE_DOS_HEADER *)base)->e_lfanew;
	NTSTATUS status;

	status = RtlImageNtHeaderEx(0, base, test_driver->DriverSize, &nt);
	CHECK(!status && nt == expected, "status %lx", status);
	status = RtlImageNtHeaderEx(1, base, 0, &nt);
	CHECK(!status && nt == expected, "status %lx", status);
	status = RtlImageNtHeaderEx(0, base, 63, &nt);
	CHECK(status == STATUS_INVALID_IMAGE_FORMAT && !nt, "status %lx", status);
	status = RtlImageNtHeaderEx(0, base, offset + 10, &nt);
	CHECK(status == STATUS_INVALID_IMAGE_FORMAT && !nt, "status %lx", status);
	status = RtlImageNtHeaderEx(2, base, 4096, &nt);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	copy = ExAllocatePoolWithTag(PagedPool, 4096, TAG);
	RtlCopyMemory(copy, base, min(4096, test_driver->DriverSize));
	copy[offset]++;
	status = RtlImageNtHeaderEx(0, copy, 4096, &nt);
	CHECK(status == STATUS_INVALID_IMAGE_FORMAT, "status %lx", status);
	copy[offset]--;
	*(ULONG *)(copy + offsetof(IMAGE_DOS_HEADER, e_lfanew)) = 0xfffffff0;
	status = RtlImageNtHeaderEx(0, copy, 4096, &nt);
	CHECK(status == STATUS_INVALID_IMAGE_FORMAT, "status %lx", status);
	ExFreePool(copy);
}

static void test_strings(void)
{
	STRING str;
	NTSTATUS status;
	char *longer;

	status = RtlInitStringEx(&str, "abc");
	CHECK(!status && str.Length == 3 && str.MaximumLength == 4, "status %lx", status);
	status = RtlInitStringEx(&str, NULL);
	CHECK(!status && !str.Length && !str.Buffer, "status %lx", status);
	longer = ExAllocatePoolWithTag(PagedPool, 70000, TAG);
	memset(longer, 'x', 69999);
	longer[69999] = 0;
	status = RtlInitStringEx(&str, longer);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	ExFreePool(longer);
}

static void test_decompress(void)
{
	ULONG size = 20000, compressed_size, workspace_size, fragment, i, done;
	UCHAR *data = ExAllocatePoolWithTag(PagedPool, 5 * size, TAG);
	UCHAR *compressed = data + size, *out = data + 3 * size;
	void *workspace;
	NTSTATUS status;

	RtlZeroMemory(data, 5 * size);
	for (i = 0; i < size; i++)
		data[i] = i % 100 * (i / 3000);
	status = RtlGetCompressionWorkSpaceSize(COMPRESSION_FORMAT_LZNT1, &workspace_size, &fragment);
	CHECK(!status, "status %lx", status);
	workspace = ExAllocatePoolWithTag(PagedPool, max(workspace_size, fragment), TAG);
	status = RtlCompressBuffer(COMPRESSION_FORMAT_LZNT1, data, size, compressed, 2 * size, 4096, &compressed_size, workspace);
	CHECK(!status, "status %lx", status);

	status = RtlDecompressBufferEx(COMPRESSION_FORMAT_LZNT1, out, 2 * size, compressed, compressed_size, &done, workspace);
	CHECK(!status && done == size, "status %lx, %lu", status, done);
	CHECK(RtlCompareMemory(data, out, size) == size);
	RtlZeroMemory(out, 2 * size);
	status = RtlDecompressBufferEx2(COMPRESSION_FORMAT_LZNT1, out, 2 * size, compressed, compressed_size, 4096, &done, workspace);
	CHECK(!status && done == size, "status %lx, %lu", status, done);
	CHECK(RtlCompareMemory(data, out, size) == size);
	status = RtlDecompressBufferEx2(COMPRESSION_FORMAT_LZNT1, out, 2 * size, compressed, compressed_size, 3000, &done, workspace);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	status = RtlDecompressFragmentEx(COMPRESSION_FORMAT_LZNT1, out, 1000, compressed, compressed_size, 5000, 4096, &done, workspace);
	CHECK(!status && done == 1000, "status %lx, %lu", status, done);
	CHECK(RtlCompareMemory(data + 5000, out, 1000) == 1000);
	status = RtlDecompressFragmentEx(COMPRESSION_FORMAT_LZNT1, out, 1000, compressed, compressed_size, 5000, 0, &done, workspace);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	ExFreePool(workspace);
	ExFreePool(data);
}

static void test_correlation(void)
{
	/* 00 01 02 .. 0f in base64 is AAECAwQFBgcICQoLDA0ODw== */
	static const GUID guid = { 0x03020100, 0x0504, 0x0706, { 8, 9, 10, 11, 12, 13, 14, 15 } };
	VECTOR vector;
	NTSTATUS status;
	int i;

	status = RtlInitializeCorrelationVector(&vector, 2, &guid);
	CHECK(!status && !strcmp(vector.Vector, "AAECAwQFBgcICQoLDA0ODw.0"), "status %lx, %s", status, vector.Vector);
	status = RtlValidateCorrelationVector(&vector);
	CHECK(!status, "status %lx", status);
	for (i = 0; i < 10; i++) {
		status = RtlIncrementCorrelationVector(&vector);
		CHECK(!status, "status %lx", status);
	}
	CHECK(!strcmp(vector.Vector, "AAECAwQFBgcICQoLDA0ODw.10"), "%s", vector.Vector);
	status = RtlExtendCorrelationVector(&vector);
	CHECK(!status && !strcmp(vector.Vector, "AAECAwQFBgcICQoLDA0ODw.10.0"), "status %lx, %s", status, vector.Vector);
	strcpy(vector.Vector + 22, ".4294967295");
	status = RtlIncrementCorrelationVector(&vector);
	CHECK(status == STATUS_BUFFER_OVERFLOW, "status %lx, %s", status, vector.Vector);
	strcpy(vector.Vector + 22, "x10");
	status = RtlValidateCorrelationVector(&vector);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	strcpy(vector.Vector + 22, ".1..2");
	CHECK(RtlValidateCorrelationVector(&vector) == STATUS_INVALID_PARAMETER);
	status = RtlInitializeCorrelationVector(&vector, 1, &guid);
	CHECK(!status && !strcmp(vector.Vector, "AAECAwQFBgcICQoL.0"), "status %lx, %s", status, vector.Vector);
	for (i = 0; !(status = RtlExtendCorrelationVector(&vector)); i++)
		;
	CHECK(status == STATUS_INVALID_PARAMETER && strlen(vector.Vector) < 64 && i > 20, "%d, status %lx", i, status);
	CHECK(!RtlValidateCorrelationVector(&vector));
	status = RtlInitializeCorrelationVector(&vector, 3, &guid);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	status = RtlInitializeCorrelationVector(NULL, 1, &guid);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
}

static void test_state_location(void)
{
	struct {
		ULONG size;
		const WCHAR *id;
	} trigger = { sizeof(trigger), L"id" };
	WCHAR path[20];
	ULONG size = 0;
	NTSTATUS status;

	status = RtlGetPersistedStateLocation(L"name", NULL, L"C:\\path", 1, path, sizeof(path), &size);
	CHECK(!status && size == 16 && !wcscmp(path, L"C:\\path"), "status %lx, %lu", status, size);
	status = RtlGetPersistedStateLocation(L"name", NULL, L"C:\\path", 1, path, 10, &size);
	CHECK(status == STATUS_BUFFER_OVERFLOW && size == 16, "status %lx, %lu", status, size);
	status = RtlGetPersistedStateLocation(L"name", NULL, NULL, 0, path, sizeof(path), &size);
	CHECK(status == STATUS_OBJECT_NAME_NOT_FOUND, "status %lx", status);
	status = RtlGetPersistedStateLocation(L"name", NULL, L"C:\\path", 2, path, sizeof(path), &size);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	CHECK(!NT_SUCCESS(RtlRaiseCustomSystemEventTrigger(&trigger)));
	trigger.size--;
	CHECK(RtlRaiseCustomSystemEventTrigger(&trigger) == STATUS_INVALID_PARAMETER);
}

static void test_mm(void)
{
	ADDRESS_LIST list = { { .QuadPart = 0x100001000 }, PAGE_SIZE };
	OBJECT_ATTRIBUTES attr;
	LARGE_INTEGER size;
	HANDLE section = NULL;
	NTSTATUS status;
	MDL *mdl;

	list.NumberOfBytes = 100;
	status = MmAllocateMdlForIoSpace(&list, 1, &mdl);
	CHECK(status == STATUS_INVALID_PARAMETER_1, "status %lx", status);
	list.NumberOfBytes = PAGE_SIZE;
	list.PhysicalAddress.QuadPart++;
	status = MmAllocateMdlForIoSpace(&list, 1, &mdl);
	CHECK(status == STATUS_INVALID_PARAMETER_1, "status %lx", status);
	CHECK(!NT_SUCCESS(MmProtectDriverSection(&checks, 0, 0)));
	CHECK(MmGetMaximumFileSectionSize() > 0x100000000ull);
	CHECK(MmGetMaximumNonPagedPoolInBytes() > 0x1000000);
	InitializeObjectAttributes(&attr, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
	size.QuadPart = 0x10000;
	status = ZwCreateSectionEx(&section, SECTION_ALL_ACCESS, &attr, &size, PAGE_READWRITE, SEC_COMMIT, NULL, NULL, 0);
	CHECK(!status && section, "status %lx", status);
	ZwClose(section);
	section = (HANDLE)1;
	status = HalAllocateHardwareCounters(NULL, 0, NULL, &section);
	CHECK(status == STATUS_INSUFFICIENT_RESOURCES && !section, "status %lx", status);
	CHECK(HalFreeHardwareCounters((HANDLE)1) == STATUS_INVALID_PARAMETER);
	CHECK(PsGetProcessSequenceNumber(PsGetCurrentProcess()));
	CHECK(PsGetProcessSequenceNumber(PsGetCurrentProcess()) != PsGetProcessSequenceNumber(PsInitialSystemProcess) ||
	      PsGetCurrentProcess() == PsInitialSystemProcess);
#ifdef __i386__
	{
		LONGLONG value = 0x123456789abcdefll, xchg = 0x1111222233334444ll, compare = 5, ret;
		KSPIN_LOCK lock = 0;

		ret = ExInterlockedCompareExchange64(&value, &xchg, &compare, &lock);
		CHECK(ret == 0x123456789abcdefll && value == ret, "%llx", ret);
		compare = value;
		ret = ExInterlockedCompareExchange64(&value, &xchg, &compare, &lock);
		CHECK(ret == 0x123456789abcdefll && value == xchg, "%llx", ret);
		ret = ExfInterlockedCompareExchange64(&value, &compare, &xchg);
		CHECK(ret == xchg && value == compare, "%llx", ret);
	}
#endif
}

static struct {
	KEVENT event;
	int calls, succeeded;
	KIRQL irql;
	void *context;
} perf;

static void NTAPI perf_changed(void *context, ULONG component, BOOLEAN succeeded, void *request)
{
	CHECK(context == &perf && !component);
	perf.calls++;
	perf.succeeded = succeeded;
	perf.context = request;
	KeSetEvent(&perf.event, 0, FALSE);
}

static void NTAPI power_callback(void *context, ULONG arg1, ULONG arg2)
{
}

static void NTAPI device_callback(void *context)
{
}

static NTSTATUS NTAPI control_callback(void *context, const GUID *code, void *in, SIZE_T in_size, void *out,
				       SIZE_T out_size, SIZE_T *returned)
{
	return STATUS_NOT_IMPLEMENTED;
}

static void test_power(void)
{
	IDLE_STATE idle = { };
	FX_DEVICE fx = { 1, 1, power_callback, power_callback, power_callback, device_callback, device_callback,
			 control_callback, &perf, { { { }, 1, 0, &idle } } };
	PERF_CHANGE changes[2] = { { 0 }, { 1 } };
	PERF_INFO info = { 2 }, *output;
	LARGE_INTEGER timeout;
	DEVICE_OBJECT *device;
	ULONGLONG state;
	NTSTATUS status;
	void *handle;

	timeout.QuadPart = -10 * 10000000ll;
	KeInitializeEvent(&perf.event, SynchronizationEvent, FALSE);
	perf.calls = 0;
	IoCreateDevice(test_driver, 0, NULL, FILE_DEVICE_UNKNOWN, 0, FALSE, &device);
	status = PoFxRegisterDevice(device, &fx, &handle);
	CHECK(!status, "status %lx", status);
	if (status)
		return;
	info.PerfStateSets[0].Type = 0;
	info.PerfStateSets[0].Discrete.Count = 4;
	info.PerfStateSets[1].Type = 1;
	info.PerfStateSets[1].Range.Minimum = 1000;
	info.PerfStateSets[1].Range.Maximum = 5000000000ull;
	/* nothing in the platform knows the states of the device */
	status = PoFxRegisterComponentPerfStates(handle, 0, 0, perf_changed, NULL, &output);
	CHECK(status == STATUS_NOT_IMPLEMENTED, "status %lx", status);
	status = PoFxRegisterComponentPerfStates(handle, 0, 1, perf_changed, NULL, NULL);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	status = PoFxRegisterComponentPerfStates(handle, 1, 1, perf_changed, &info, NULL);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	status = PoFxRegisterComponentPerfStates(handle, 0, 1, perf_changed, &info, NULL);
	CHECK(!status, "status %lx", status);
	PoFxStartDevicePowerManagement(handle);

	status = PoFxQueryCurrentComponentPerfState(handle, 0, 0, 1, &state);
	CHECK(!status && state == 1000, "status %lx, %llu", status, state);
	changes[0].StateIndex = 3;
	PoFxIssueComponentPerfStateChange(handle, 1, 0, changes, &idle);
	status = KeWaitForSingleObject(&perf.event, Executive, KernelMode, FALSE, &timeout);
	CHECK(!status && perf.calls == 1 && perf.succeeded && perf.context == &idle, "status %lx, %d", status, perf.calls);
	status = PoFxQueryCurrentComponentPerfState(handle, 0, 0, 0, &state);
	CHECK(!status && state == 3, "status %lx, %llu", status, state);
	/* all or nothing */
	changes[0].StateIndex = 1;
	changes[1].StateValue = 5000000001ull;
	PoFxIssueComponentPerfStateChangeMultiple(handle, 2, 0, 2, changes, NULL);
	status = KeWaitForSingleObject(&perf.event, Executive, KernelMode, FALSE, &timeout);
	CHECK(!status && perf.calls == 2 && !perf.succeeded, "status %lx, %d", status, perf.calls);
	status = PoFxQueryCurrentComponentPerfState(handle, 0, 0, 0, &state);
	CHECK(!status && state == 3, "status %lx, %llu", status, state);
	changes[1].StateValue--;
	PoFxIssueComponentPerfStateChangeMultiple(handle, 2, 0, 2, changes, NULL);
	status = KeWaitForSingleObject(&perf.event, Executive, KernelMode, FALSE, &timeout);
	CHECK(!status && perf.calls == 3 && perf.succeeded, "status %lx, %d", status, perf.calls);
	status = PoFxQueryCurrentComponentPerfState(handle, 0, 0, 1, &state);
	CHECK(!status && state == 5000000000ull, "status %lx, %llu", status, state);
	status = PoFxQueryCurrentComponentPerfState(handle, 0, 0, 2, &state);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	PoFxUnregisterDevice(handle);
	IoDeleteDevice(device);
}

static void test_security(void)
{
	static GENERIC_MAPPING mapping = { 1, 2, 4, 0x1f0007 };
	PACCESS_TOKEN token = PsReferencePrimaryToken(PsGetCurrentProcess());
	SECURITY_DESCRIPTOR sd;
	PRIVILEGE_SET set = { 1, PRIVILEGE_SET_ALL_NECESSARY };
	ACCESS_MASK granted;
	BOOLEAN a = TRUE, b = TRUE, c = TRUE;
	NTSTATUS status, access;
	HANDLE handle;
	ACL acl;

	RtlCreateSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
	RtlSetDaclSecurityDescriptor(&sd, TRUE, NULL, FALSE);
	RtlSetOwnerSecurityDescriptor(&sd, SeExports->SeWorldSid, FALSE);
	RtlSetGroupSecurityDescriptor(&sd, SeExports->SeWorldSid, FALSE);
	granted = 0;
	CHECK(SeAccessCheckFromStateEx(&sd, token, NULL, 3, 0, NULL, &mapping, UserMode, &granted, &access));
	CHECK(!access && granted == 3, "%lx, %lx", access, granted);
	/* an empty list is something else than none */
	RtlCreateAcl(&acl, sizeof(acl), ACL_REVISION);
	RtlSetDaclSecurityDescriptor(&sd, TRUE, &acl, FALSE);
	CHECK(!SeAccessCheckFromStateEx(&sd, token, NULL, 3, 0, NULL, &mapping, UserMode, &granted, &access));
	CHECK(access == STATUS_ACCESS_DENIED, "%lx", access);

	CHECK(!SeTokenIsNoChildProcessRestrictionEnforced(token, &a) && !a);
	a = TRUE;
	SeTokenGetNoChildProcessRestricted(token, &a, &b, &c);
	CHECK(!a && !b && !c);
	PsDereferencePrimaryToken(token);

	status = ZwOpenProcessTokenEx(NtCurrentProcess(), TOKEN_QUERY, OBJ_KERNEL_HANDLE, &handle);
	CHECK(!status, "status %lx", status);
	set.Privilege[0].Luid.LowPart = 23;	/* SeChangeNotifyPrivilege, that everybody has */
	set.Privilege[0].Attributes = 0;
	a = FALSE;
	status = ZwPrivilegeCheck(handle, &set, &a);
	CHECK(!status && a, "status %lx", status);
	ZwClose(handle);
}

const struct test rtl_tests[] = {
	{ "test_image_header", test_image_header },
	{ "test_strings", test_strings },
	{ "test_decompress", test_decompress },
	{ "test_correlation", test_correlation },
	{ "test_state_location", test_state_location },
	{ "test_mm", test_mm },
	{ "test_power", test_power },
	{ "test_security", test_security },
	{ NULL }
};
