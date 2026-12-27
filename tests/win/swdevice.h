/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Declarations for software devices and queries for device objects, which MinGW doesn't have.  They follow
 * Microsoft's documentation, and all functions are looked up at run time. */
#ifndef TEST_SWDEVICE_H
#define TEST_SWDEVICE_H

#include <windows.h>
#include <devpropdef.h>

typedef struct test_swdevice *HSWDEVICE;

enum { SWCapRemovable = 1, SWCapSilentInstall = 2, SWCapNoDisplayInUI = 4, SWCapDriverRequired = 8 };
enum { SWLifetimeHandle, SWLifetimeParentPresent };

typedef struct {
	ULONG cbSize;
	const WCHAR *pszInstanceId, *pszzHardwareIds, *pszzCompatibleIds;
	const GUID *pContainerId;
	ULONG CapabilityFlags;
	const WCHAR *pszDeviceDescription, *pszDeviceLocation;
	const void *pSecurityDescriptor;
} SW_DEVICE_CREATE_INFO;

typedef struct {
	DEVPROPKEY Key;
	int Store;
	const WCHAR *LocaleName;
} TEST_DEVPROPCOMPKEY;

typedef struct {
	TEST_DEVPROPCOMPKEY CompKey;
	DEVPROPTYPE Type;
	ULONG BufferSize;
	void *Buffer;
} TEST_DEVPROPERTY;

typedef void (WINAPI *SW_DEVICE_CREATE_CALLBACK)(HSWDEVICE device, HRESULT hr, void *context, const WCHAR *id);

enum { QueryResultStateChange, QueryResultAdd, QueryResultUpdate, QueryResultRemove };
enum { QueryStateInitialized, QueryStateEnumCompleted, QueryStateAborted, QueryStateClosed };
enum { QueryFlagUpdateResults = 1, QueryFlagAllProperties = 2, QueryFlagAsyncClose = 8 };
enum { ObjectTypeDeviceInterface = 1 };

enum {
	OpExists = 1, OpEquals = 2, OpGreaterThan = 3, OpLessThan = 4, OpGreaterEquals = 5, OpLessEquals = 6,
	OpBeginsWith = 9, OpEndsWith = 10, OpContains = 11,
	OpNot = 0x10000, OpIgnoreCase = 0x20000,
	OpAndOpen = 0x100000, OpAndClose = 0x200000, OpOrOpen = 0x300000, OpOrClose = 0x400000,
	OpNotOpen = 0x500000, OpNotClose = 0x600000,
};

typedef struct {
	int ObjectType;
	const WCHAR *pszObjectId;
	ULONG cPropertyCount;
	const TEST_DEVPROPERTY *pProperties;
} DEV_OBJECT;

typedef struct {
	int Operator;
	TEST_DEVPROPERTY Property;
} DEVPROP_FILTER_EXPRESSION;

typedef struct {
	int Action;
	union {
		int State;
		DEV_OBJECT DeviceObject;
	} Data;
} DEV_QUERY_RESULT_ACTION_DATA;

typedef struct test_query *HDEVQUERY;
typedef void (WINAPI *DEV_QUERY_CALLBACK)(HDEVQUERY query, void *context, const DEV_QUERY_RESULT_ACTION_DATA *data);

#define SWDEVICE_FUNCS(X) \
	X(HRESULT, SwDeviceCreate, (const WCHAR *, const WCHAR *, const SW_DEVICE_CREATE_INFO *, ULONG, \
				    const TEST_DEVPROPERTY *, SW_DEVICE_CREATE_CALLBACK, void *, HSWDEVICE *)) \
	X(void, SwDeviceClose, (HSWDEVICE)) \
	X(HRESULT, SwDeviceSetLifetime, (HSWDEVICE, int)) \
	X(HRESULT, SwDeviceGetLifetime, (HSWDEVICE, int *)) \
	X(HRESULT, SwDevicePropertySet, (HSWDEVICE, ULONG, const TEST_DEVPROPERTY *)) \
	X(HRESULT, SwDeviceInterfaceRegister, (HSWDEVICE, const GUID *, const WCHAR *, ULONG, \
					       const TEST_DEVPROPERTY *, BOOL, WCHAR **)) \
	X(HRESULT, SwDeviceInterfaceSetState, (HSWDEVICE, const WCHAR *, BOOL)) \
	X(HRESULT, SwDeviceInterfacePropertySet, (HSWDEVICE, const WCHAR *, ULONG, const TEST_DEVPROPERTY *)) \
	X(void, SwMemFree, (void *)) \
	X(HRESULT, DevCreateObjectQuery, (int, ULONG, ULONG, const TEST_DEVPROPCOMPKEY *, ULONG, \
					  const DEVPROP_FILTER_EXPRESSION *, DEV_QUERY_CALLBACK, void *, HDEVQUERY *)) \
	X(void, DevCloseObjectQuery, (HDEVQUERY)) \
	X(HRESULT, DevGetObjects, (int, ULONG, ULONG, const TEST_DEVPROPCOMPKEY *, ULONG, \
				   const DEVPROP_FILTER_EXPRESSION *, ULONG *, const DEV_OBJECT **)) \
	X(void, DevFreeObjects, (ULONG, const DEV_OBJECT *))

#define X(ret, name, args) static ret (WINAPI *p##name) args;
SWDEVICE_FUNCS(X)
#undef X

static inline BOOL load_swdevice_funcs(void)
{
	HMODULE module = LoadLibraryA("cfgmgr32.dll");
	BOOL ret = TRUE;

	/* SwDevice* are in this one on Windows, and in both here */
#define X(type, name, args) \
	if (!(p##name = (void *)GetProcAddress(module, #name)) && \
	    !(p##name = (void *)GetProcAddress(LoadLibraryA("api-ms-win-devices-swdevice-l1-1-0.dll"), #name))) \
		ret = FALSE;
	SWDEVICE_FUNCS(X)
#undef X
	return ret;
}

#endif
