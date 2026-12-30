// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Functions of the libraries for drivers: hidparse.sys, usbd.sys, storport.sys, ksecdd.sys and cng.sys
 */
#include <ntifs.h>
#include <ntddk.h>
#include <hidusage.h>
#include <hidpi.h>
#include "testddi.h"

#define TAG 'blld'

typedef struct {
	USAGE UsagePage, Usage;
	UCHAR CollectionNumber, Reserved[15];
	USHORT InputLength, OutputLength, FeatureLength, PreparsedDataLength;
	PHIDP_PREPARSED_DATA PreparsedData;
} HIDP_COLLECTION_DESC;

typedef struct {
	HIDP_COLLECTION_DESC *CollectionDesc;
	ULONG CollectionDescLength;
	void *ReportIDs;
	ULONG ReportIDsLength, Dbg[8];
} HIDP_DEVICE_DESC;

typedef struct {
	ULONG cbBuffer, BufferType;
	void *pvBuffer;
} SEC_BUFFER;

typedef struct {
	ULONG ulVersion, cBuffers;
	SEC_BUFFER *pBuffers;
} SEC_BUFFER_DESC;

typedef struct {
	ULONG_PTR lower, upper;
} SEC_HANDLE;

typedef struct {
	ULONG fCapabilities;
	USHORT wVersion, wRPCID;
	ULONG cbMaxToken;
	WCHAR *Name, *Comment;
} PACKAGE_INFO;

typedef struct {
	UNICODE_STRING UserName, LogonDomainName, LogonServer;
	PSID pSid;
} USER_DATA;

NTSTATUS NTAPI HidP_GetCollectionDescription(UCHAR *, ULONG, POOL_TYPE, HIDP_DEVICE_DESC *);
void NTAPI HidP_FreeCollectionDescription(HIDP_DEVICE_DESC *);

ULONG NTAPI USBD_CalculateUsbBandwidth(ULONG, UCHAR, BOOLEAN);
NTSTATUS NTAPI USBD_GetPdoRegistryParameter(DEVICE_OBJECT *, void *, ULONG, WCHAR *, ULONG);

UCHAR NTAPI StorPortReadRegisterUchar(void *, UCHAR *);
USHORT NTAPI StorPortReadRegisterUshort(void *, USHORT *);
ULONG NTAPI StorPortReadRegisterUlong(void *, ULONG *);
void NTAPI StorPortReadRegisterBufferUshort(void *, USHORT *, USHORT *, ULONG);
void NTAPI StorPortWriteRegisterUchar(void *, UCHAR *, UCHAR);
void NTAPI StorPortWriteRegisterUshort(void *, USHORT *, USHORT);
void NTAPI StorPortWriteRegisterUlong(void *, ULONG *, ULONG);
void NTAPI StorPortWriteRegisterBufferUlong(void *, ULONG *, ULONG *, ULONG);
ULONG NTAPI StorPortReadPortUlong(void *, ULONG *);
void NTAPI StorPortReadPortBufferUchar(void *, UCHAR *, UCHAR *, ULONG);

NTSTATUS NTAPI SecLookupAccountSid(PSID, ULONG *, UNICODE_STRING *, ULONG *, UNICODE_STRING *, int *);
NTSTATUS NTAPI SecLookupAccountName(UNICODE_STRING *, ULONG *, PSID, int *, ULONG *, UNICODE_STRING *);
NTSTATUS NTAPI SecLookupWellKnownSid(int, PSID, ULONG, ULONG *);
NTSTATUS NTAPI SecMakeSPN(UNICODE_STRING *, UNICODE_STRING *, UNICODE_STRING *, USHORT, UNICODE_STRING *,
			  UNICODE_STRING *, ULONG *, BOOLEAN);
NTSTATUS NTAPI SecMakeSPNEx2(UNICODE_STRING *, UNICODE_STRING *, UNICODE_STRING *, USHORT, UNICODE_STRING *,
			     UNICODE_STRING *, UNICODE_STRING *, ULONG *, BOOLEAN, BOOLEAN);
NTSTATUS NTAPI GetSecurityUserInfo(LUID *, ULONG, USER_DATA **);
NTSTATUS NTAPI LsaFreeReturnBuffer(void *);
NTSTATUS NTAPI MapSecurityError(LONG);
LONG NTAPI EnumerateSecurityPackagesW(ULONG *, PACKAGE_INFO **);
LONG NTAPI QuerySecurityPackageInfoW(UNICODE_STRING *, PACKAGE_INFO **);
LONG NTAPI FreeContextBuffer(void *);
LONG NTAPI AcquireCredentialsHandleW(UNICODE_STRING *, UNICODE_STRING *, ULONG, void *, void *, void *, void *,
				     SEC_HANDLE *, LARGE_INTEGER *);
LONG NTAPI FreeCredentialsHandle(SEC_HANDLE *);
LONG NTAPI InitializeSecurityContextW(SEC_HANDLE *, SEC_HANDLE *, UNICODE_STRING *, ULONG, ULONG, ULONG,
				      SEC_BUFFER_DESC *, ULONG, SEC_HANDLE *, SEC_BUFFER_DESC *, ULONG *, LARGE_INTEGER *);
LONG NTAPI DeleteSecurityContext(SEC_HANDLE *);

BOOLEAN NTAPI CngGetFipsAlgorithmMode(void);
NTSTATUS NTAPI BCryptRegisterConfigChangeNotify(KEVENT *);
NTSTATUS NTAPI BCryptUnregisterConfigChangeNotify(KEVENT *);
NTSTATUS NTAPI EntropyRegisterSource(void **, int, const WCHAR *);
NTSTATUS NTAPI EntropyUnregisterSource(void *);
NTSTATUS NTAPI EntropyProvideData(void *, const UCHAR *, SIZE_T, ULONG);

/* a pad: 8 buttons, an axis from -100 to 100 that means -1000 to 1000, one with a null state */
static UCHAR descriptor[] = {
	0x05, 0x01, 0x09, 0x05, 0xa1, 0x01,		/* gamepad */
	0x05, 0x09, 0x19, 0x01, 0x29, 0x08,		/* buttons 1 to 8 */
	0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
	0x05, 0x01, 0x09, 0x30, 0x15, 0x9c, 0x25, 0x64,	/* x */
	0x36, 0x18, 0xfc, 0x46, 0xe8, 0x03, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
	0x09, 0x31, 0x81, 0x42,				/* y */
	0xc0,
};

static void test_hid(void)
{
	static USAGE previous[] = { 1, 2, 3, 4, 0, 9 }, current[] = { 5, 3, 1, 0, 2, 2 };
	static USAGE_AND_PAGE previous2[] = { { 1, 9 }, { 2, 9 }, { 0, 0 } }, current2[] = { { 1, 7 }, { 2, 9 }, { 3, 9 } };
	USAGE broken[6], made[6], usages[8];
	USAGE_AND_PAGE broken2[3], made2[3];
	HIDP_EXTENDED_ATTRIBUTES attrs;
	HIDP_DEVICE_DESC desc;
	PHIDP_PREPARSED_DATA data;
	char packet[4];
	NTSTATUS status;
	ULONG len, value;
	LONG scaled;

	memset(broken, 0xcc, sizeof(broken));
	memset(made, 0xcc, sizeof(made));
	status = HidP_UsageListDifference(previous, current, broken, made, 6);
	CHECK(status == HIDP_STATUS_SUCCESS, "status %lx", status);
	CHECK(broken[0] == 2 && broken[1] == 4 && !broken[2] && !broken[3] && !broken[4] && !broken[5]);
	CHECK(made[0] == 5 && !made[1] && !made[5]);
	status = HidP_UsageAndPageListDifference(previous2, current2, broken2, made2, 3);
	CHECK(status == HIDP_STATUS_SUCCESS, "status %lx", status);
	CHECK(broken2[0].Usage == 1 && broken2[0].UsagePage == 9 && !broken2[1].Usage && !broken2[2].Usage);
	CHECK(made2[0].Usage == 1 && made2[0].UsagePage == 7 && made2[1].Usage == 3 && !made2[2].Usage);

	status = HidP_GetCollectionDescription(descriptor, sizeof(descriptor), PagedPool, &desc);
	CHECK(NT_SUCCESS(status) && desc.CollectionDescLength == 1, "status %lx", status);
	if (!NT_SUCCESS(status) || !desc.CollectionDescLength)
		return;
	data = desc.CollectionDesc->PreparsedData;
	CHECK(desc.CollectionDesc->InputLength == 4, "%d", desc.CollectionDesc->InputLength);

	RtlZeroMemory(packet, sizeof(packet));
	usages[0] = 2;
	usages[1] = 7;
	len = 2;
	status = HidP_SetUsages(HidP_Input, 9, 0, usages, &len, data, packet, 4);
	CHECK(status == HIDP_STATUS_SUCCESS && packet[1] == 0x42, "status %lx, %x", status, packet[1]);
	len = 1;
	status = HidP_UnsetUsages(HidP_Input, 9, 0, usages, &len, data, packet, 4);
	CHECK(status == HIDP_STATUS_SUCCESS && packet[1] == 0x40, "status %lx, %x", status, packet[1]);
	len = 1;
	status = HidP_UnsetUsages(HidP_Input, 9, 0, usages, &len, data, packet, 4);
	CHECK(status == HIDP_STATUS_BUTTON_NOT_PRESSED, "status %lx", status);

	status = HidP_SetScaledUsageValue(HidP_Input, 1, 0, 0x30, -500, data, packet, 4);
	CHECK(status == HIDP_STATUS_SUCCESS, "status %lx", status);
	status = HidP_GetUsageValue(HidP_Input, 1, 0, 0x30, &value, data, packet, 4);
	CHECK(status == HIDP_STATUS_SUCCESS && (signed char)value == -50, "status %lx, %ld", status, value);
	status = HidP_GetScaledUsageValue(HidP_Input, 1, 0, 0x30, &scaled, data, packet, 4);
	CHECK(status == HIDP_STATUS_SUCCESS && scaled == -500, "status %lx, %ld", status, scaled);
	status = HidP_SetScaledUsageValue(HidP_Input, 1, 0, 0x33, 1, data, packet, 4);
	CHECK(status == HIDP_STATUS_USAGE_NOT_FOUND, "status %lx", status);

	len = sizeof(attrs);
	attrs.NumGlobalUnknowns = 5;
	status = HidP_GetExtendedAttributes(HidP_Input, 8, data, &attrs, &len);
	CHECK(status == HIDP_STATUS_SUCCESS && !attrs.NumGlobalUnknowns, "status %lx", status);
	len = 1;
	status = HidP_GetExtendedAttributes(HidP_Input, 0, data, &attrs, &len);
	CHECK(status == HIDP_STATUS_BUFFER_TOO_SMALL, "status %lx", status);
	len = sizeof(attrs);
	status = HidP_GetExtendedAttributes(HidP_Input, 10, data, &attrs, &len);
	CHECK(status == HIDP_STATUS_DATA_INDEX_NOT_FOUND, "status %lx", status);
	status = HidP_GetExtendedAttributes(HidP_Output, 0, data, &attrs, &len);
	CHECK(status == HIDP_STATUS_DATA_INDEX_NOT_FOUND, "status %lx", status);
	HidP_FreeCollectionDescription(&desc);
}

static void test_usb(void)
{
	DEVICE_OBJECT *device;
	NTSTATUS status;
	ULONG value;

	/* a full speed bus has 1500 bytes in a frame; 64 at once is what an interrupt pipe may have */
	CHECK(!USBD_CalculateUsbBandwidth(64, 0, FALSE));
	CHECK(!USBD_CalculateUsbBandwidth(64, 2, FALSE));
	CHECK(USBD_CalculateUsbBandwidth(1023, 1, FALSE) == 9632, "%lu", USBD_CalculateUsbBandwidth(1023, 1, FALSE));
	CHECK(USBD_CalculateUsbBandwidth(64, 3, FALSE) == 718, "%lu", USBD_CalculateUsbBandwidth(64, 3, FALSE));
	CHECK(USBD_CalculateUsbBandwidth(8, 3, TRUE) == 2016, "%lu", USBD_CalculateUsbBandwidth(8, 3, TRUE));
	/* it isn't the device of a bus */
	IoCreateDevice(test_driver, 0, NULL, FILE_DEVICE_UNKNOWN, 0, FALSE, &device);
	status = USBD_GetPdoRegistryParameter(device, &value, sizeof(value), (WCHAR *)L"Value", sizeof(L"Value"));
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	IoDeleteDevice(device);
}

static void test_registers(void)
{
	ULONG regs[4] = { 0x11223344, 0x55667788, 0x99aabbcc, 0 }, values[2] = { 1, 2 };
	USHORT shorts[4];
	UCHAR bytes[8];

	CHECK(StorPortReadRegisterUlong(NULL, &regs[1]) == 0x55667788);
	CHECK(StorPortReadRegisterUshort(NULL, (USHORT *)&regs[1] + 1) == 0x5566);
	CHECK(StorPortReadRegisterUchar(NULL, (UCHAR *)&regs[1] + 1) == 0x77);
	StorPortReadRegisterBufferUshort(NULL, (USHORT *)regs, shorts, 4);
	CHECK(shorts[0] == 0x3344 && shorts[1] == 0x1122 && shorts[3] == 0x5566);
	StorPortWriteRegisterBufferUlong(NULL, &regs[1], values, 2);
	CHECK(regs[0] == 0x11223344 && regs[1] == 1 && regs[2] == 2 && !regs[3]);
	StorPortWriteRegisterUlong(NULL, &regs[3], 0xffffffff);
	StorPortWriteRegisterUshort(NULL, (USHORT *)&regs[3], 0x1234);
	StorPortWriteRegisterUchar(NULL, (UCHAR *)&regs[3] + 3, 0x56);
	CHECK(regs[3] == 0x56ff1234, "%lx", regs[3]);
	/* nobody answers there */
	CHECK(StorPortReadPortUlong(NULL, (ULONG *)0x1f0) == 0xffffffff);
	bytes[2] = bytes[3] = 0;
	StorPortReadPortBufferUchar(NULL, (UCHAR *)0x1f0, bytes, 3);
	CHECK(bytes[2] == 0xff && !bytes[3]);
}

static void check_spn(int line, const WCHAR *class, const WCHAR *service, const WCHAR *instance, USHORT port,
		      const WCHAR *referrer, const WCHAR *info, const WCHAR *expected)
{
	UNICODE_STRING strs[5], spn = { };
	WCHAR buffer[100];
	ULONG length = 0;
	NTSTATUS status;

	RtlInitUnicodeString(&strs[0], class);
	RtlInitUnicodeString(&strs[1], service);
	RtlInitUnicodeString(&strs[2], instance);
	RtlInitUnicodeString(&strs[3], referrer);
	RtlInitUnicodeString(&strs[4], info);
	status = SecMakeSPNEx2(&strs[0], &strs[1], instance ? &strs[2] : NULL, port, referrer ? &strs[3] : NULL,
			       info ? &strs[4] : NULL, &spn, &length, TRUE, TRUE);
	CHECK(!status, "line %d: status %lx", line, status);
	if (!status) {
		CHECK(!wcscmp(spn.Buffer, expected), "line %d: %ls", line, spn.Buffer);
		CHECK(length == spn.Length + 2 && spn.Length == wcslen(expected) * 2, "line %d: %lu", line, length);
		ExFreePool(spn.Buffer);
	}
	if (info)
		return;
	spn.Buffer = buffer;
	spn.MaximumLength = (USHORT)(wcslen(expected) * 2);
	status = SecMakeSPN(&strs[0], &strs[1], instance ? &strs[2] : NULL, port, referrer ? &strs[3] : NULL,
			    &spn, &length, FALSE);
	CHECK(status == STATUS_BUFFER_OVERFLOW, "line %d: status %lx", line, status);
	spn.MaximumLength = (USHORT)length;
	status = SecMakeSPN(&strs[0], &strs[1], instance ? &strs[2] : NULL, port, referrer ? &strs[3] : NULL,
			    &spn, NULL, FALSE);
	CHECK(!status && !wcscmp(buffer, expected), "line %d: status %lx", line, status);
}
#define check_spn(...) check_spn(__LINE__, __VA_ARGS__)

static void test_accounts(void)
{
	char sid_buffer[68], sid_buffer2[68];
	WCHAR name_buffer[64], domain_buffer[64];
	UNICODE_STRING name = { 0, sizeof(name_buffer), name_buffer }, domain = { 0, sizeof(domain_buffer), domain_buffer };
	ULONG sid_size, name_size, domain_size, size;
	PSID sid = (PSID)sid_buffer, sid2 = (PSID)sid_buffer2;
	NTSTATUS status;
	USER_DATA *user;
	LUID luid;
	int use;

	status = SecLookupWellKnownSid(26, NULL, 0, &size);	/* WinBuiltinAdministratorsSid */
	CHECK(status == STATUS_BUFFER_TOO_SMALL && size == 16, "status %lx, %lu", status, size);
	status = SecLookupWellKnownSid(26, sid, sizeof(sid_buffer), &size);
	CHECK(!status && RtlEqualSid(sid, SeExports->SeAliasAdminsSid), "status %lx", status);
	status = SecLookupWellKnownSid(5000, sid, sizeof(sid_buffer), &size);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);

	name_size = domain_size = 0;
	status = SecLookupAccountSid(SeExports->SeLocalSystemSid, &name_size, NULL, &domain_size, NULL, &use);
	CHECK(status == STATUS_BUFFER_TOO_SMALL && name_size == 12 && !domain_size, "status %lx, %lu %lu", status,
	      name_size, domain_size);
	status = SecLookupAccountSid(SeExports->SeLocalSystemSid, &name_size, &name, &domain_size, &domain, &use);
	CHECK(!status && !wcscmp(name_buffer, L"SYSTEM") && !wcscmp(domain_buffer, L"NT AUTHORITY"), "status %lx, %ls %ls",
	      status, name_buffer, domain_buffer);
	CHECK(name_size == name.Length && domain_size == domain.Length && domain_size == 24, "%lu %lu", name_size, domain_size);
	sid_size = 0;
	status = SecLookupAccountName(&name, &sid_size, NULL, &use, &domain_size, NULL);
	CHECK(status == STATUS_BUFFER_TOO_SMALL && sid_size == 12, "status %lx, %lu", status, sid_size);
	sid_size = sizeof(sid_buffer);
	status = SecLookupAccountName(&name, &sid_size, sid, &use, &domain_size, &domain);
	CHECK(!status && RtlEqualSid(sid, SeExports->SeLocalSystemSid), "status %lx", status);
	RtlInitUnicodeString(&name, L"nobody with such a name");
	status = SecLookupAccountName(&name, &sid_size, sid, &use, &domain_size, &domain);
	CHECK(status == STATUS_NONE_MAPPED, "status %lx", status);

	user = NULL;
	status = GetSecurityUserInfo(NULL, 0, &user);
	CHECK(!status && user, "status %lx", status);
	if (user) {
		CHECK(user->UserName.Length && user->LogonDomainName.Length && user->LogonServer.Length);
		sid_size = sizeof(sid_buffer);
		status = SecLookupAccountName(&user->UserName, &sid_size, sid2, &use, &domain_size, NULL);
		CHECK(!status && RtlEqualSid(sid2, user->pSid), "status %lx, %ls", status, user->UserName.Buffer);
		LsaFreeReturnBuffer(user);
	}
	luid.LowPart = 0x12345;
	luid.HighPart = 77;
	status = GetSecurityUserInfo(&luid, 0, &user);
	CHECK(status == STATUS_NO_SUCH_LOGON_SESSION, "status %lx", status);

	check_spn(L"cifs", L"server.example.com", NULL, 0, NULL, NULL, L"cifs/server.example.com");
	check_spn(L"http", L"server", NULL, 8080, NULL, NULL, L"http/server:8080");
	check_spn(L"ldap", L"example.com", L"dc1", 389, NULL, NULL, L"ldap/dc1:389/example.com");
	check_spn(L"cifs", L"10.0.0.1", NULL, 0, L"ref.example.com", NULL, L"cifs/10.0.0.1/ref.example.com");
	check_spn(L"cifs", L"fe80::1", NULL, 0, L"ref", NULL, L"cifs/fe80::1/ref");
	check_spn(L"cifs", L"server", NULL, 0, L"ref", NULL, L"cifs/server");
	check_spn(L"cifs", L"server", NULL, 0, NULL, L"1UWhRC", L"cifs/server1UWhRC");

	CHECK(MapSecurityError(0) == STATUS_SUCCESS);
	CHECK(MapSecurityError(0x8009030c) == STATUS_LOGON_FAILURE);
	CHECK(MapSecurityError(0x80090305) == STATUS_NO_SUCH_PACKAGE);
	CHECK(MapSecurityError(STATUS_DISK_FULL) == STATUS_DISK_FULL);
}

static void test_sspi(void)
{
	SEC_BUFFER buffer = { 0, 2 };
	SEC_BUFFER_DESC desc = { 0, 1, &buffer };
	UNICODE_STRING package, target;
	SEC_HANDLE cred, context;
	PACKAGE_INFO *info = NULL;
	LARGE_INTEGER expiry;
	ULONG count = 0, attrs;
	UCHAR *hello;
	LONG status;

	status = EnumerateSecurityPackagesW(&count, &info);
	CHECK(!status && count && info, "status %lx", status);
	FreeContextBuffer(info);
	RtlInitUnicodeString(&package, L"Schannel and more");
	package.Length = 8 * sizeof(WCHAR);	/* it isn't terminated */
	status = QuerySecurityPackageInfoW(&package, &info);
	CHECK(!status && !wcscmp(info->Name, L"Schannel"), "status %lx", status);
	if (status)
		return;
	FreeContextBuffer(info);
	status = AcquireCredentialsHandleW(NULL, &package, 2, NULL, NULL, NULL, NULL, &cred, &expiry);
	CHECK(!status, "status %lx", status);
	if (status)
		return;
	RtlInitUnicodeString(&target, L"www.example.com/xyz");
	target.Length = 15 * sizeof(WCHAR);
	status = InitializeSecurityContextW(&cred, NULL, &target, 0x8100 /* stream, allocate memory */, 0, 0, NULL, 0,
					    &context, &desc, &attrs, &expiry);
	CHECK(status == 0x90312 /* continue */ && buffer.cbBuffer > 50, "status %lx, %lu", status, buffer.cbBuffer);
	if (status == 0x90312) {
		ULONG i, found = 0;

		hello = buffer.pvBuffer;
		CHECK(hello[0] == 0x16 && hello[1] == 3, "%x %x", hello[0], hello[1]);
		for (i = 0; i + 16 < buffer.cbBuffer; i++)
			if (RtlCompareMemory(hello + i, "www.example.com", 15) == 15 && hello[i + 15] != '/')
				found++;
		CHECK(found == 1, "%lu", found);
		FreeContextBuffer(buffer.pvBuffer);
		DeleteSecurityContext(&context);
	}
	FreeCredentialsHandle(&cred);
}

static void test_entropy(void)
{
	void *source = NULL;
	NTSTATUS status;
	KEVENT event;

	CHECK(!CngGetFipsAlgorithmMode());
	KeInitializeEvent(&event, NotificationEvent, FALSE);
	CHECK(!BCryptRegisterConfigChangeNotify(&event));
	CHECK(!BCryptUnregisterConfigChangeNotify(&event));
	status = EntropyRegisterSource(&source, 1, L"test");
	CHECK(!status && source, "status %lx", status);
	status = EntropyProvideData(source, (UCHAR *)"12345", 5, 1000);
	CHECK(!status, "status %lx", status);
	status = EntropyUnregisterSource(source);
	CHECK(!status, "status %lx", status);
	status = EntropyProvideData(source, (UCHAR *)"12345", 5, 1000);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	CHECK(!NT_SUCCESS(EntropyUnregisterSource(source)));
}

const struct test lib_tests[] = {
	{ "test_hid", test_hid },
	{ "test_usb", test_usb },
	{ "test_registers", test_registers },
	{ "test_accounts", test_accounts },
	{ "test_sspi", test_sspi },
	{ "test_entropy", test_entropy },
	{ NULL }
};
