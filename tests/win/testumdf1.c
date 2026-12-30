// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver for version 1 of the User-Mode Driver Framework: a COM server whose
 * objects the framework calls.  umdf1.c installs it two times for the same
 * device: the class of the second one is a filter above the first.
 */
#define COBJMACROS
#define WIN32_NO_STATUS
#include <winsock2.h>
#include <windows.h>
#undef WIN32_NO_STATUS
#include <winternl.h>
#include <ntstatus.h>
#include <winioctl.h>
#include <winsmcrd.h>
#include <setupapi.h>
#include <devpropdef.h>
#include <initguid.h>
#include <devpkey.h>
#include <stddef.h>
#include <stdio.h>
#undef CreateSymbolicLink	/* the name of a method */
#include "wudfddi.h"
#include "wudfusb.h"
#include "../usb/device.h"
#include "testumdf1.h"

/* the framework looks at it before it calls the driver */
const UMDF_VERSION_DATA Microsoft_WDF_UMDF_Version = { 1, UMDF_VERSION_NUMBER_MINOR, 0 };

static const GUID interface_guid = UMDF_INTERFACE, event_guid = UMDF_EVENT, remote_guid = UMDF1_REMOTE;
static const GUID reader_guid = UMDF1_READER;
static const GUID driver_clsid = UMDF1_DRIVER, filter_clsid = UMDF1_FILTER, usb_clsid = UMDF1_USB;
static const DEVPROPKEY device_property = { UMDF_PROPERTIES, 2 }, interface_property = { UMDF_PROPERTIES, 3 };

static void check(struct report *report, int ok, int line, const char *what, HRESULT hr)
{
	size_t len;

	report->checks++;
	if (ok)
		return;
	report->failures++;
	len = strlen(report->text);
	snprintf(report->text + len, sizeof(report->text) - len, "%d: %s (%#lx)\n", line, what, hr);
}
#define CHECK(cond) check(report, !!(cond), __LINE__, #cond, hr)

/***** objects with the callbacks *****/

enum callback {
	DRIVER_ENTRY, CLASS_FACTORY,
	/* of a device */
	PNP, HARDWARE, SELF_MANAGED, FILE_CLEANUP, FILE_CLOSE, REMOTE_INTERFACES, WAKE_FROM_S0,
	/* of a queue */
	ON_CREATE, ON_READ, ON_WRITE, ON_IOCTL, ON_DEFAULT, IO_STOP, IO_RESUME, CANCELED_ON_QUEUE, STATE_CHANGE,
	/* of others */
	CLEANUP, CANCEL, COMPLETION, IMPERSONATE, REMOTE_EVENT, REMOTE_REMOVAL,
	READER_COMPLETED, READERS_FAILED,
	CALLBACKS
};
#define HAS(callback) (1 << (callback))

struct callbacks {
	struct iface {
		const void *vtbl;
		struct callbacks *object;
	} ifaces[CALLBACKS];
	ULONG mask;
	LONG refs;
	BOOL old_hardware;		/* HARDWARE is IPnpCallbackHardware */
	void *data;
	void (*destroy)(void *data);
};

struct interface_info {
	const IID *iid;
	const void *vtbl;
};
static const struct interface_info interfaces[CALLBACKS];

static inline struct callbacks *get_callbacks(void *iface)
{
	return ((struct iface *)iface)->object;
}

static HRESULT WINAPI callbacks_QueryInterface(void *iface, REFIID iid, void **out)
{
	struct callbacks *object = get_callbacks(iface);
	const IID *known;
	int i;

	*out = NULL;
	for (i = 0; i < CALLBACKS; i++) {
		known = i == HARDWARE && object->old_hardware ? &IID_IPnpCallbackHardware : interfaces[i].iid;
		if (!(object->mask & HAS(i)) || (!IsEqualGUID(iid, known) && !IsEqualGUID(iid, &IID_IUnknown)))
			continue;
		InterlockedIncrement(&object->refs);
		*out = &object->ifaces[i];
		return S_OK;
	}
	return E_NOINTERFACE;
}

static ULONG WINAPI callbacks_AddRef(void *iface)
{
	return InterlockedIncrement(&get_callbacks(iface)->refs);
}

static ULONG WINAPI callbacks_Release(void *iface)
{
	struct callbacks *object = get_callbacks(iface);
	ULONG refs = InterlockedDecrement(&object->refs);

	if (refs)
		return refs;
	if (object->destroy)
		object->destroy(object->data);
	free(object);
	return 0;
}

static struct callbacks *create_callbacks(ULONG mask, void *data, void (*destroy)(void *))
{
	struct callbacks *object = calloc(1, sizeof(*object));
	int i;

	object->mask = mask;
	object->refs = 1;
	object->data = data;
	object->destroy = destroy;
	for (i = 0; i < CALLBACKS; i++) {
		object->ifaces[i].vtbl = interfaces[i].vtbl;
		object->ifaces[i].object = object;
	}
	return object;
}

/* any of its interfaces will do where the framework asks for others */
static IUnknown *get_unknown(struct callbacks *object)
{
	int i;

	for (i = 0; !(object->mask & HAS(i)); i++)
		;
	return (IUnknown *)&object->ifaces[i];
}

#define IUNKNOWN_METHODS (void *)callbacks_QueryInterface, (void *)callbacks_AddRef, (void *)callbacks_Release

/***** the device *****/

struct device {
	IWDFDevice3 *device;		/* without a reference, it goes with the device */
	IWDFIoQueue *parked, *others;
	IWDFWorkItem *item;
	IWDFIoRequest *later, *cancelable, *held, *insertion;
	ULONG delay;
	BOOL late_queue;		/* the default queue comes when the device is started */
	LONG running, most;
	LONG passed;			/* the filter's requests */
	UCHAR data[64];
	SIZE_T data_size;
	struct umdf_state state;
	struct umdf1_seen seen;
	struct umdf1_params params;
	IWDFRemoteTarget *remote_target;
	struct umdf1_remotes remotes;
	ULONG card_inserted, card_state, card_protocol;
};

struct file {
	ULONG ioctls;
};

/* what happens to a device that is going away can only be told outside of it */
static void log_event(char event)
{
	char text[64] = "";
	DWORD size = sizeof(text) - 2;
	HKEY key;

	if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, UMDF_EVENTS, 0, KEY_READ | KEY_SET_VALUE, &key))
		return;
	RegQueryValueExA(key, "Events", NULL, NULL, (BYTE *)text, &size);
	text[strlen(text)] = event;
	RegSetValueExA(key, "Events", 0, REG_SZ, (const BYTE *)text, strlen(text) + 1);
	RegCloseKey(key);
}

static void destroy_device(void *data)
{
	log_event('D');
	free(data);
}

/***** what doesn't need requests *****/

struct cleanup {
	ULONG calls;
	IWDFObject *object;
	void *context;
	ULONG order;
};
static LONG cleanup_order;

static void WINAPI on_cleanup(IObjectCleanup *iface, IWDFObject *object)
{
	struct cleanup *cleanup = get_callbacks(iface)->data;

	cleanup->calls++;
	cleanup->object = object;
	IWDFObject_RetrieveContext(object, &cleanup->context);
	cleanup->order = InterlockedIncrement(&cleanup_order);
}

static struct IObjectCleanupVtbl cleanup_vtbl = { IUNKNOWN_METHODS, on_cleanup };

static void check_objects(struct report *report, IWDFDriver *driver, IWDFDevice3 *device)
{
	struct cleanup cleanups[3] = { { 0 } }, assigned = { 0 };
	struct callbacks *callbacks[4];
	IWDFObject *objects[3] = { NULL };
	IWDFMemory *memory = NULL, *second = NULL;
	WDFMEMORY_OFFSET offset = { 4, 8 };
	UCHAR buffer[32], *data;
	SIZE_T size = 0;
	void *context;
	HRESULT hr;
	int i;

	for (i = 0; i < 4; i++)
		callbacks[i] = create_callbacks(HAS(CLEANUP), i == 3 ? &assigned : &cleanups[i], NULL);
	/* 0 is the parent of 1, and that of 2 */
	for (i = 0; i < 3; i++) {
		hr = IWDFDriver_CreateWdfObject(driver, get_unknown(callbacks[i]), i ? objects[i - 1] : (IWDFObject *)device,
						&objects[i]);
		CHECK(hr == S_OK && objects[i]);
	}
	context = (void *)1;
	hr = IWDFObject_RetrieveContext(objects[0], &context);
	CHECK(FAILED(hr) && !context);
	hr = IWDFObject_AssignContext(objects[0], (IObjectCleanup *)&callbacks[3]->ifaces[CLEANUP], &size);
	CHECK(hr == S_OK);
	hr = IWDFObject_AssignContext(objects[0], NULL, NULL);
	CHECK(FAILED(hr));
	hr = IWDFObject_RetrieveContext(objects[0], &context);
	CHECK(hr == S_OK && context == &size);

	/* somebody still has a reference */
	IWDFObject_AddRef(objects[1]);
	for (i = 0; i < 3; i++)
		IWDFObject_Release(objects[i]);
	CHECK(!cleanups[0].calls && !cleanups[1].calls && !cleanups[2].calls);
	hr = IWDFObject_DeleteWdfObject(objects[0]);
	CHECK(hr == S_OK);
	CHECK(cleanups[0].calls == 1 && cleanups[1].calls == 1 && cleanups[2].calls == 1 && assigned.calls == 1);
	CHECK(cleanups[0].object == objects[0] && cleanups[1].object == objects[1] && assigned.object == objects[0]);
	CHECK(cleanups[0].context == &size && !cleanups[1].context && assigned.context == &size);
	CHECK(cleanups[2].order < cleanups[1].order && cleanups[1].order < cleanups[0].order);
	IWDFObject_Release(objects[1]);
	/* the framework has let go of them */
	for (i = 0; i < 4; i++) {
		CHECK(callbacks[i]->refs == 1);
		callbacks_Release(get_unknown(callbacks[i]));
	}

	/* the framework deletes these itself */
	hr = IWDFDriver_DeleteWdfObject(driver);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED));
	hr = IWDFDevice3_DeleteWdfObject(device);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED));

	hr = IWDFDriver_CreateWdfMemory(driver, 16, NULL, NULL, &memory);
	CHECK(hr == S_OK);
	CHECK(IWDFMemory_GetSize(memory) == 16);
	data = IWDFMemory_GetDataBuffer(memory, &size);
	CHECK(data && size == 16);
	for (i = 0; i < 32; i++)
		buffer[i] = i;
	hr = IWDFMemory_CopyFromBuffer(memory, 8, buffer, 8);
	CHECK(hr == S_OK && data[8] == 0 && data[15] == 7);
	hr = IWDFMemory_CopyFromBuffer(memory, 9, buffer, 8);
	CHECK(FAILED(hr) && data[15] == 7);
	hr = IWDFMemory_CopyToBuffer(memory, 14, buffer + 20, 2);
	CHECK(hr == S_OK && buffer[20] == 6 && buffer[21] == 7 && buffer[22] == 22);
	hr = IWDFMemory_CopyToBuffer(memory, 17, buffer, 1);
	CHECK(FAILED(hr));
	hr = IWDFDriver_CreatePreallocatedWdfMemory(driver, buffer, sizeof(buffer), NULL, (IWDFObject *)memory, &second);
	CHECK(hr == S_OK && IWDFMemory_GetDataBuffer(second, NULL) == buffer);
	memset(data, 0x55, 16);
	hr = IWDFMemory_CopyFromMemory(second, memory, &offset);
	CHECK(hr == S_OK && buffer[0] == 0x55 && buffer[11] == 0x55 && buffer[12] == 12);
	IWDFMemory_SetBuffer(second, buffer + 1, 5);
	CHECK(IWDFMemory_GetDataBuffer(second, &size) == buffer + 1 && size == 5);
	IWDFMemory_Release(second);
	hr = IWDFMemory_DeleteWdfObject(memory);
	CHECK(hr == S_OK);
	IWDFMemory_Release(memory);
	hr = IWDFDriver_CreateWdfMemory(driver, 0, NULL, NULL, &memory);
	CHECK(FAILED(hr) && !memory);
}

static void check_driver(struct report *report, IWDFDriver *driver)
{
	UMDF_VERSION_DATA version = { 1, 9, 0 };
	WCHAR text[32] = L"";
	IUnknown *unknown;
	HRESULT hr = S_OK;
	DWORD length;

	CHECK(IWDFDriver_IsVersionAvailable(driver, &version));
	version.MinorNumber = 11;
	CHECK(IWDFDriver_IsVersionAvailable(driver, &version));
	version.MinorNumber = 99;
	CHECK(!IWDFDriver_IsVersionAvailable(driver, &version));
	length = 0;
	hr = IWDFDriver_RetrieveVersionString(driver, NULL, &length);
	CHECK(hr == S_OK && length > 4 && length < 32);
	length = 2;
	hr = IWDFDriver_RetrieveVersionString(driver, text, &length);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) && length > 4);
	hr = IWDFDriver_RetrieveVersionString(driver, text, &length);
	CHECK(hr == S_OK && length == wcslen(text) + 1 && !wcsncmp(text, L"1.", 2));
	hr = IWDFDriver_QueryInterface(driver, &IID_IWDFObject, (void **)&unknown);
	CHECK(hr == S_OK);
	IUnknown_Release(unknown);
	hr = IWDFDriver_QueryInterface(driver, &IID_IWDFDevice, (void **)&unknown);
	CHECK(hr == E_NOINTERFACE);
}

static void check_named_store(struct report *report, IWDFNamedPropertyStore *store)
{
	static BYTE bytes[] = { 1, 2, 3, 4, 5 };
	WCHAR *name, *strings[] = { (WCHAR *)L"one", (WCHAR *)L"two" };
	IWDFNamedPropertyStore2 *store2 = NULL;
	PROPVARIANT value;
	DWORD i, count = 0, count2 = 0, found = 0;
	HRESULT hr;

	value.vt = VT_UI4;
	value.ulVal = 4321;
	hr = IWDFNamedPropertyStore_SetNamedValue(store, L"Written", &value);
	CHECK(hr == S_OK);
	value.vt = VT_LPWSTR;
	value.pwszVal = (WCHAR *)L"some text";
	hr = IWDFNamedPropertyStore_SetNamedValue(store, L"Text", &value);
	CHECK(hr == S_OK);
	value.vt = VT_BLOB;
	value.blob.cbSize = sizeof(bytes);
	value.blob.pBlobData = bytes;
	hr = IWDFNamedPropertyStore_SetNamedValue(store, L"Bytes", &value);
	CHECK(hr == S_OK);
	value.vt = VT_VECTOR | VT_LPWSTR;
	value.calpwstr.cElems = 2;
	value.calpwstr.pElems = strings;
	hr = IWDFNamedPropertyStore_SetNamedValue(store, L"Strings", &value);
	CHECK(hr == S_OK);
	value.vt = VT_R8;
	hr = IWDFNamedPropertyStore_SetNamedValue(store, L"Number", &value);
	CHECK(FAILED(hr));

	PropVariantInit(&value);
	hr = IWDFNamedPropertyStore_GetNamedValue(store, L"Written", &value);
	CHECK(hr == S_OK && value.vt == VT_UI4 && value.ulVal == 4321);
	PropVariantClear(&value);
	hr = IWDFNamedPropertyStore_GetNamedValue(store, L"Text", &value);
	CHECK(hr == S_OK && value.vt == VT_LPWSTR && !wcscmp(value.pwszVal, L"some text"));
	PropVariantClear(&value);
	hr = IWDFNamedPropertyStore_GetNamedValue(store, L"Bytes", &value);
	CHECK(hr == S_OK && value.vt == VT_BLOB && value.blob.cbSize == 5 && !memcmp(value.blob.pBlobData, bytes, 5));
	PropVariantClear(&value);
	hr = IWDFNamedPropertyStore_GetNamedValue(store, L"Strings", &value);
	CHECK(hr == S_OK && value.vt == (VT_VECTOR | VT_LPWSTR) && value.calpwstr.cElems == 2 &&
	      !wcscmp(value.calpwstr.pElems[1], L"two"));
	PropVariantClear(&value);
	hr = IWDFNamedPropertyStore_GetNamedValue(store, L"Missing", &value);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));

	hr = IWDFNamedPropertyStore_GetNameCount(store, &count);
	CHECK(hr == S_OK && count >= 4);
	for (i = 0; i < count; i++) {
		hr = IWDFNamedPropertyStore_GetNameAt(store, i, &name);
		CHECK(hr == S_OK);
		if (hr)
			break;
		if (!wcscmp(name, L"Text") || !wcscmp(name, L"Written"))
			found++;
		HeapFree(GetProcessHeap(), 0, name);
	}
	CHECK(found == 2);
	hr = IWDFNamedPropertyStore_GetNameAt(store, count, &name);
	CHECK(FAILED(hr));
	hr = IWDFNamedPropertyStore_QueryInterface(store, &IID_IWDFNamedPropertyStore2, (void **)&store2);
	if (hr)
		return;
	hr = IWDFNamedPropertyStore2_DeleteNamedValue(store2, L"Text");
	CHECK(hr == S_OK);
	hr = IWDFNamedPropertyStore2_GetNameCount(store2, &count2);
	CHECK(hr == S_OK && count2 == count - 1);
	IWDFNamedPropertyStore2_Release(store2);
}

/* the handles that a driver gets are not as small as those of a program */
static void check_sockets(struct report *report)
{
	struct sockaddr_in address = { AF_INET };
	struct timeval timeout = { 2, 0 };
	int length = sizeof(address);
	SOCKET server, client, peer;
	HRESULT hr = S_OK;
	WSADATA data;
	char byte = 0;
	fd_set set;

	CHECK(!WSAStartup(0x202, &data));
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	server = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(!bind(server, (struct sockaddr *)&address, sizeof(address)) && !listen(server, 1));
	CHECK(!getsockname(server, (struct sockaddr *)&address, &length));
	client = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(!connect(client, (struct sockaddr *)&address, sizeof(address)));

	FD_ZERO(&set);
	FD_SET(server, &set);
	CHECK(select(0, &set, NULL, NULL, &timeout) == 1);
	CHECK(FD_ISSET(server, &set));
	peer = accept(server, NULL, NULL);
	CHECK(peer != INVALID_SOCKET);
	CHECK(send(client, "x", 1, 0) == 1);
	CHECK(recv(peer, &byte, 1, 0) == 1 && byte == 'x');
	closesocket(peer);
	closesocket(client);
	closesocket(server);
	WSACleanup();
}

static void check_stores(struct report *report, IWDFDevice3 *device)
{
	static const WCHAR text[] = L"written by the driver";
	WDF_PROPERTY_STORE_ROOT root = { sizeof(root) };
	WDF_PROPERTY_STORE_DISPOSITION disposition = 0;
	IWDFUnifiedPropertyStoreFactory *unified_factory;
	IWDFPropertyStoreFactory *factory;
	IWDFUnifiedPropertyStore *unified;
	IWDFNamedPropertyStore2 *store2;
	IWDFNamedPropertyStore *store;
	WCHAR buffer[100], id[100];
	PROPVARIANT value;
	DEVPROPTYPE type;
	ULONG size;
	DWORD length = 100;
	HRESULT hr;

	/* a key for each driver */
	hr = IWDFDevice3_RetrieveDevicePropertyStore(device, NULL, WdfPropertyStoreCreateIfMissing, &store, &disposition);
	CHECK(hr == S_OK && (disposition == CreatedNewStore || disposition == OpenedExistingStore));
	if (!hr) {
		check_named_store(report, store);
		IWDFNamedPropertyStore_Release(store);
	}
	hr = IWDFDevice3_RetrieveDevicePropertyStore(device, NULL, WdfPropertyStoreNormal, &store, &disposition);
	CHECK(hr == S_OK && disposition == OpenedExistingStore);
	if (!hr)
		IWDFNamedPropertyStore_Release(store);
	hr = IWDFDevice3_RetrieveDevicePropertyStore(device, L"nobody", WdfPropertyStoreNormal, &store, NULL);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));

	/* what more versions of the framework can do */
	hr = IWDFDevice3_QueryInterface(device, &IID_IWDFPropertyStoreFactory, (void **)&factory);
	CHECK(hr == S_OK);
	root.RootClass = WdfPropertyStoreRootClassHardwareKey;
	root.Qualifier.HardwareKey.ServiceName = WDF_PROPERTY_STORE_HARDWARE_KEY_ROOT;
	hr = IWDFPropertyStoreFactory_RetrieveDevicePropertyStore(factory, &root, WdfPropertyStoreNormal, KEY_READ, NULL,
								  &store2, NULL);
	CHECK(hr == S_OK);
	if (!hr) {
		hr = IWDFNamedPropertyStore2_GetNamedValue(store2, L"FromInf", &value);
		CHECK(hr == S_OK && value.vt == VT_UI4 && value.ulVal == 0x1234);
		IWDFNamedPropertyStore2_Release(store2);
	}
	root.RootClass = WdfPropertyStoreRootClassSoftwareKey;
	hr = IWDFPropertyStoreFactory_RetrieveDevicePropertyStore(factory, &root, WdfPropertyStoreNormal, KEY_READ, NULL,
								  &store2, NULL);
	CHECK(hr == S_OK);
	if (!hr) {
		hr = IWDFNamedPropertyStore2_GetNamedValue(store2, L"DriverDesc", &value);
		CHECK(hr == S_OK && value.vt == VT_LPWSTR && !wcscmp(value.pwszVal, L"LSW test device"));
		PropVariantClear(&value);
		IWDFNamedPropertyStore2_Release(store2);
	}
	root.RootClass = WdfPropertyStoreRootClassDeviceInterfaceKey;
	root.Qualifier.DeviceInterfaceKey.InterfaceGUID = &interface_guid;
	root.Qualifier.DeviceInterfaceKey.ReferenceString = NULL;
	hr = IWDFPropertyStoreFactory_RetrieveDevicePropertyStore(factory, &root, WdfPropertyStoreCreateIfMissing,
								  KEY_QUERY_VALUE | KEY_SET_VALUE, L"Below", &store2,
								  &disposition);
	CHECK(hr == S_OK);
	if (!hr) {
		value.vt = VT_UI4;
		value.ulVal = 77;
		hr = IWDFNamedPropertyStore2_SetNamedValue(store2, L"Value", &value);
		CHECK(hr == S_OK);
		IWDFNamedPropertyStore2_Release(store2);
	}
	IWDFPropertyStoreFactory_Release(factory);

	hr = IWDFDevice3_RetrieveDeviceInstanceId(device, id, &length);
	CHECK(hr == S_OK && length == wcslen(id) + 1 && !wcsnicmp(id, L"ROOT\\LSWUMDF1\\", 14));
	hr = IWDFDevice3_QueryInterface(device, &IID_IWDFUnifiedPropertyStoreFactory, (void **)&unified_factory);
	CHECK(hr == S_OK);
	root.RootClass = WdfPropertyStoreRootClassHardwareKey;
	root.Qualifier.HardwareKey.ServiceName = NULL;
	hr = IWDFUnifiedPropertyStoreFactory_RetrieveUnifiedDevicePropertyStore(unified_factory, &root, &unified);
	CHECK(hr == S_OK);
	if (!hr) {
		hr = IWDFUnifiedPropertyStore_GetPropertyData(unified, &DEVPKEY_Device_InstanceId, 0, 0, 4, buffer, &size,
							      &type);
		CHECK(hr == HRESULT_FROM_NT(STATUS_BUFFER_TOO_SMALL) && size == length * sizeof(WCHAR));
		hr = IWDFUnifiedPropertyStore_GetPropertyData(unified, &DEVPKEY_Device_InstanceId, 0, 0, sizeof(buffer), buffer,
							      &size, &type);
		CHECK(hr == S_OK && type == DEVPROP_TYPE_STRING && !wcsicmp(buffer, id));
		hr = IWDFUnifiedPropertyStore_SetPropertyData(unified, &device_property, 0, 0, DEVPROP_TYPE_STRING, sizeof(text),
							      (void *)text);
		CHECK(hr == S_OK);
		IWDFUnifiedPropertyStore_Release(unified);
	}
	root.RootClass = WdfPropertyStoreRootClassDeviceInterfaceKey;
	root.Qualifier.DeviceInterfaceKey.InterfaceGUID = &interface_guid;
	root.Qualifier.DeviceInterfaceKey.ReferenceString = NULL;
	hr = IWDFUnifiedPropertyStoreFactory_RetrieveUnifiedDevicePropertyStore(unified_factory, &root, &unified);
	CHECK(hr == S_OK);
	if (!hr) {
		hr = IWDFUnifiedPropertyStore_SetPropertyData(unified, &interface_property, 0, 0, DEVPROP_TYPE_STRING, sizeof(text),
							      (void *)text);
		CHECK(hr == S_OK);
		IWDFUnifiedPropertyStore_Release(unified);
	}
	IWDFUnifiedPropertyStoreFactory_Release(unified_factory);
}

static void check_device(struct report *report, IWDFDriver *driver, IWDFDevice3 *device)
{
	IWDFDriver *same = NULL;
	IWDFIoTarget *target = NULL;
	IWDFFile *file = (IWDFFile *)1;
	ULONG registers[4] = { 1, 2, 3, 4 }, value = 0;
	WCHAR name[100];
	DWORD length = 0;
	HRESULT hr = S_OK;

	IWDFDevice3_GetDriver(device, &same);
	CHECK(same == driver);
	IWDFDriver_Release(same);
	IWDFDevice3_GetDefaultIoTarget(device, &target);
	CHECK(target != NULL);
	IWDFIoTarget_GetTargetFile(target, &file);
	CHECK(!file);
	hr = IWDFIoTarget_DeleteWdfObject(target);
	CHECK(FAILED(hr));
	IWDFIoTarget_Release(target);

	hr = IWDFDevice3_RetrieveDeviceName(device, NULL, &length);
	CHECK(hr == S_OK && length > 10 && length < 100);
	hr = IWDFDevice3_RetrieveDeviceName(device, name, &length);
	CHECK(hr == S_OK && length == wcslen(name) + 1);

	CHECK(IWDFDevice3_GetPnpState(device, WdfPnpStateNotDisableable) != WdfTrue);
	IWDFDevice3_SetPnpState(device, WdfPnpStateDontDisplayInUI, WdfTrue);
	IWDFDevice3_CommitPnpState(device);
	CHECK(IWDFDevice3_GetPnpState(device, WdfPnpStateDontDisplayInUI) == WdfTrue);
	IWDFDevice3_SetPnpState(device, WdfPnpStateDontDisplayInUI, WdfFalse);
	IWDFDevice3_CommitPnpState(device);

	/* memory looks the same as registers that are mapped */
	CHECK(IWDFDevice3_ReadFromHardware(device, WdfDeviceHwAccessTargetTypeRegister, WdfDeviceHwAccessTargetSizeUlong,
					   &registers[2], NULL, 0) == 3);
	IWDFDevice3_WriteToHardware(device, WdfDeviceHwAccessTargetTypeRegister, WdfDeviceHwAccessTargetSizeUshort,
				    &registers[1], 0x12345, NULL, 0);
	CHECK(registers[1] == 0x2345);
	value = 9;
	IWDFDevice3_WriteToHardware(device, WdfDeviceHwAccessTargetTypeRegisterBuffer, WdfDeviceHwAccessTargetSizeUlong,
				    &registers[3], 0, &value, 1);
	CHECK(registers[3] == 9);
}

static HANDLE interrupt_handled;
static IWDFInterrupt *the_interrupt;

static BOOLEAN WINAPI on_isr(IWDFInterrupt *interrupt, ULONG message, ULONG reserved)
{
	return FALSE;
}

static void WINAPI on_interrupt_work(IWDFInterrupt *interrupt, IWDFObject *object)
{
	/* it's for the device */
	if (interrupt == the_interrupt && object == (IWDFObject *)IWDFInterrupt_GetDevice(interrupt))
		SetEvent(interrupt_handled);
}

/* The device has none, so it never comes, but everything else is there. */
static void check_interrupt(struct report *report, IWDFDevice3 *device)
{
	WUDF_INTERRUPT_CONFIG config = { sizeof(config) };
	WDF_INTERRUPT_INFO info = { sizeof(info) };
	IWDFInterrupt *interrupt = NULL;
	HRESULT hr;

	hr = IWDFDevice3_CreateInterrupt(device, &config, &interrupt);
	CHECK(FAILED(hr) && !interrupt);
	config.OnInterruptIsr = on_isr;
	config.OnInterruptWorkItem = on_interrupt_work;
	config.AutomaticSerialization = TRUE;
	hr = IWDFDevice3_CreateInterrupt(device, &config, &interrupt);
	CHECK(hr == S_OK && interrupt);
	if (hr)
		return;
	CHECK(IWDFInterrupt_GetDevice(interrupt) == device);
	info.Vector = 1;
	IWDFInterrupt_GetInfo(interrupt, &info);
	CHECK(!info.Vector && !info.MessageSignaled);
	IWDFInterrupt_SetPolicy(interrupt, WdfIrqPolicyAllCloseProcessors, WdfIrqPriorityHigh, 0);
	IWDFInterrupt_AcquireInterruptLock(interrupt);
	IWDFInterrupt_ReleaseInterruptLock(interrupt);
	CHECK(IWDFInterrupt_TryToAcquireInterruptLock(interrupt));
	IWDFInterrupt_ReleaseInterruptLock(interrupt);

	interrupt_handled = CreateEventA(NULL, FALSE, FALSE, NULL);
	the_interrupt = interrupt;
	CHECK(IWDFInterrupt_QueueWorkItemForIsr(interrupt));
	CHECK(!WaitForSingleObject(interrupt_handled, 5000));
	CloseHandle(interrupt_handled);
	/* it stays with the device */
	IWDFInterrupt_Release(interrupt);
}

/***** requests *****/

struct thread {
	struct device *context;
	IWDFIoRequest *request;
	WCHAR path[200];
};

static void start_thread(LPTHREAD_START_ROUTINE function, struct device *context, IWDFIoRequest *request);
static DWORD WINAPI check_targets(void *arg);
static DWORD WINAPI pass_on(void *arg);
static DWORD WINAPI change_remote(void *arg);

static WCHAR *get_file_name(IWDFFile *file)
{
	static __thread WCHAR name[100];
	DWORD length = 100;

	if (IWDFFile_RetrieveFileName(file, name, &length))
		name[0] = 0;
	return name;
}

static void WINAPI work(IWDFWorkItem *item)
{
	struct device *context = NULL;
	IWDFObject *parent = IWDFWorkItem_GetParentObject(item);

	IWDFObject_RetrieveContext(parent, (void **)&context);
	Sleep(context->delay);
	IWDFIoRequest_Complete(context->later, S_OK);
	IWDFIoRequest_Release(context->later);
}

static void WINAPI on_impersonate(IImpersonateCallback *iface, void *context)
{
	struct umdf_client *client = context;
	DWORD size = sizeof(client->user) / sizeof(WCHAR);
	HANDLE token;

	client->calls++;
	if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token))
		return;
	GetTokenInformation(token, TokenImpersonationLevel, &client->level, sizeof(client->level), &size);
	CloseHandle(token);
	size = sizeof(client->user) / sizeof(WCHAR);
	GetUserNameW(client->user, &size);
}

static struct IImpersonateCallbackVtbl impersonate_vtbl = { IUNKNOWN_METHODS, on_impersonate };

static HRESULT impersonate(IWDFIoRequest *request, ULONG level, struct umdf_client *client)
{
	struct callbacks *callbacks = create_callbacks(HAS(IMPERSONATE), NULL, NULL);
	HANDLE token;

	memset(client, 0, sizeof(*client));
	client->status = IWDFIoRequest_Impersonate(request, level,
						   (IImpersonateCallback *)&callbacks->ifaces[IMPERSONATE], client);
	client->pid = IWDFIoRequest_GetRequestorProcessId(request);
	client->after = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token);
	callbacks_Release(get_unknown(callbacks));
	return S_OK;
}

static void WINAPI on_cancel(IRequestCallbackCancel *iface, IWDFIoRequest *request)
{
	struct device *context = get_callbacks(iface)->data;

	if (InterlockedCompareExchangePointer((void **)&context->insertion, NULL, request) == request) {
		IWDFIoRequest_Release(request);
	} else {
		context->seen.canceled++;
		if (InterlockedExchangePointer((void **)&context->cancelable, NULL))
			IWDFIoRequest_Release(request);
	}
	IWDFIoRequest_Complete(request, HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));
}

static struct IRequestCallbackCancelVtbl cancel_vtbl = { IUNKNOWN_METHODS, on_cancel };

/* The request itself goes through queues that are made for this. */
static void WINAPI on_state_change(IQueueCallbackStateChange *iface, IWDFIoQueue *queue, WDF_IO_QUEUE_STATE state)
{
	WDF_IO_QUEUE_STATE *ret = get_callbacks(iface)->data;

	*ret = state | 0x100;
}

static struct IQueueCallbackStateChangeVtbl state_change_vtbl = { IUNKNOWN_METHODS, on_state_change };

static void check_queues(struct report *report, IWDFDevice3 *device, IWDFIoRequest *request)
{
	struct callbacks *reads = create_callbacks(HAS(ON_READ), NULL, NULL), *callbacks;
	IWDFIoQueue *queue = NULL, *second = NULL, *third = NULL, *current;
	IWDFIoRequest *next = NULL;
	IWDFIoRequest2 *request2;
	WDF_IO_QUEUE_STATE state, seen = 0;
	IWDFDevice *same = NULL;
	ULONG queued, owned;
	IWDFFile *file;
	HRESULT hr;

	callbacks = create_callbacks(HAS(STATE_CHANGE), &seen, NULL);
	hr = IWDFDevice3_CreateIoQueue(device, NULL, FALSE, WdfIoQueueDispatchSequential, FALSE, FALSE, &queue);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_BAD_CONFIGURATION));
	hr = IWDFDevice3_CreateIoQueue(device, get_unknown(reads), FALSE, WdfIoQueueDispatchManual, FALSE, FALSE, &queue);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_BAD_CONFIGURATION));
	CHECK(reads->refs == 1);
	hr = IWDFDevice3_CreateIoQueue(device, get_unknown(callbacks), FALSE, WdfIoQueueDispatchManual, FALSE, FALSE, &queue);
	CHECK(hr == S_OK);
	hr = IWDFDevice3_CreateIoQueue(device, NULL, FALSE, WdfIoQueueDispatchManual, FALSE, FALSE, &second);
	CHECK(hr == S_OK && queue != second);
	hr = IWDFDevice3_CreateIoQueue(device, get_unknown(reads), FALSE, WdfIoQueueDispatchParallel, FALSE, FALSE, &third);
	CHECK(hr == S_OK);
	IWDFIoQueue_GetDevice(queue, &same);
	CHECK(same == (IWDFDevice *)device);
	IWDFDevice_Release(same);

	hr = IWDFIoQueue_RetrieveNextRequest(queue, &next);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_NO_MORE_ITEMS) && !next);
	state = IWDFIoQueue_GetState(queue, &queued, &owned);
	CHECK((state & (WdfIoQueueAcceptRequests | WdfIoQueueDispatchRequests | WdfIoQueueNoRequests | WdfIoQueueDriverNoRequests))
	      == (WdfIoQueueAcceptRequests | WdfIoQueueDispatchRequests | WdfIoQueueNoRequests | WdfIoQueueDriverNoRequests));
	CHECK(!queued && !owned);

	/* it was not in a manual queue */
	IWDFIoRequest_QueryInterface(request, &IID_IWDFIoRequest2, (void **)&request2);
	hr = IWDFIoRequest2_Requeue(request2);
	CHECK(FAILED(hr));
	hr = IWDFIoRequest_ForwardToIoQueue(request, queue);
	CHECK(hr == S_OK);
	state = IWDFIoQueue_GetState(queue, &queued, &owned);
	CHECK(!(state & WdfIoQueueNoRequests) && queued == 1 && !owned);

	/* it gets no requests while it is stopped, but keeps what it has */
	IWDFIoQueue_Stop(queue, (IQueueCallbackStateChange *)&callbacks->ifaces[STATE_CHANGE]);
	CHECK((seen & 0x100) && !(seen & WdfIoQueueDispatchRequests));
	hr = IWDFIoQueue_RetrieveNextRequest(queue, &next);
	CHECK(hr == HRESULT_FROM_NT(0xc0200203) && !next);	/* STATUS_WDF_PAUSED */
	IWDFIoQueue_Start(queue);
	IWDFIoRequest_GetFileObject(request, &file);
	hr = IWDFIoQueue_RetrieveNextRequestByFileObject(queue, file, &next);
	CHECK(hr == S_OK && next == request);
	IWDFFile_Release(file);
	if (next)
		IWDFIoRequest_Release(next);
	next = NULL;
	IWDFIoQueue_GetState(queue, &queued, &owned);
	CHECK(!queued && owned == 1);
	hr = IWDFIoRequest2_Requeue(request2);
	CHECK(hr == S_OK);
	hr = IWDFIoQueue_RetrieveNextRequest(queue, &next);
	CHECK(hr == S_OK && next == request);
	if (next)
		IWDFIoRequest_Release(next);
	hr = IWDFIoRequest_ForwardToIoQueue(request, queue);
	CHECK(FAILED(hr));	/* that would be Requeue() */
	hr = IWDFIoRequest_ForwardToIoQueue(request, second);
	CHECK(hr == S_OK);
	hr = IWDFIoQueue_RetrieveNextRequest(second, &next);
	CHECK(hr == S_OK && next == request);
	if (next)
		IWDFIoRequest_Release(next);
	IWDFIoRequest_GetIoQueue(request, &current);
	CHECK(current == second);
	IWDFIoQueue_Release(current);

	/* nothing gets in any more */
	IWDFIoQueue_PurgeSynchronously(queue);
	state = IWDFIoQueue_GetState(queue, NULL, NULL);
	CHECK(!(state & WdfIoQueueAcceptRequests));
	hr = IWDFIoRequest_ForwardToIoQueue(request, queue);
	CHECK(FAILED(hr));
	IWDFIoQueue_Start(queue);
	seen = 0;
	IWDFIoQueue_Drain(queue, (IQueueCallbackStateChange *)&callbacks->ifaces[STATE_CHANGE]);
	CHECK(seen & 0x100);
	IWDFIoRequest2_Release(request2);
	hr = IWDFIoQueue_DeleteWdfObject(queue);
	CHECK(hr == S_OK);
	IWDFIoQueue_Release(queue);
	CHECK(callbacks->refs == 1);
	CHECK(reads->refs == 2);
	IWDFIoQueue_DeleteWdfObject(third);
	IWDFIoQueue_Release(third);
	CHECK(reads->refs == 1);
	IWDFIoQueue_Release(second);
	callbacks_Release(get_unknown(callbacks));
	callbacks_Release(get_unknown(reads));
}

static HRESULT smart_card(struct device *context, ULONG code, const UCHAR *in, SIZE_T in_size, UCHAR *out, SIZE_T out_size,
			  SIZE_T *size)
{
	static const UCHAR atr[] = { UMDF1_ATR };
	const void *value = NULL;
	ULONG param = 0;
	SIZE_T i;

	if (in_size >= 4)
		memcpy(&param, in, 4);
	switch (code) {
	case IOCTL_SMARTCARD_GET_ATTRIBUTE:
		if (param == SCARD_ATTR_VENDOR_NAME)
			value = UMDF1_READER_VENDOR, *size = strlen(value);
		else if (param == SCARD_ATTR_VENDOR_IFD_TYPE)
			value = UMDF1_READER_TYPE, *size = strlen(value);
		else if (param == SCARD_ATTR_ATR_STRING && context->card_state >= SCARD_NEGOTIABLE)
			value = atr, *size = sizeof(atr);
		break;
	case IOCTL_SMARTCARD_GET_STATE:
		if (!context->card_state)
			context->card_state = SCARD_ABSENT;
		value = &context->card_state, *size = 4;
		break;
	case IOCTL_SMARTCARD_POWER:
		if (!context->card_inserted)
			return HRESULT_FROM_WIN32(ERROR_NO_MEDIA_IN_DRIVE);
		context->card_state = param == SCARD_POWER_DOWN ? SCARD_SWALLOWED : SCARD_NEGOTIABLE;
		if (param == SCARD_POWER_DOWN)
			return S_OK;
		value = atr, *size = sizeof(atr);
		break;
	case IOCTL_SMARTCARD_SET_PROTOCOL:
		if (context->card_state != SCARD_NEGOTIABLE)
			return HRESULT_FROM_WIN32(ERROR_NOT_READY);
		if (!(param & SCARD_PROTOCOL_Tx))
			break;
		context->card_state = SCARD_SPECIFIC;
		context->card_protocol = param & SCARD_PROTOCOL_T1 ? SCARD_PROTOCOL_T1 : SCARD_PROTOCOL_T0;
		value = &context->card_protocol, *size = 4;
		break;
	case IOCTL_SMARTCARD_TRANSMIT:
		if (context->card_state <= SCARD_ABSENT)
			return HRESULT_FROM_WIN32(ERROR_NO_MEDIA_IN_DRIVE);
		if (context->card_state != SCARD_SPECIFIC || param != context->card_protocol || in_size < sizeof(SCARD_IO_REQUEST))
			return HRESULT_FROM_WIN32(ERROR_IO_DEVICE);
		if (out_size < in_size + 2)
			return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
		/* the card sends everything back, without the header in the reverse order */
		for (i = 0; i < in_size; i++)
			out[i] = i < sizeof(SCARD_IO_REQUEST) ? in[i] : in[in_size - 1 - i + sizeof(SCARD_IO_REQUEST)];
		out[in_size] = 0x90;
		out[in_size + 1] = 0;
		*size = in_size + 2;
		return S_OK;
	}
	if (!value)
		return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
	if (out_size < *size)
		return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
	memcpy(out, value, *size);
	return S_OK;
}

static HRESULT device_control(struct device *context, IWDFIoQueue *queue, IWDFIoRequest *request, ULONG code,
			      SIZE_T in_size, SIZE_T out_size, SIZE_T *size, BOOL *pending)
{
	IWDFMemory *in_memory = NULL, *out_memory = NULL;
	UCHAR *in = NULL, *out = NULL;
	IWDFIoRequest3 *request3 = NULL;
	struct file *file_context = NULL;
	SIZE_T i, n;
	ULONG code2, queued;
	IWDFIoRequest *next;
	struct umdf_file info;
	struct callbacks *callbacks;
	struct umdf_client client;
	IWDFFile *file = NULL;
	HRESULT hr = S_OK;
	ULONG value;

	IWDFIoRequest_GetDeviceIoControlParameters(request, &code2, &i, &n);
	if (code2 != code || i != in_size || n != out_size || IWDFIoRequest_GetType(request) != WdfRequestDeviceIoControl)
		return E_UNEXPECTED;
	IWDFIoRequest_GetInputMemory(request, &in_memory);
	if (in_memory) {
		in = IWDFMemory_GetDataBuffer(in_memory, &n);
		if (n != in_size)
			hr = E_UNEXPECTED;
		IWDFMemory_Release(in_memory);
	}
	IWDFIoRequest_GetOutputMemory(request, &out_memory);
	if (out_memory) {
		out = IWDFMemory_GetDataBuffer(out_memory, &n);
		if (n != out_size)
			hr = E_UNEXPECTED;
	}
	if (hr || (in_size && !in) || (out_size && !out)) {
		hr = E_UNEXPECTED;
		goto done;
	}
	IWDFIoRequest_GetFileObject(request, &file);
	if (file)
		IWDFFile_RetrieveContext(file, (void **)&file_context);
	if (file_context)
		file_context->ioctls++;

	switch (code) {
	case IOCTL_UMDF_STATE:
		*size = min(out_size, sizeof(context->state));
		hr = IWDFMemory_CopyFromBuffer(out_memory, 0, &context->state, *size);
		break;
	case IOCTL_UMDF_ECHO:
		if (!in_size || out_size < in_size) {
			hr = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
			break;
		}
		for (i = 0; i < in_size; i++)
			out[i] = ~in[i];
		*size = in_size;
		break;
	case IOCTL_UMDF_NEITHER:
		for (i = 0; i < min(in_size, out_size); i++)
			out[i] = in[i] + 1;
		*size = i;
		break;
	case IOCTL_UMDF_DIRECT:
		for (i = 0; i < out_size; i++)
			out[i]++;
		*size = out_size;
		break;
	case IOCTL_UMDF_IN_DIRECT:
		for (i = 0; i < out_size; i++)
			*size += out[i] == in[0];
		break;
	case IOCTL_UMDF_PARK:
		hr = IWDFIoRequest_ForwardToIoQueue(request, context->parked);
		*pending = !hr;
		break;
	case IOCTL_UMDF_RELEASE:
		hr = IWDFIoQueue_RetrieveNextRequest(context->parked, &next);
		if (hr)
			break;
		IWDFIoRequest_CompleteWithInformation(next, S_OK, 0);
		IWDFIoRequest_Release(next);
		IWDFIoQueue_GetState(context->parked, &queued, NULL);
		hr = IWDFMemory_CopyFromBuffer(out_memory, 0, &queued, sizeof(queued));
		*size = sizeof(queued);
		break;
	case IOCTL_UMDF_LATER:
		context->delay = *(ULONG *)in;
		context->later = request;
		IWDFIoRequest_AddRef(request);
		*pending = TRUE;
		IWDFWorkItem_Enqueue(context->item);
		break;
	case IOCTL_UMDF_FILE:
		memset(&info, 0, sizeof(info));
		info.ioctls = file_context ? file_context->ioctls : 0;
		lstrcpynW(info.name, get_file_name(file), sizeof(info.name) / sizeof(WCHAR));
		*size = sizeof(info);
		hr = IWDFMemory_CopyFromBuffer(out_memory, 0, &info, sizeof(info));
		break;
	case IOCTL_UMDF_IMPERSONATE:
		hr = impersonate(request, *(ULONG *)in, &client);
		*size = sizeof(client);
		if (!hr)
			hr = IWDFMemory_CopyFromBuffer(out_memory, 0, &client, sizeof(client));
		break;
	case IOCTL_UMDF_TARGET:
		if (out_size < sizeof(struct report)) {
			hr = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
			break;
		}
		start_thread(check_targets, context, request);
		*pending = TRUE;
		break;
	case IOCTL_UMDF1_PASS_ON:
		if (!wcscmp(get_file_name(file), L"\\passed")) {
			*size = sizeof(L"passed");
			hr = IWDFMemory_CopyFromBuffer(out_memory, 0, (void *)L"passed", sizeof(L"passed"));
			break;
		}
		start_thread(pass_on, context, request);
		*pending = TRUE;
		break;
	case IOCTL_UMDF_EVENT:
		hr = IWDFDevice3_PostEvent(context->device, &event_guid, WdfEventBroadcast, in, in_size);
		break;
	case IOCTL_UMDF1_BUFFERS:
		for (i = 0; i < out_size; i++)
			out[i] = 0xee;
		for (i = 0; i < in_size; i++)
			if (in[i] == 0xee)
				hr = E_FAIL;
		break;
	case IOCTL_UMDF1_OVERLAP:
		value = InterlockedIncrement(&context->running);
		Sleep(100);
		value = max(value, context->running);
		InterlockedDecrement(&context->running);
		hr = IWDFMemory_CopyFromBuffer(out_memory, 0, &value, sizeof(value));
		*size = sizeof(value);
		break;
	case IOCTL_UMDF1_CANCELABLE:
		callbacks = create_callbacks(HAS(CANCEL), context, NULL);
		context->cancelable = request;
		IWDFIoRequest_AddRef(request);
		*pending = TRUE;
		IWDFIoRequest_MarkCancelable(request, (IRequestCallbackCancel *)&callbacks->ifaces[CANCEL]);
		callbacks_Release(get_unknown(callbacks));
		break;
	case IOCTL_UMDF1_HOLD:
		context->held = request;
		*pending = TRUE;
		break;
	case IOCTL_UMDF1_REMOTE:
		start_thread(change_remote, context, request);
		*pending = TRUE;
		break;
	case IOCTL_UMDF1_UNMARK:
		if (!(next = InterlockedExchangePointer((void **)&context->cancelable, NULL))) {
			hr = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
			break;
		}
		if (!(hr = IWDFIoRequest_UnmarkCancelable(next)))
			IWDFIoRequest_CompleteWithInformation(next, S_OK, 7);
		IWDFIoRequest_Release(next);
		break;
	case IOCTL_UMDF1_QUEUES:
		check_queues((struct report *)out, context->device, request);
		*size = sizeof(struct report);
		break;
	case IOCTL_UMDF1_ERROR:
		hr = *(HRESULT *)in;
		*size = 5;
		break;
	case IOCTL_UMDF1_SEEN:
		*size = sizeof(context->seen);
		hr = IWDFMemory_CopyFromBuffer(out_memory, 0, &context->seen, sizeof(context->seen));
		memset(&context->seen, 0, sizeof(context->seen));
		break;
	case IOCTL_UMDF1_PARAMS:
		IWDFIoRequest_QueryInterface(request, &IID_IWDFIoRequest3, (void **)&request3);
		context->params.is_32bit = IWDFIoRequest3_IsFrom32BitProcess(request3);
		context->params.pid = IWDFIoRequest3_GetRequestorProcessId(request3);
		context->params.mode = IWDFIoRequest3_GetRequestorMode(request3);
		context->params.from_driver = IWDFIoRequest3_IsFromUserModeDriver(request3);
		context->params.io_type = IWDFIoRequest3_GetEffectiveIoType(request3);
		IWDFIoRequest3_Release(request3);
		*size = sizeof(context->params);
		hr = IWDFMemory_CopyFromBuffer(out_memory, 0, &context->params, sizeof(context->params));
		break;
	case IOCTL_UMDF1_CARD:
		/* as real drivers do, it only looks at the card when somebody waits for one */
		context->card_inserted = *(ULONG *)in;
		context->card_state = SCARD_ABSENT;
		if (!context->card_inserted || !(next = InterlockedExchangePointer((void **)&context->insertion, NULL)))
			break;
		context->card_state = SCARD_SWALLOWED;
		if (!IWDFIoRequest_UnmarkCancelable(next))
			IWDFIoRequest_Complete(next, S_OK);
		IWDFIoRequest_Release(next);
		break;
	case IOCTL_SMARTCARD_IS_PRESENT:
		if (context->card_inserted)
			break;
		callbacks = create_callbacks(HAS(CANCEL), context, NULL);
		IWDFIoRequest_AddRef(request);
		if (InterlockedCompareExchangePointer((void **)&context->insertion, request, NULL)) {
			IWDFIoRequest_Release(request);
			hr = HRESULT_FROM_WIN32(ERROR_BUSY);
		} else {
			*pending = TRUE;
			IWDFIoRequest_MarkCancelable(request, (IRequestCallbackCancel *)&callbacks->ifaces[CANCEL]);
		}
		callbacks_Release(get_unknown(callbacks));
		break;
	default:
		if (code >> 16 == FILE_DEVICE_SMARTCARD) {
			hr = smart_card(context, code, in, in_size, out, out_size, size);
			break;
		}
		hr = HRESULT_FROM_WIN32(ERROR_INVALID_FUNCTION);
	}
done:
	if (file)
		IWDFFile_Release(file);
	if (out_memory)
		IWDFMemory_Release(out_memory);
	return hr;
}

static void WINAPI on_ioctl(IQueueCallbackDeviceIoControl *iface, IWDFIoQueue *queue, IWDFIoRequest *request, ULONG code,
			    SIZE_T in_size, SIZE_T out_size)
{
	BOOL pending = FALSE;
	SIZE_T size = 0;
	HRESULT hr;

	hr = device_control(get_callbacks(iface)->data, queue, request, code, in_size, out_size, &size, &pending);
	if (!pending)
		IWDFIoRequest_CompleteWithInformation(request, hr, hr == S_OK || code == IOCTL_UMDF1_ERROR ? size : 0);
}

static void WINAPI on_io_stop(IQueueCallbackIoStop *iface, IWDFIoQueue *queue, IWDFIoRequest *request, ULONG flags)
{
	struct device *context = get_callbacks(iface)->data;

	log_event(request == context->held && flags == WdfRequestStopActionSuspend ? 'I' : '!');
	if (request == context->held)
		IWDFIoRequest_Complete(request, HRESULT_FROM_WIN32(ERROR_RETRY));
}

static struct IQueueCallbackIoStopVtbl io_stop_vtbl = { IUNKNOWN_METHODS, on_io_stop };

static struct IQueueCallbackDeviceIoControlVtbl ioctl_vtbl = { IUNKNOWN_METHODS, on_ioctl };

static void WINAPI on_create(IQueueCallbackCreate *iface, IWDFIoQueue *queue, IWDFIoRequest *request, IWDFFile *file)
{
	struct device *context = get_callbacks(iface)->data;
	USHORT attributes = 0, sharing = 0;
	IWDFIoRequest2 *request2;
	IWDFFile3 *file3;

	InterlockedIncrement((LONG *)&context->state.created);
	if (!wcscmp(get_file_name(file), L"\\denied")) {
		IWDFIoRequest_Complete(request, HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED));
		return;
	}
	IWDFFile_AssignContext(file, NULL, calloc(1, sizeof(struct file)));
	if (!IWDFIoRequest_QueryInterface(request, &IID_IWDFIoRequest2, (void **)&request2)) {
		IWDFIoRequest2_GetCreateParametersEx(request2, &context->params.options, &attributes, &sharing,
						     &context->params.access);
		context->params.attributes = attributes;
		context->params.sharing = sharing;
		IWDFIoRequest2_Release(request2);
	}
	if (!IWDFFile_QueryInterface(file, &IID_IWDFFile3, (void **)&file3)) {
		IWDFFile3_GetInitiatorProcessId(file3, &context->params.initiator);
		IWDFFile3_Release(file3);
	}
	IWDFIoRequest_Complete(request, S_OK);
}

static struct IQueueCallbackCreateVtbl create_vtbl = { IUNKNOWN_METHODS, on_create };

static void WINAPI on_read(IQueueCallbackRead *iface, IWDFIoQueue *queue, IWDFIoRequest *request, SIZE_T size)
{
	struct device *context = get_callbacks(iface)->data;
	IWDFMemory *memory;
	LONGLONG offset;
	SIZE_T same;

	IWDFIoRequest_GetReadParameters(request, &same, &offset, &context->params.read_key);
	context->params.read_size = same;
	context->params.read_offset = offset;
	size = min(size, context->data_size);
	IWDFIoRequest_GetOutputMemory(request, &memory);
	IWDFIoRequest_CompleteWithInformation(request, IWDFMemory_CopyFromBuffer(memory, 0, context->data, size), size);
	IWDFMemory_Release(memory);
}

static struct IQueueCallbackReadVtbl read_vtbl = { IUNKNOWN_METHODS, on_read };

static void WINAPI on_write(IQueueCallbackWrite *iface, IWDFIoQueue *queue, IWDFIoRequest *request, SIZE_T size)
{
	struct device *context = get_callbacks(iface)->data;
	IWDFMemory *memory;
	LONGLONG offset;
	SIZE_T same;

	IWDFIoRequest_GetWriteParameters(request, &same, &offset, &context->params.write_key);
	context->params.write_size = same;
	context->params.write_offset = offset;
	size = min(size, sizeof(context->data));
	IWDFIoRequest_GetInputMemory(request, &memory);
	context->data_size = size;
	IWDFIoRequest_SetInformation(request, size);
	IWDFIoRequest_Complete(request, IWDFMemory_CopyToBuffer(memory, 0, context->data, size));
	IWDFMemory_Release(memory);
}

static struct IQueueCallbackWriteVtbl write_vtbl = { IUNKNOWN_METHODS, on_write };

/* what has no callback of its own */
static void WINAPI on_default(IQueueCallbackDefaultIoHandler *iface, IWDFIoQueue *queue, IWDFIoRequest *request)
{
	struct device *context = get_callbacks(iface)->data;
	FILE_STANDARD_INFORMATION info = { .EndOfFile.QuadPart = 12345 };
	WDF_FILE_INFORMATION_CLASS info_class;
	IWDFIoRequest2 *request2;
	HRESULT hr = S_OK;
	SIZE_T size;
	void *buffer;

	IWDFIoRequest_QueryInterface(request, &IID_IWDFIoRequest2, (void **)&request2);
	switch (IWDFIoRequest_GetType(request)) {
	case WdfRequestFlushBuffers:
		context->seen.flushes++;
		IWDFIoRequest_Complete(request, S_OK);
		break;
	case WdfRequestQueryInformation:
		context->seen.queries++;
		IWDFIoRequest2_GetQueryInformationParameters(request2, &info_class, &size);
		context->seen.query_class = info_class;
		context->seen.query_size = size;
		size = 0;
		if (info_class != WdfFileInformationStandard)
			hr = HRESULT_FROM_NT(STATUS_INVALID_INFO_CLASS);
		else if (!(hr = IWDFIoRequest2_RetrieveOutputBuffer(request2, sizeof(info), &buffer, NULL)))
			memcpy(buffer, &info, size = sizeof(info));
		IWDFIoRequest_CompleteWithInformation(request, hr, size);
		break;
	case WdfRequestSetInformation:
		context->seen.sets++;
		IWDFIoRequest2_GetSetInformationParameters(request2, &info_class, &size);
		context->seen.set_class = info_class;
		context->seen.set_size = size;
		hr = IWDFIoRequest2_RetrieveInputBuffer(request2, sizeof(LARGE_INTEGER), &buffer, &size);
		if (!hr)
			context->seen.position = *(ULONGLONG *)buffer;
		IWDFIoRequest_Complete(request, hr);
		break;
	default:
		IWDFIoRequest_Complete(request, HRESULT_FROM_WIN32(ERROR_INVALID_FUNCTION));
	}
	IWDFIoRequest2_Release(request2);
}

static struct IQueueCallbackDefaultIoHandlerVtbl default_vtbl = { IUNKNOWN_METHODS, on_default };

static void WINAPI on_canceled_on_queue(IQueueCallbackIoCanceledOnQueue *iface, IWDFIoQueue *queue, IWDFIoRequest *request)
{
	struct device *context = get_callbacks(iface)->data;

	context->seen.canceled_on_queue++;
	IWDFIoRequest_Complete(request, HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));
}

static struct IQueueCallbackIoCanceledOnQueueVtbl canceled_vtbl = { IUNKNOWN_METHODS, on_canceled_on_queue };

/***** files *****/

static void WINAPI on_cleanup_file(IFileCallbackCleanup *iface, IWDFFile *file)
{
	struct device *context = get_callbacks(iface)->data;

	InterlockedIncrement((LONG *)&context->state.cleaned);
	log_event('C');
}

static struct IFileCallbackCleanupVtbl file_cleanup_vtbl = { IUNKNOWN_METHODS, on_cleanup_file };

static void WINAPI on_close_file(IFileCallbackClose *iface, IWDFFile *file)
{
	struct device *context = get_callbacks(iface)->data;
	void *file_context = NULL;

	InterlockedIncrement((LONG *)&context->state.closed);
	log_event('L');
	if (!IWDFFile_RetrieveContext(file, &file_context))
		free(file_context);
}

static struct IFileCallbackCloseVtbl file_close_vtbl = { IUNKNOWN_METHODS, on_close_file };

/***** plug and play *****/

static HRESULT create_default_queue(struct device *context);

static HRESULT WINAPI on_prepare_hardware(IPnpCallbackHardware2 *iface, IWDFDevice3 *device, IWDFCmResourceList *raw,
					  IWDFCmResourceList *translated)
{
	struct device *context = get_callbacks(iface)->data;
	struct report *report = &context->state.report;
	HRESULT hr = S_OK;

	context->state.prepared++;
	CHECK(device == context->device);
	CHECK(IWDFCmResourceList_GetCount(raw) == IWDFCmResourceList_GetCount(translated));
	CHECK(!IWDFCmResourceList_GetDescriptor(raw, IWDFCmResourceList_GetCount(raw)));
	CHECK(context->state.prepared == 1 && !context->state.d0_entries && !context->state.io_started);
	if (context->late_queue) {
		hr = create_default_queue(context);
		CHECK(hr == S_OK);
	}
	return hr;
}

static HRESULT WINAPI on_release_hardware(IPnpCallbackHardware2 *iface, IWDFDevice3 *device, IWDFCmResourceList *translated)
{
	struct device *context = get_callbacks(iface)->data;

	context->state.released++;
	log_event('R');
	return S_OK;
}

static struct IPnpCallbackHardware2Vtbl hardware_vtbl = { IUNKNOWN_METHODS, on_prepare_hardware, on_release_hardware };

static HRESULT WINAPI on_d0_entry(IPnpCallback *iface, IWDFDevice *device, WDF_POWER_DEVICE_STATE previous)
{
	struct device *context = get_callbacks(iface)->data;
	struct report *report = &context->state.report;
	HRESULT hr = previous;

	context->state.d0_entries++;
	CHECK(previous == WdfPowerDeviceD3Final && context->state.prepared == 1 && !context->state.io_started);
	return S_OK;
}

static HRESULT WINAPI on_d0_exit(IPnpCallback *iface, IWDFDevice *device, WDF_POWER_DEVICE_STATE next)
{
	struct device *context = get_callbacks(iface)->data;

	context->state.d0_exits++;
	log_event('X');
	return S_OK;
}

static void WINAPI on_surprise_removal(IPnpCallback *iface, IWDFDevice *device)
{
	log_event('S');
}

static HRESULT WINAPI on_query(IPnpCallback *iface, IWDFDevice *device)
{
	return S_OK;
}

static struct IPnpCallbackVtbl pnp_vtbl = {
	IUNKNOWN_METHODS, on_d0_entry, on_d0_exit, on_surprise_removal, on_query, on_query
};

static HRESULT WINAPI on_io_init(IPnpCallbackSelfManagedIo *iface, IWDFDevice *device)
{
	struct device *context = get_callbacks(iface)->data;
	struct report *report = &context->state.report;
	HRESULT hr = S_OK;

	context->state.io_started++;
	CHECK(context->state.d0_entries == 1);
	return S_OK;
}

static HRESULT WINAPI on_io(IPnpCallbackSelfManagedIo *iface, IWDFDevice *device)
{
	return S_OK;
}

static void WINAPI on_io_end(IPnpCallbackSelfManagedIo *iface, IWDFDevice *device)
{
}

static struct IPnpCallbackSelfManagedIoVtbl self_managed_vtbl = {
	IUNKNOWN_METHODS, on_io_end, on_io_end, on_io_init, on_io, on_io, on_io
};

/***** I/O targets *****/

struct completion {
	HANDLE event;
	IWDFIoRequest *request;
	IWDFIoTarget *target;
	HRESULT status;
	SIZE_T information;
	WDF_REQUEST_TYPE type;
	void *context;
};

static void WINAPI on_completion(IRequestCallbackRequestCompletion *iface, IWDFIoRequest *request, IWDFIoTarget *target,
				 IWDFRequestCompletionParams *params, void *context)
{
	struct completion *completion = get_callbacks(iface)->data;

	completion->request = request;
	completion->target = target;
	completion->status = IWDFRequestCompletionParams_GetCompletionStatus(params);
	completion->information = IWDFRequestCompletionParams_GetInformation(params);
	completion->type = IWDFRequestCompletionParams_GetCompletedRequestType(params);
	completion->context = context;
	SetEvent(completion->event);
}

static struct IRequestCallbackRequestCompletionVtbl completion_vtbl = { IUNKNOWN_METHODS, on_completion };

struct target_test {
	struct report *report;
	IWDFDriver *driver;
	IWDFDevice3 *device;
	IWDFIoTarget *target;
	IWDFFile *file;
	IWDFIoRequest *request;
	IWDFIoRequest2 *request2;
	IWDFMemory *in, *out;
	struct callbacks *callbacks;
	struct completion completion;
};

static void reuse(struct target_test *test)
{
	IWDFIoRequest2_Reuse(test->request2, S_OK);
	memset(IWDFMemory_GetDataBuffer(test->out, NULL), 0, IWDFMemory_GetSize(test->out));
}

/* returns the status, and the information in test->completion */
static HRESULT send_and_wait(struct target_test *test, ULONG flags, LONGLONG timeout)
{
	struct report *report = test->report;
	IWDFRequestCompletionParams *params = NULL;
	HRESULT hr;

	hr = IWDFIoRequest_Send(test->request, test->target, flags | WDF_REQUEST_SEND_OPTION_SYNCHRONOUS, timeout);
	CHECK(hr == S_OK);
	if (hr)
		return hr;
	IWDFIoRequest_GetCompletionParams(test->request, &params);
	hr = IWDFRequestCompletionParams_GetCompletionStatus(params);
	test->completion.information = IWDFRequestCompletionParams_GetInformation(params);
	test->completion.type = IWDFRequestCompletionParams_GetCompletedRequestType(params);
	IWDFRequestCompletionParams_Release(params);
	return hr;
}

static HRESULT send_async(struct target_test *test)
{
	struct report *report = test->report;
	HRESULT hr;

	test->completion.target = NULL;
	ResetEvent(test->completion.event);
	IWDFIoRequest_SetCompletionCallback(test->request,
					    (IRequestCallbackRequestCompletion *)&test->callbacks->ifaces[COMPLETION], test);
	hr = IWDFIoRequest_Send(test->request, test->target, 0, 0);
	CHECK(hr == S_OK);
	return hr;
}

static HRESULT ioctl(struct target_test *test, ULONG code, IWDFMemory *in, IWDFMemory *out)
{
	struct report *report = test->report;
	HRESULT hr;

	reuse(test);
	hr = IWDFIoTarget_FormatRequestForIoctl(test->target, test->request, code, test->file, in, NULL, out, NULL);
	CHECK(hr == S_OK);
	return hr;
}

static void begin_test(struct target_test *test, IWDFDriver *driver, IWDFDevice3 *device, struct report *report)
{
	HRESULT hr;

	memset(test, 0, sizeof(*test));
	test->report = report;
	test->driver = driver;
	test->device = device;
	test->completion.event = CreateEventA(NULL, TRUE, FALSE, NULL);
	test->callbacks = create_callbacks(HAS(COMPLETION), &test->completion, NULL);
	hr = IWDFDevice3_CreateRequest(device, NULL, NULL, &test->request);
	CHECK(hr == S_OK);
	hr = IWDFIoRequest_QueryInterface(test->request, &IID_IWDFIoRequest2, (void **)&test->request2);
	CHECK(hr == S_OK);
	hr = IWDFDriver_CreateWdfMemory(driver, 8, NULL, (IWDFObject *)test->request, &test->in);
	CHECK(hr == S_OK);
	hr = IWDFDriver_CreateWdfMemory(driver, 64, NULL, (IWDFObject *)test->request, &test->out);
	CHECK(hr == S_OK);
}

static void end_test(struct target_test *test)
{
	struct report *report = test->report;
	HRESULT hr;

	IWDFMemory_Release(test->in);
	IWDFMemory_Release(test->out);
	IWDFIoRequest2_Release(test->request2);
	hr = IWDFIoRequest_DeleteWdfObject(test->request);
	CHECK(hr == S_OK);
	IWDFIoRequest_Release(test->request);
	CHECK(test->callbacks->refs == 1);
	callbacks_Release(get_unknown(test->callbacks));
	CloseHandle(test->completion.event);
}

/* the device itself, with its name */
static void check_remote_target(struct report *report, IWDFDriver *driver, IWDFDevice3 *device, const WCHAR *path)
{
	UMDF_IO_TARGET_OPEN_PARAMS params = { FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, 0 };
	IWDFIoRequestCompletionParams *ioctl_params = NULL;
	IWDFRequestCompletionParams *base = NULL;
	IWDFMemory *in = NULL, *out = NULL;
	SIZE_T in_offset, out_offset, size;
	WDFMEMORY_OFFSET offset = { 4, 4 };
	IWDFRemoteTarget *remote = NULL;
	struct target_test test;
	HRESULT hr, *error;
	ULONG code, *data;

	begin_test(&test, driver, device, report);
	hr = IWDFDevice3_CreateRemoteTarget(device, NULL, NULL, &remote);
	CHECK(hr == S_OK);
	if (hr)
		goto done;
	test.target = (IWDFIoTarget *)remote;
	hr = IWDFRemoteTarget_OpenFileByName(remote, L"\\\\.\\there is nothing like this", GENERIC_READ, &params);
	CHECK(FAILED(hr));
	hr = IWDFRemoteTarget_OpenFileByName(remote, path, GENERIC_READ | GENERIC_WRITE, &params);
	CHECK(hr == S_OK);
	if (hr)
		goto done;
	CHECK(IWDFRemoteTarget_GetState(remote) == WdfIoTargetStarted);

	data = IWDFMemory_GetDataBuffer(test.in, NULL);
	data[0] = 0x12345678;
	data[1] = 0x01020304;
	hr = ioctl(&test, IOCTL_UMDF_ECHO, test.in, test.out);
	hr = send_and_wait(&test, 0, 0);
	data = IWDFMemory_GetDataBuffer(test.out, NULL);
	CHECK(hr == S_OK && test.completion.information == 8 && data[0] == ~0x12345678u && data[1] == ~0x01020304u);
	CHECK(test.completion.type == WdfRequestDeviceIoControl);
	IWDFIoRequest_GetCompletionParams(test.request, &base);
	hr = IWDFRequestCompletionParams_QueryInterface(base, &IID_IWDFIoRequestCompletionParams, (void **)&ioctl_params);
	CHECK(hr == S_OK);
	if (!hr) {
		IWDFIoRequestCompletionParams_GetIoctlParameters(ioctl_params, &code, &in, &in_offset, &out, &out_offset, &size);
		CHECK(code == IOCTL_UMDF_ECHO && in == test.in && out == test.out && !in_offset && !out_offset);
		IWDFMemory_Release(in);
		IWDFMemory_Release(out);
		IWDFIoRequestCompletionParams_Release(ioctl_params);
	}
	IWDFRequestCompletionParams_Release(base);

	/* only a part of the memory */
	reuse(&test);
	hr = IWDFRemoteTarget_FormatRequestForIoctl(remote, test.request, IOCTL_UMDF_ECHO, NULL, test.in, &offset, test.out, &offset);
	CHECK(hr == S_OK);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == S_OK && test.completion.information == 4 && !data[0] && data[1] == ~0x01020304u && !data[2]);

	/* what the program sees is what the driver of the device has said */
	error = IWDFMemory_GetDataBuffer(test.in, NULL);
	*error = HRESULT_FROM_WIN32(ERROR_NO_MEDIA_IN_DRIVE);
	hr = ioctl(&test, IOCTL_UMDF1_ERROR, test.in, test.out);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_NO_MEDIA_IN_DRIVE));
	CHECK(IWDFIoRequest2_GetStatus(test.request2) == HRESULT_FROM_WIN32(ERROR_NO_MEDIA_IN_DRIVE));
	hr = ioctl(&test, TESTDRV_CTL(99, METHOD_BUFFERED), NULL, NULL);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_INVALID_FUNCTION));

	memcpy(error, "abcdefgh", 8);
	reuse(&test);
	hr = IWDFRemoteTarget_FormatRequestForWrite(remote, test.request, NULL, test.in, NULL, NULL);
	CHECK(hr == S_OK);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == S_OK && test.completion.information == 8 && test.completion.type == WdfRequestWrite);
	reuse(&test);
	hr = IWDFRemoteTarget_FormatRequestForRead(remote, test.request, NULL, test.out, NULL, NULL);
	CHECK(hr == S_OK);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == S_OK && test.completion.information == 8 && test.completion.type == WdfRequestRead &&
	      !memcmp(data, "abcdefgh", 9));

	hr = ioctl(&test, IOCTL_UMDF_PARK, NULL, NULL);
	hr = send_and_wait(&test, WDF_REQUEST_SEND_OPTION_TIMEOUT, -500000);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT) || hr == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));

	/* with a callback */
	*(ULONG *)IWDFMemory_GetDataBuffer(test.in, NULL) = 50;
	hr = ioctl(&test, IOCTL_UMDF_LATER, test.in, NULL);
	hr = send_async(&test);
	CHECK(!WaitForSingleObject(test.completion.event, 5000));
	CHECK(test.completion.request == test.request && test.completion.target == test.target &&
	      test.completion.context == &test);
	hr = test.completion.status;
	CHECK(hr == S_OK && test.completion.type == WdfRequestDeviceIoControl);
	hr = ioctl(&test, IOCTL_UMDF_PARK, NULL, NULL);
	hr = send_async(&test);
	CHECK(WaitForSingleObject(test.completion.event, 50) == WAIT_TIMEOUT);
	CHECK(IWDFIoRequest_CancelSentRequest(test.request));
	CHECK(!WaitForSingleObject(test.completion.event, 5000));
	hr = test.completion.status;
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));
	Sleep(20);	/* the callback has to return before the request can be used again */

	/* states */
	hr = ioctl(&test, IOCTL_UMDF_PARK, NULL, NULL);
	hr = send_async(&test);
	hr = IWDFRemoteTarget_Stop(remote, WdfIoTargetCancelSentIo);
	CHECK(hr == S_OK && IWDFRemoteTarget_GetState(remote) == WdfIoTargetStopped);
	CHECK(!WaitForSingleObject(test.completion.event, 5000));
	hr = test.completion.status;
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));
	Sleep(20);
	hr = IWDFRemoteTarget_Start(remote);
	CHECK(hr == S_OK && IWDFRemoteTarget_GetState(remote) == WdfIoTargetStarted);
	hr = IWDFRemoteTarget_CloseForQueryRemove(remote);
	CHECK(hr == S_OK && IWDFRemoteTarget_GetState(remote) == WdfIoTargetClosedForQueryRemove);
	reuse(&test);
	hr = IWDFIoTarget_FormatRequestForIoctl(test.target, test.request, IOCTL_UMDF_FILE, NULL, NULL, NULL, test.out, NULL);
	if (!hr)
		hr = IWDFIoRequest_Send(test.request, test.target, WDF_REQUEST_SEND_OPTION_SYNCHRONOUS, 0);
	CHECK(FAILED(hr));
	hr = IWDFRemoteTarget_Reopen(remote);
	CHECK(hr == S_OK && IWDFRemoteTarget_GetState(remote) == WdfIoTargetStarted);
	hr = ioctl(&test, IOCTL_UMDF_ECHO, test.in, test.out);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == S_OK && test.completion.information == 8);
	hr = IWDFRemoteTarget_Close(remote);
	CHECK(hr == S_OK && IWDFRemoteTarget_GetState(remote) == WdfIoTargetClosed);
	hr = IWDFRemoteTarget_DeleteWdfObject(remote);
	CHECK(hr == S_OK);
	IWDFRemoteTarget_Release(remote);
done:
	end_test(&test);
}

/***** interfaces of others; the other is the device itself *****/

static void WINAPI on_remote_event(IRemoteInterfaceCallbackEvent *iface, IWDFRemoteInterface *remote, REFGUID event, BYTE *data,
				   DWORD size, DWORD name_offset)
{
	struct device *context = get_callbacks(iface)->data;
	struct report *report = &context->remotes.report;
	HRESULT hr = S_OK;

	CHECK(IsEqualGUID(event, &event_guid));
	CHECK(size == 5 && !memcmp(data, "event", 5) && name_offset == (DWORD)-1);
	InterlockedIncrement((LONG *)&context->remotes.events);
}

static struct IRemoteInterfaceCallbackEventVtbl remote_event_vtbl = { IUNKNOWN_METHODS, on_remote_event };

static void WINAPI on_remote_removal(IRemoteInterfaceCallbackRemoval *iface, IWDFRemoteInterface *remote)
{
	struct device *context = get_callbacks(iface)->data;
	struct report *report = &context->remotes.report;
	HRESULT hr;

	hr = IWDFRemoteTarget_Close(context->remote_target);
	CHECK(hr == S_OK);
	hr = IWDFRemoteTarget_DeleteWdfObject(context->remote_target);
	CHECK(hr == S_OK);
	hr = IWDFRemoteInterface_DeleteWdfObject(remote);
	CHECK(hr == S_OK);
	InterlockedIncrement((LONG *)&context->remotes.removals);
}

static struct IRemoteInterfaceCallbackRemovalVtbl remote_removal_vtbl = { IUNKNOWN_METHODS, on_remote_removal };

static void WINAPI on_remote_cleanup(IObjectCleanup *iface, IWDFObject *object)
{
	struct device *context = get_callbacks(iface)->data;

	InterlockedIncrement((LONG *)&context->remotes.cleanups);
}

static struct IObjectCleanupVtbl remote_cleanup_vtbl = { IUNKNOWN_METHODS, on_remote_cleanup };

static void WINAPI on_remote_arrival(IPnpCallbackRemoteInterfaceNotification *iface, IWDFRemoteInterfaceInitialize *init)
{
	UMDF_IO_TARGET_OPEN_PARAMS params = { FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, 0 };
	struct device *context = get_callbacks(iface)->data;
	struct report *report = &context->remotes.report;
	struct callbacks *callbacks;
	IWDFRemoteInterface *remote;
	IWDFRemoteTarget *target;
	struct target_test test;
	IWDFDriver *driver;
	struct umdf_file *file;
	WCHAR link[200];
	DWORD length;
	HRESULT hr;
	GUID guid;

	IWDFRemoteInterfaceInitialize_GetInterfaceGuid(init, &guid);
	hr = S_OK;
	CHECK(IsEqualGUID(&guid, &remote_guid));
	length = 2;
	hr = IWDFRemoteInterfaceInitialize_RetrieveSymbolicLink(init, link, &length);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) && length > 60 && length < 200);
	hr = IWDFRemoteInterfaceInitialize_RetrieveSymbolicLink(init, link, &length);
	CHECK(hr == S_OK && wcslen(link) == length - 1 && !wcsnicmp(link, L"\\\\?\\ROOT#LSWUMDF1#", 18) && wcsstr(link, L"#{3b5a52a1"));

	callbacks = create_callbacks(HAS(REMOTE_EVENT) | HAS(REMOTE_REMOVAL) | HAS(CLEANUP), context, NULL);
	callbacks->ifaces[CLEANUP].vtbl = &remote_cleanup_vtbl;
	hr = IWDFDevice3_CreateRemoteInterface(context->device, init, get_unknown(callbacks), &remote);
	CHECK(hr == S_OK);
	callbacks_Release(get_unknown(callbacks));
	if (hr)
		return;

	IWDFDevice3_GetDriver(context->device, &driver);
	begin_test(&test, driver, context->device, report);
	hr = IWDFDevice3_CreateRemoteTarget(context->device, NULL, NULL, &target);
	CHECK(hr == S_OK);
	hr = IWDFRemoteTarget_OpenRemoteInterface(target, remote, L"below", GENERIC_READ | GENERIC_WRITE, &params);
	CHECK(hr == S_OK && IWDFRemoteTarget_GetState(target) == WdfIoTargetStarted);
	if (!hr) {
		IWDFMemory *memory = NULL;

		hr = IWDFDriver_CreateWdfMemory(driver, sizeof(*file), NULL, (IWDFObject *)test.request, &memory);
		CHECK(hr == S_OK);
		file = IWDFMemory_GetDataBuffer(memory, NULL);
		test.target = (IWDFIoTarget *)target;
		hr = ioctl(&test, IOCTL_UMDF_FILE, NULL, memory);
		CHECK(hr == S_OK);
		hr = send_and_wait(&test, 0, 0);
		CHECK(hr == S_OK && test.completion.information == sizeof(*file) && !wcscmp(file->name, L"\\below"));
		IWDFMemory_Release(memory);
	}
	context->remote_target = target;
	IWDFRemoteTarget_Release(target);
	IWDFRemoteInterface_Release(remote);
	end_test(&test);
	IWDFDriver_Release(driver);
	InterlockedIncrement((LONG *)&context->remotes.arrivals);
}

static struct IPnpCallbackRemoteInterfaceNotificationVtbl remote_arrival_vtbl = { IUNKNOWN_METHODS, on_remote_arrival };

/* not in a callback of the device, as on_remote_arrival() waits for others */
static DWORD WINAPI change_remote(void *arg)
{
	struct thread *thread = arg;
	struct device *context = thread->context;
	struct report *report = &context->remotes.report;
	BOOL first = !context->remotes.arrivals;
	IWDFMemory *memory;
	ULONG what;
	HRESULT hr;

	memcpy(&what, thread->path, sizeof(what));
	switch (what) {
	case UMDF1_REMOTE_LOOK:
		break;
	case UMDF1_REMOTE_ENABLE:
		if (first) {
			hr = IWDFDevice3_CreateDeviceInterface(context->device, &remote_guid, NULL);
			CHECK(hr == S_OK);
		}
		if (first && !context->late_queue) {
			hr = IWDFDevice3_RegisterRemoteInterfaceNotification(context->device, &remote_guid, TRUE);
			CHECK(hr == S_OK);
		}
		/* the framework only does it for those that exist when the device starts */
		hr = IWDFDevice3_AssignDeviceInterfaceState(context->device, &remote_guid, NULL, TRUE);
		CHECK(hr == S_OK);
		if (first && context->late_queue) {
			/* it's there already */
			hr = IWDFDevice3_RegisterRemoteInterfaceNotification(context->device, &remote_guid, TRUE);
			CHECK(hr == S_OK);
		}
		break;
	case UMDF1_REMOTE_POST:
		hr = IWDFDevice3_PostEvent(context->device, &event_guid, WdfEventBroadcast, (BYTE *)"event", 5);
		CHECK(hr == S_OK);
		break;
	case UMDF1_REMOTE_DISABLE:
		hr = IWDFDevice3_AssignDeviceInterfaceState(context->device, &remote_guid, NULL, FALSE);
		CHECK(hr == S_OK);
		break;
	}
	IWDFIoRequest_GetOutputMemory(thread->request, &memory);
	hr = IWDFMemory_CopyFromBuffer(memory, 0, &context->remotes, sizeof(context->remotes));
	IWDFMemory_Release(memory);
	IWDFIoRequest_CompleteWithInformation(thread->request, hr, sizeof(context->remotes));
	IWDFIoRequest_Release(thread->request);
	free(thread);
	return 0;
}

/* a file has more requests */
static void check_file(struct report *report, IWDFDriver *driver, IWDFDevice3 *device)
{
	UMDF_IO_TARGET_OPEN_PARAMS params = { 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL };
	FILE_POSITION_INFORMATION *position;
	FILE_STANDARD_INFORMATION *standard;
	IWDFRemoteTarget *remote = NULL;
	WCHAR path[MAX_PATH];
	struct target_test test;
	WDFMEMORY_OFFSET part;
	LONGLONG offset = 4;
	HRESULT hr;

	begin_test(&test, driver, device, report);
	hr = IWDFDevice3_CreateRemoteTarget(device, NULL, (IWDFObject *)test.request, &remote);
	CHECK(hr == S_OK);
	if (hr)
		goto done;
	test.target = (IWDFIoTarget *)remote;
	GetTempPathW(MAX_PATH - 20, path);
	wcscat(path, L"lswumdf1.tmp");
	hr = IWDFRemoteTarget_OpenFileByName(remote, path, GENERIC_READ | GENERIC_WRITE | DELETE, &params);
	CHECK(hr == S_OK);
	if (hr)
		goto done;
	memcpy(IWDFMemory_GetDataBuffer(test.in, NULL), "12345678", 8);
	hr = IWDFRemoteTarget_FormatRequestForWrite(remote, test.request, NULL, test.in, NULL, &offset);
	CHECK(hr == S_OK);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == S_OK && test.completion.information == 8);
	reuse(&test);
	hr = IWDFRemoteTarget_FormatRequestForFlush(remote, test.request, NULL);
	CHECK(hr == S_OK);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == S_OK && test.completion.type == WdfRequestFlushBuffers);
	reuse(&test);
	offset = 6;
	hr = IWDFRemoteTarget_FormatRequestForRead(remote, test.request, NULL, test.out, NULL, &offset);
	CHECK(hr == S_OK);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == S_OK && test.completion.information == 6 && !memcmp(IWDFMemory_GetDataBuffer(test.out, NULL), "345678", 7));
	reuse(&test);
	hr = IWDFRemoteTarget_FormatRequestForQueryInformation(remote, test.request, WdfFileInformationStandard, NULL, test.out,
							       NULL);
	CHECK(hr == S_OK);
	hr = send_and_wait(&test, 0, 0);
	standard = IWDFMemory_GetDataBuffer(test.out, NULL);
	CHECK(hr == S_OK && standard->EndOfFile.QuadPart == 12 && test.completion.type == WdfRequestQueryInformation);
	reuse(&test);
	position = IWDFMemory_GetDataBuffer(test.in, NULL);
	position->CurrentByteOffset.QuadPart = 5;
	hr = IWDFRemoteTarget_FormatRequestForSetInformation(remote, test.request, WdfFileInformationEndOfFile, NULL, test.in,
							     NULL);
	CHECK(hr == S_OK);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == S_OK && test.completion.type == WdfRequestSetInformation);
	reuse(&test);
	part.BufferOffset = 8;
	part.BufferLength = 24;
	hr = IWDFRemoteTarget_FormatRequestForQueryInformation(remote, test.request, WdfFileInformationStandard, NULL, test.out,
							       &part);
	CHECK(hr == S_OK);
	hr = send_and_wait(&test, 0, 0);
	standard = (void *)((char *)IWDFMemory_GetDataBuffer(test.out, NULL) + 8);
	CHECK(hr == S_OK && standard->EndOfFile.QuadPart == 5);
	hr = IWDFRemoteTarget_Close(remote);
	CHECK(hr == S_OK);
	CHECK(DeleteFileW(path));
done:
	if (remote)
		IWDFRemoteTarget_Release(remote);
	end_test(&test);
}

/* a handle of the driver */
static void check_handle(struct report *report, IWDFDriver *driver, IWDFDevice3 *device)
{
	static const char name[] = "\\\\.\\pipe\\lswumdf1";
	IWDFIoTargetStateManagement *state = NULL;
	IWDFFileHandleTargetFactory *factory;
	struct target_test test;
	HANDLE server, client;
	HRESULT hr = S_OK;
	DWORD n;

	begin_test(&test, driver, device, report);
	server = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE, 1, 4096, 4096, 0, NULL);
	client = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
	CHECK(server != INVALID_HANDLE_VALUE && client != INVALID_HANDLE_VALUE);
	hr = IWDFDevice3_QueryInterface(device, &IID_IWDFFileHandleTargetFactory, (void **)&factory);
	CHECK(hr == S_OK);
	hr = IWDFFileHandleTargetFactory_CreateFileHandleTarget(factory, client, &test.target);
	CHECK(hr == S_OK);
	IWDFFileHandleTargetFactory_Release(factory);
	if (hr)
		goto done;
	IWDFIoTarget_GetTargetFile(test.target, &test.file);
	CHECK(test.file != NULL);
	hr = IWDFIoTarget_QueryInterface(test.target, &IID_IWDFIoTargetStateManagement, (void **)&state);
	CHECK(hr == S_OK && IWDFIoTargetStateManagement_GetState(state) == WdfIoTargetStarted);

	memcpy(IWDFMemory_GetDataBuffer(test.in, NULL), "to there", 8);
	hr = IWDFIoTarget_FormatRequestForWrite(test.target, test.request, test.file, test.in, NULL, NULL);
	CHECK(hr == S_OK);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == S_OK && test.completion.information == 8);
	CHECK(ReadFile(server, IWDFMemory_GetDataBuffer(test.out, NULL), 64, &n, NULL) && n == 8 &&
	      !memcmp(IWDFMemory_GetDataBuffer(test.out, NULL), "to there", 8));

	reuse(&test);
	hr = IWDFIoTarget_FormatRequestForRead(test.target, test.request, NULL, test.out, NULL, NULL);
	CHECK(hr == S_OK);
	hr = send_async(&test);
	CHECK(WaitForSingleObject(test.completion.event, 50) == WAIT_TIMEOUT);
	CHECK(WriteFile(server, "and back", 8, &n, NULL));
	CHECK(!WaitForSingleObject(test.completion.event, 5000));
	hr = test.completion.status;
	CHECK(hr == S_OK && test.completion.information == 8 && !memcmp(IWDFMemory_GetDataBuffer(test.out, NULL), "and back", 9));
	Sleep(20);

	reuse(&test);
	hr = IWDFIoTarget_FormatRequestForRead(test.target, test.request, NULL, test.out, NULL, NULL);
	hr = send_async(&test);
	CHECK(WaitForSingleObject(test.completion.event, 50) == WAIT_TIMEOUT);
	IWDFIoTarget_CancelSentRequestsForFile(test.target, test.file);
	CHECK(!WaitForSingleObject(test.completion.event, 5000));
	hr = test.completion.status;
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));
	Sleep(20);

	IWDFFile_Release(test.file);
	IWDFIoTargetStateManagement_Release(state);
	hr = IWDFIoTarget_DeleteWdfObject(test.target);
	CHECK(hr == S_OK);
	IWDFIoTarget_Release(test.target);
	/* the handle is still the driver's */
	CHECK(WriteFile(server, "more", 4, &n, NULL));
	CHECK(PeekNamedPipe(client, NULL, 0, NULL, &n, NULL) && n == 4);
done:
	CloseHandle(client);
	CloseHandle(server);
	end_test(&test);
}

static DWORD WINAPI check_targets(void *arg)
{
	struct thread *thread = arg;
	IWDFDevice3 *device = thread->context->device;
	IWDFDriver *driver;
	IWDFMemory *memory;
	struct report *report;

	IWDFDevice3_GetDriver(device, &driver);
	IWDFIoRequest_GetOutputMemory(thread->request, &memory);
	report = IWDFMemory_GetDataBuffer(memory, NULL);
	memset(report, 0, sizeof(*report));
	check_remote_target(report, driver, device, thread->path);
	check_file(report, driver, device);
	check_handle(report, driver, device);
	IWDFMemory_Release(memory);
	IWDFDriver_Release(driver);
	IWDFIoRequest_CompleteWithInformation(thread->request, S_OK, sizeof(*report));
	IWDFIoRequest_Release(thread->request);
	free(thread);
	return 0;
}

static void WINAPI on_passed_on(IRequestCallbackRequestCompletion *iface, IWDFIoRequest *request, IWDFIoTarget *target,
				IWDFRequestCompletionParams *params, void *context)
{
	IWDFIoRequest_CompleteWithInformation(request, IWDFRequestCompletionParams_GetCompletionStatus(params),
					      IWDFRequestCompletionParams_GetInformation(params));
	SetEvent(context);
}

static struct IRequestCallbackRequestCompletionVtbl passed_on_vtbl = { IUNKNOWN_METHODS, on_passed_on };

/* a program's request as it is, to another file than the one that the program has opened */
static DWORD WINAPI pass_on(void *arg)
{
	UMDF_IO_TARGET_OPEN_PARAMS params = { FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, 0 };
	struct callbacks *callbacks = create_callbacks(HAS(COMPLETION), NULL, NULL);
	HANDLE event = CreateEventA(NULL, TRUE, FALSE, NULL);
	struct thread *thread = arg;
	IWDFRemoteTarget *remote;
	HRESULT hr;

	callbacks->ifaces[COMPLETION].vtbl = &passed_on_vtbl;
	hr = IWDFDevice3_CreateRemoteTarget(thread->context->device, NULL, NULL, &remote);
	if (!hr) {
		hr = IWDFRemoteTarget_OpenFileByName(remote, thread->path, GENERIC_READ | GENERIC_WRITE, &params);
		if (!hr) {
			IWDFIoRequest_FormatUsingCurrentType(thread->request);
			IWDFIoRequest_SetCompletionCallback(thread->request,
				(IRequestCallbackRequestCompletion *)&callbacks->ifaces[COMPLETION], event);
			hr = IWDFIoRequest_Send(thread->request, (IWDFIoTarget *)remote, 0, 0);
			if (!hr)
				WaitForSingleObject(event, 5000);
		}
		IWDFRemoteTarget_DeleteWdfObject(remote);
		IWDFRemoteTarget_Release(remote);
	}
	if (hr)
		IWDFIoRequest_Complete(thread->request, hr);
	IWDFIoRequest_Release(thread->request);
	callbacks_Release(get_unknown(callbacks));
	CloseHandle(event);
	free(thread);
	return 0;
}

/***** the filter *****/

/* the filter's own file and its own requests */
static DWORD WINAPI check_filter(void *arg)
{
	struct thread *thread = arg;
	IWDFDevice3 *device = thread->context->device;
	IWDFDriverCreatedFile *file = NULL;
	struct umdf_filter *result;
	struct target_test test;
	struct report *report;
	IWDFDriver *driver;
	IWDFMemory *memory;
	HRESULT hr;

	IWDFDevice3_GetDriver(device, &driver);
	IWDFIoRequest_GetOutputMemory(thread->request, &memory);
	result = IWDFMemory_GetDataBuffer(memory, NULL);
	memset(result, 0, sizeof(*result));
	report = &result->report;
	result->passed = thread->context->passed;
	begin_test(&test, driver, device, report);
	IWDFDevice3_GetDefaultIoTarget(device, &test.target);

	hr = IWDFDevice3_CreateWdfFile(device, L"\\denied", &file);
	CHECK(FAILED(hr) && !file);
	hr = result->created = IWDFDevice3_CreateWdfFile(device, L"\\from filter", &file);
	CHECK(hr == S_OK);
	if (!hr) {
		CHECK(!wcscmp(get_file_name((IWDFFile *)file), L"\\from filter"));
		test.file = (IWDFFile *)file;
		*(ULONG *)IWDFMemory_GetDataBuffer(test.in, NULL) = 0x12345678;
		hr = ioctl(&test, IOCTL_UMDF_ECHO, test.in, test.out);
		hr = send_and_wait(&test, 0, 0);
		CHECK(hr == S_OK && test.completion.information == 8);
		result->echo = *(ULONG *)IWDFMemory_GetDataBuffer(test.out, NULL);
		IWDFMemory_Release(test.out);
		hr = IWDFDriver_CreatePreallocatedWdfMemory(driver, (BYTE *)&result->file, sizeof(result->file), NULL,
							    (IWDFObject *)test.request, &test.out);
		CHECK(hr == S_OK);
		hr = ioctl(&test, IOCTL_UMDF_FILE, NULL, test.out);
		hr = send_async(&test);
		CHECK(!WaitForSingleObject(test.completion.event, 5000));
		hr = test.completion.status;
		CHECK(hr == S_OK && test.completion.information == sizeof(result->file));
		Sleep(20);
		IWDFDriverCreatedFile_Close(file);
		IWDFDriverCreatedFile_Release(file);
	}
	IWDFIoTarget_Release(test.target);
	end_test(&test);
	IWDFMemory_Release(memory);
	IWDFDriver_Release(driver);
	IWDFIoRequest_CompleteWithInformation(thread->request, S_OK, sizeof(*result));
	IWDFIoRequest_Release(thread->request);
	free(thread);
	return 0;
}

static void start_thread(LPTHREAD_START_ROUTINE function, struct device *context, IWDFIoRequest *request)
{
	struct thread *thread = calloc(1, sizeof(*thread));
	IWDFMemory *memory;

	thread->context = context;
	thread->request = request;
	IWDFIoRequest_AddRef(request);
	IWDFIoRequest_GetInputMemory(request, &memory);
	if (memory) {
		IWDFMemory_CopyToBuffer(memory, 0, thread->path, min(IWDFMemory_GetSize(memory), sizeof(thread->path) - 2));
		IWDFMemory_Release(memory);
	}
	QueueUserWorkItem(function, thread, WT_EXECUTELONGFUNCTION);
}

static void WINAPI on_passed(IRequestCallbackRequestCompletion *iface, IWDFIoRequest *request, IWDFIoTarget *target,
			     IWDFRequestCompletionParams *params, void *context)
{
	IWDFIoRequest_CompleteWithInformation(request, IWDFRequestCompletionParams_GetCompletionStatus(params),
					      IWDFRequestCompletionParams_GetInformation(params));
}

static struct IRequestCallbackRequestCompletionVtbl passed_vtbl = { IUNKNOWN_METHODS, on_passed };

static void WINAPI on_filter_ioctl(IQueueCallbackDeviceIoControl *iface, IWDFIoQueue *queue, IWDFIoRequest *request,
				   ULONG code, SIZE_T in_size, SIZE_T out_size)
{
	struct device *context = get_callbacks(iface)->data;
	struct callbacks *callbacks;
	IWDFIoTarget *target;
	HRESULT hr;

	if (code == IOCTL_UMDF_FILTER) {
		start_thread(check_filter, context, request);
		return;
	}
	InterlockedIncrement(&context->passed);
	callbacks = create_callbacks(HAS(COMPLETION), NULL, NULL);
	callbacks->ifaces[COMPLETION].vtbl = &passed_vtbl;
	IWDFDevice3_GetDefaultIoTarget(context->device, &target);
	IWDFIoRequest_FormatUsingCurrentType(request);
	IWDFIoRequest_SetCompletionCallback(request, (IRequestCallbackRequestCompletion *)&callbacks->ifaces[COMPLETION], NULL);
	callbacks_Release(get_unknown(callbacks));
	hr = IWDFIoRequest_Send(request, target, 0, 0);
	if (hr)
		IWDFIoRequest_Complete(request, hr);
	IWDFIoTarget_Release(target);
}

static struct IQueueCallbackDeviceIoControlVtbl filter_ioctl_vtbl = { IUNKNOWN_METHODS, on_filter_ioctl };

static HRESULT add_filter(IWDFDriver *driver, IWDFDeviceInitialize *init)
{
	struct device *context = calloc(1, sizeof(*context));
	struct callbacks *callbacks;
	IWDFDevice *device;
	IWDFIoQueue *queue;
	HRESULT hr;

	IWDFDeviceInitialize_SetFilter(init);
	IWDFDeviceInitialize_SetLockingConstraint(init, None);
	callbacks = create_callbacks(HAS(ON_IOCTL), context, free);
	callbacks->ifaces[ON_IOCTL].vtbl = &filter_ioctl_vtbl;
	hr = IWDFDriver_CreateDevice(driver, init, NULL, &device);
	if (!hr) {
		IWDFDevice_QueryInterface(device, &IID_IWDFDevice3, (void **)&context->device);
		IWDFDevice_Release(device);
		/* the others, like those for files, go to the driver below */
		hr = IWDFDevice_CreateIoQueue(device, get_unknown(callbacks), TRUE, WdfIoQueueDispatchParallel, FALSE, FALSE, &queue);
		if (!hr)
			IWDFIoQueue_Release(queue);
		IWDFDevice_Release(device);
	}
	callbacks_Release(get_unknown(callbacks));
	return hr;
}

/***** a driver for the USB device of tests/usb/device.c *****/

struct usb {
	IWDFDriver *driver;
	IWDFDevice *device;
	IWDFUsbTargetDevice *target;
	IWDFUsbInterface *iface;
	IWDFUsbTargetPipe *out, *in, *interrupt;
	struct callbacks *callbacks;
	struct report report;
	/* what the continuous reader of the interrupt pipe has got */
	HANDLE event;
	LONG reads, completions, failures, cleanups;
	SIZE_T size, buffer_size;
	void *context;
	HRESULT failure;
	IWDFMemory *kept;
	UCHAR data[64];
	struct umdf1_power power;
	BOOL can_wake;			/* "CanWake" in the device's key of the registry */
};

#define READER_HEADER 8

static void WINAPI on_reader_completion(IUsbTargetPipeContinuousReaderCallbackReadComplete *iface, IWDFUsbTargetPipe *pipe,
					IWDFMemory *memory, SIZE_T size, void *context)
{
	struct usb *usb = get_callbacks(iface)->data;

	usb->size = size;
	usb->context = context;
	IWDFMemory_CopyToBuffer(memory, pipe == usb->interrupt ? READER_HEADER : 0, usb->data, min(size, sizeof(usb->data)));
	IWDFMemory_GetDataBuffer(memory, &usb->buffer_size);
	if (!usb->reads && !usb->kept) {
		usb->kept = memory;
		IWDFMemory_AddRef(memory);
	}
	InterlockedIncrement(&usb->reads);
	SetEvent(usb->event);
}

static struct IUsbTargetPipeContinuousReaderCallbackReadCompleteVtbl reader_vtbl = {
	IUNKNOWN_METHODS, on_reader_completion
};

static BOOL WINAPI on_reader_failure(IUsbTargetPipeContinuousReaderCallbackReadersFailed *iface, IWDFUsbTargetPipe *pipe,
				     HRESULT hr)
{
	struct usb *usb = get_callbacks(iface)->data;

	usb->failure = hr;
	usb->failures++;
	SetEvent(usb->event);
	return TRUE;
}

static struct IUsbTargetPipeContinuousReaderCallbackReadersFailedVtbl reader_failure_vtbl = {
	IUNKNOWN_METHODS, on_reader_failure
};

/* of the memory of a reader */
static void WINAPI on_memory_cleanup(IObjectCleanup *iface, IWDFObject *object)
{
	struct usb *usb = get_callbacks(iface)->data;

	InterlockedIncrement(&usb->cleanups);
}

static struct IObjectCleanupVtbl memory_cleanup_vtbl = { IUNKNOWN_METHODS, on_memory_cleanup };

static void set_reader(struct usb *usb, IWDFUsbTargetPipe *pipe, BOOL start)
{
	struct report *report = &usb->report;
	IWDFIoTargetStateManagement *state;
	HRESULT hr;

	hr = IWDFUsbTargetPipe_QueryInterface(pipe, &IID_IWDFIoTargetStateManagement, (void **)&state);
	CHECK(hr == S_OK);
	if (start) {
		hr = IWDFIoTargetStateManagement_Start(state);
		CHECK(hr == S_OK && IWDFIoTargetStateManagement_GetState(state) == WdfIoTargetStarted);
		hr = IWDFIoTargetStateManagement_Start(state);
		CHECK(hr == S_OK);
	} else {
		hr = IWDFIoTargetStateManagement_Stop(state, WdfIoTargetCancelSentIo);
		CHECK(hr == S_OK && IWDFIoTargetStateManagement_GetState(state) == WdfIoTargetStopped);
	}
	IWDFIoTargetStateManagement_Release(state);
}

static HRESULT configure_reader(struct usb *usb, IWDFUsbTargetPipe *pipe, SIZE_T size, SIZE_T header, SIZE_T trailer)
{
	struct report *report = &usb->report;
	IWDFUsbTargetPipe2 *pipe2;
	HRESULT hr;

	hr = IWDFUsbTargetPipe_QueryInterface(pipe, &IID_IWDFUsbTargetPipe2, (void **)&pipe2);
	CHECK(hr == S_OK);
	if (hr)
		return hr;
	hr = IWDFUsbTargetPipe2_ConfigureContinuousReader(pipe2, size, header, trailer, 2,
		(IUnknown *)&usb->callbacks->ifaces[CLEANUP],
		(IUsbTargetPipeContinuousReaderCallbackReadComplete *)&usb->callbacks->ifaces[READER_COMPLETED], pipe,
		(IUsbTargetPipeContinuousReaderCallbackReadersFailed *)&usb->callbacks->ifaces[READERS_FAILED]);
	IWDFUsbTargetPipe2_Release(pipe2);
	return hr;
}

static HRESULT get_pipes(struct usb *usb)
{
	struct report *report = &usb->report;
	WINUSB_PIPE_INFORMATION info;
	IWDFUsbTargetPipe *pipe;
	HRESULT hr = S_OK;
	UCHAR i;

	CHECK(IWDFUsbInterface_GetNumEndPoints(usb->iface) == 3);
	for (i = 0; i < 3; i++) {
		pipe = NULL;
		hr = IWDFUsbInterface_RetrieveUsbPipeObject(usb->iface, i, &pipe);
		CHECK(hr == S_OK);
		if (hr)
			return hr;
		memset(&info, 0, sizeof(info));
		IWDFUsbTargetPipe_GetInformation(pipe, &info);
		CHECK(IWDFUsbTargetPipe_GetType(pipe) == info.PipeType);
		CHECK(!IWDFUsbTargetPipe_IsInEndPoint(pipe) == !(info.PipeId & 0x80));
		CHECK(!IWDFUsbTargetPipe_IsOutEndPoint(pipe) == !!(info.PipeId & 0x80));
		/* they stay as long as the interface has this setting */
		IWDFUsbTargetPipe_Release(pipe);
		switch (info.PipeId) {
		case 0x01:
			CHECK(info.PipeType == UsbdPipeTypeBulk && info.MaximumPacketSize == 512);
			usb->out = pipe;
			break;
		case 0x82:
			CHECK(info.PipeType == UsbdPipeTypeBulk && info.MaximumPacketSize == 512);
			usb->in = pipe;
			break;
		case 0x83:
			CHECK(info.PipeType == UsbdPipeTypeInterrupt && info.MaximumPacketSize == 32);
			usb->interrupt = pipe;
			break;
		default:
			CHECK(!"an unknown pipe");
		}
	}
	hr = IWDFUsbInterface_RetrieveUsbPipeObject(usb->iface, 3, &pipe);
	CHECK(FAILED(hr) && !pipe);
	return usb->out && usb->in && usb->interrupt ? S_OK : E_FAIL;
}

static HRESULT WINAPI usb_on_prepare_hardware(IPnpCallbackHardware *iface, IWDFDevice *device)
{
	struct usb *usb = get_callbacks(iface)->data;
	struct report *report = &usb->report;
	IWDFUsbTargetFactory *factory;
	IWDFDevice2 *device2;
	USB_INTERFACE_DESCRIPTOR desc;
	USB_DEVICE_DESCRIPTOR device_desc;
	IWDFUsbTargetPipe *old;
	ULONG size;
	UCHAR speed;
	HRESULT hr;

	hr = IWDFDevice_QueryInterface(device, &IID_IWDFUsbTargetFactory, (void **)&factory);
	CHECK(hr == S_OK);
	if (hr)
		return hr;
	hr = IWDFUsbTargetFactory_CreateUsbTargetDevice(factory, &usb->target);
	CHECK(hr == S_OK);
	IWDFUsbTargetFactory_Release(factory);
	if (hr)
		return hr;

	size = sizeof(speed);
	hr = IWDFUsbTargetDevice_RetrieveDeviceInformation(usb->target, DEVICE_SPEED, &size, &speed);
	CHECK(hr == S_OK && size == 1 && speed == HighSpeed);
	size = sizeof(device_desc);
	hr = IWDFUsbTargetDevice_RetrieveDescriptor(usb->target, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, &size, &device_desc);
	CHECK(hr == S_OK && size == sizeof(device_desc) && device_desc.idVendor == TEST_VID &&
	      device_desc.idProduct == TEST_PID_SINGLE);

	CHECK(IWDFUsbTargetDevice_GetNumInterfaces(usb->target) == 1);
	hr = IWDFUsbTargetDevice_RetrieveUsbInterface(usb->target, 1, &usb->iface);
	CHECK(FAILED(hr) && !usb->iface);
	hr = IWDFUsbTargetDevice_RetrieveUsbInterface(usb->target, 0, &usb->iface);
	CHECK(hr == S_OK && usb->iface);
	if (hr)
		return hr;
	IWDFUsbInterface_Release(usb->iface);
	CHECK(!IWDFUsbInterface_GetInterfaceNumber(usb->iface));
	CHECK(!IWDFUsbInterface_GetConfiguredSettingIndex(usb->iface));
	memset(&desc, 0, sizeof(desc));
	IWDFUsbInterface_GetInterfaceDescriptor(usb->iface, &desc);
	CHECK(desc.bLength == 9 && desc.bInterfaceClass == 0xff && desc.bNumEndpoints == 3);
	CHECK(IWDFUsbInterface_GetWinUsbHandle(usb->iface) &&
	      IWDFUsbInterface_GetWinUsbHandle(usb->iface) == IWDFUsbTargetDevice_GetWinUsbHandle(usb->target));

	/* a new setting has new pipes */
	if ((hr = get_pipes(usb)))
		return hr;
	old = usb->in;
	IWDFUsbTargetPipe_AddRef(old);
	hr = IWDFUsbInterface_SelectSetting(usb->iface, 1);
	CHECK(FAILED(hr));
	hr = IWDFUsbInterface_SelectSetting(usb->iface, 0);
	CHECK(hr == S_OK);
	if ((hr = get_pipes(usb)))
		return hr;
	CHECK(usb->in != old);
	IWDFUsbTargetPipe_Release(old);

	hr = configure_reader(usb, usb->interrupt, 32, READER_HEADER, 4);
	CHECK(hr == S_OK);
	hr = configure_reader(usb, usb->interrupt, 32, READER_HEADER, 4);
	CHECK(hr == HRESULT_FROM_NT(STATUS_INVALID_DEVICE_STATE));
	hr = configure_reader(usb, usb->out, 32, 0, 0);
	CHECK(FAILED(hr));

	/* the device can wake up the computer */
	if ((hr = IWDFDevice_QueryInterface(device, &IID_IWDFDevice2, (void **)&device2)))
		return hr;
	if (!usb->can_wake) {
		hr = IWDFDevice2_AssignS0IdleSettings(device2, IdleUsbSelectiveSuspend, PowerDeviceMaximum, 100,
						      IdleDoNotAllowUserControl, WdfTrue);
		CHECK(hr == S_OK);
	}
	hr = IWDFDevice2_AssignSxWakeSettings(device2, PowerDeviceMaximum, WakeDoNotAllowUserControl, WdfTrue);
	CHECK(hr == S_OK);
	IWDFDevice2_Release(device2);
	return S_OK;
}

static HRESULT WINAPI usb_on_release_hardware(IPnpCallbackHardware *iface, IWDFDevice *device)
{
	struct usb *usb = get_callbacks(iface)->data;

	if (usb->kept)
		IWDFMemory_Release(usb->kept);
	usb->kept = NULL;
	if (usb->target) {
		IWDFUsbTargetDevice_DeleteWdfObject(usb->target);
		IWDFUsbTargetDevice_Release(usb->target);
	}
	usb->target = NULL;
	log_event(usb->reads && usb->cleanups < usb->reads ? '!' : 'R');
	return S_OK;
}

static struct IPnpCallbackHardwareVtbl usb_hardware_vtbl = {
	IUNKNOWN_METHODS, usb_on_prepare_hardware, usb_on_release_hardware
};

static HRESULT WINAPI usb_on_d0_entry(IPnpCallback *iface, IWDFDevice *device, WDF_POWER_DEVICE_STATE previous)
{
	struct usb *usb = get_callbacks(iface)->data;

	usb->power.entries++;
	usb->power.state = previous;
	set_reader(usb, usb->interrupt, TRUE);
	return S_OK;
}

static HRESULT WINAPI usb_on_d0_exit(IPnpCallback *iface, IWDFDevice *device, WDF_POWER_DEVICE_STATE next)
{
	struct usb *usb = get_callbacks(iface)->data;

	usb->power.exits++;
	usb->power.state = next;
	set_reader(usb, usb->interrupt, FALSE);
	log_event('X');
	return S_OK;
}

static struct IPnpCallbackVtbl usb_pnp_vtbl = {
	IUNKNOWN_METHODS, usb_on_d0_entry, usb_on_d0_exit, on_surprise_removal, on_query, on_query
};

static HRESULT WINAPI usb_on_arm(IPowerPolicyCallbackWakeFromS0 *iface, IWDFDevice *device)
{
	((struct usb *)get_callbacks(iface)->data)->power.armed++;
	return S_OK;
}

static void WINAPI usb_on_disarm(IPowerPolicyCallbackWakeFromS0 *iface, IWDFDevice *device)
{
	((struct usb *)get_callbacks(iface)->data)->power.disarmed++;
}

static void WINAPI usb_on_wake(IPowerPolicyCallbackWakeFromS0 *iface, IWDFDevice *device)
{
	((struct usb *)get_callbacks(iface)->data)->power.woken++;
}

static struct IPowerPolicyCallbackWakeFromS0Vtbl wake_from_s0_vtbl = {
	IUNKNOWN_METHODS, usb_on_arm, usb_on_disarm, usb_on_wake
};

/* not in a callback of the queue, which may run before the device is up again */
static DWORD WINAPI usb_change_idle(void *arg)
{
	struct thread *thread = arg;
	struct usb *usb = (struct usb *)thread->context;
	IWDFDevice2 *device;
	IWDFMemory *memory;
	HRESULT hr = S_OK;
	ULONG what;

	IWDFDevice_QueryInterface(usb->device, &IID_IWDFDevice2, (void **)&device);
	memcpy(&what, thread->path, sizeof(what));
	switch (what) {
	case UMDF1_IDLE_LOOK:
		break;
	case UMDF1_IDLE_SLEEP:
		hr = IWDFDevice2_AssignS0IdleSettings(device, IdleCanWakeFromS0, PowerDeviceD2, 100, IdleDoNotAllowUserControl,
						      WdfTrue);
		break;
	case UMDF1_IDLE_STAY_AWAKE:
		hr = IWDFDevice2_StopIdle(device, TRUE);
		break;
	case UMDF1_IDLE_SLEEP_AGAIN:
		IWDFDevice2_ResumeIdle(device);
		break;
	}
	IWDFDevice2_Release(device);
	if (!hr) {
		IWDFIoRequest_GetOutputMemory(thread->request, &memory);
		hr = IWDFMemory_CopyFromBuffer(memory, 0, &usb->power, sizeof(usb->power));
		IWDFMemory_Release(memory);
	}
	IWDFIoRequest_CompleteWithInformation(thread->request, hr, sizeof(usb->power));
	IWDFIoRequest_Release(thread->request);
	free(thread);
	return 0;
}

/* returns the status */
static HRESULT usb_control(struct target_test *test, struct usb *usb, UCHAR type, UCHAR request, USHORT value, IWDFMemory *memory,
			   USHORT size)
{
	struct report *report = test->report;
	WINUSB_SETUP_PACKET setup = { type, request, value, 0, size };
	WDFMEMORY_OFFSET part = { 0, size };
	HRESULT hr;

	IWDFIoRequest2_Reuse(test->request2, S_OK);
	test->target = (IWDFIoTarget *)usb->target;
	hr = IWDFUsbTargetDevice_FormatRequestForControlTransfer(usb->target, test->request, &setup, memory, memory ? &part : NULL);
	CHECK(hr == S_OK);
	return send_and_wait(test, 0, 0);
}

static void usb_queue(struct target_test *test, struct usb *usb, UCHAR request, ULONG size)
{
	struct report *report = test->report;
	HRESULT hr;

	IWDFMemory_CopyFromBuffer(test->in, 0, &size, sizeof(size));
	hr = usb_control(test, usb, 0x41, request, 0, test->in, 4);
	CHECK(hr == S_OK && test->completion.information == 4);
}

static HRESULT usb_read(struct target_test *test, IWDFUsbTargetPipe *pipe, IWDFMemory *memory, WDFMEMORY_OFFSET *part)
{
	struct report *report = test->report;
	HRESULT hr;

	IWDFIoRequest2_Reuse(test->request2, S_OK);
	test->target = (IWDFIoTarget *)pipe;
	hr = IWDFUsbTargetPipe_FormatRequestForRead(pipe, test->request, NULL, memory, part, NULL);
	CHECK(hr == S_OK);
	return hr;
}

static void check_usb_reader(struct usb *usb, struct target_test *test)
{
	struct report *report = test->report;
	HRESULT hr = S_OK;
	LONG reads;

	/* the one that has run since the device got its power */
	reads = usb->reads;
	ResetEvent(usb->event);
	usb_queue(test, usb, REQUEST_SEND_INTERRUPT, 20);
	CHECK(!WaitForSingleObject(usb->event, 5000));
	CHECK(usb->reads == reads + 1 && usb->size == 20 && usb->data[1] == (UCHAR)(usb->data[0] + 1));
	CHECK(usb->buffer_size == READER_HEADER + 32 + 4 && usb->context == usb->interrupt);
	CHECK(usb->kept && IWDFMemory_GetSize(usb->kept) == READER_HEADER + 32 + 4);
	set_reader(usb, usb->interrupt, FALSE);
	reads = usb->reads;
	ResetEvent(usb->event);
	usb_queue(test, usb, REQUEST_SEND_INTERRUPT, 10);
	CHECK(WaitForSingleObject(usb->event, 100) == WAIT_TIMEOUT && usb->reads == reads);
	set_reader(usb, usb->interrupt, TRUE);
	CHECK(!WaitForSingleObject(usb->event, 5000) && usb->size == 10);
	CHECK(!usb->failures);

	/* the reader of a pipe that stalls goes on afterwards */
	hr = configure_reader(usb, usb->in, 512, 0, 0);
	CHECK(hr == S_OK);
	ResetEvent(usb->event);
	set_reader(usb, usb->in, TRUE);
	usb_queue(test, usb, REQUEST_HALT_BULK, 0);
	CHECK(!WaitForSingleObject(usb->event, 5000));
	hr = usb->failure;
	CHECK(usb->failures == 1 && hr == HRESULT_FROM_WIN32(ERROR_GEN_FAILURE));
	Sleep(50);
	ResetEvent(usb->event);
	usb_queue(test, usb, REQUEST_SEND_BULK, 300);
	CHECK(!WaitForSingleObject(usb->event, 5000) && usb->size == 300 && usb->context == usb->in);
	set_reader(usb, usb->in, FALSE);
	CHECK(usb->failures == 1);

	/* the new pipes of a setting don't have readers */
	set_reader(usb, usb->interrupt, FALSE);
	hr = IWDFUsbInterface_SelectSetting(usb->iface, 0);
	CHECK(hr == S_OK);
	get_pipes(usb);
	hr = configure_reader(usb, usb->interrupt, 32, READER_HEADER, 4);
	CHECK(hr == S_OK);
	set_reader(usb, usb->interrupt, TRUE);
}

static DWORD WINAPI check_usb(void *arg)
{
	struct thread *thread = arg;
	struct usb *usb = (struct usb *)thread->context;
	struct report *report = &usb->report;
	IWDFUsbRequestCompletionParams *usb_params = NULL;
	IWDFRequestCompletionParams *params = NULL;
	WINUSB_SETUP_PACKET setup = { 0 };
	IWDFMemory *big, *memory;
	OVERLAPPED ov = { 0 };
	struct target_test test;
	WDFMEMORY_OFFSET part;
	struct test_log log;
	SIZE_T size, offset;
	ULONG count, value;
	IWDFDevice3 *device3;
	UCHAR *data, flag;
	HANDLE handle;
	HRESULT hr;
	int i;

	IWDFDevice_QueryInterface(usb->device, &IID_IWDFDevice3, (void **)&device3);
	begin_test(&test, usb->driver, device3, report);
	/* the program reads that afterwards */
	IWDFIoRequest_GetDeviceIoControlParameters(thread->request, NULL, &size, NULL);
	if (size) {
		IWDFIoRequest_GetInputMemory(thread->request, &memory);
		IWDFMemory_CopyToBuffer(memory, 0, &count, sizeof(count));
		IWDFMemory_Release(memory);
		usb_queue(&test, usb, REQUEST_SEND_BULK, count);
		goto done;
	}
	hr = IWDFDriver_CreateWdfMemory(usb->driver, 4096, NULL, (IWDFObject *)test.request, &big);
	CHECK(hr == S_OK);
	data = IWDFMemory_GetDataBuffer(big, NULL);
	hr = usb_control(&test, usb, 0x41, REQUEST_RESTART, 0, NULL, 0);
	CHECK(hr == S_OK);

	/* control transfers */
	hr = usb_control(&test, usb, 0xc1, REQUEST_ECHO, 20, test.out, 30);
	CHECK(hr == S_OK && test.completion.information == 20 && test.completion.type == WdfRequestUsb);
	IWDFMemory_CopyToBuffer(test.out, 0, data, 30);
	CHECK(data[0] == 0xc1 && data[1] == REQUEST_ECHO && data[2] == 20 && data[8] == 8 && data[19] == 19);
	IWDFIoRequest_GetCompletionParams(test.request, &params);
	hr = IWDFRequestCompletionParams_QueryInterface(params, &IID_IWDFUsbRequestCompletionParams, (void **)&usb_params);
	CHECK(hr == S_OK);
	if (!hr) {
		CHECK(IWDFUsbRequestCompletionParams_GetCompletedUsbRequestType(usb_params) ==
		      WdfUsbRequestTypeDeviceControlTransfer);
		IWDFUsbRequestCompletionParams_GetDeviceControlTransferParameters(usb_params, &memory, &count, &offset, &setup);
		CHECK(memory == test.out && count == 20 && !offset && setup.Request == REQUEST_ECHO && setup.Length == 30);
		if (memory)
			IWDFMemory_Release(memory);
		IWDFUsbRequestCompletionParams_Release(usb_params);
	}
	IWDFRequestCompletionParams_Release(params);
	memcpy(IWDFMemory_GetDataBuffer(test.in, NULL), "remember", 8);
	hr = usb_control(&test, usb, 0x41, REQUEST_STORE, 0, test.in, 8);
	CHECK(hr == S_OK && test.completion.information == 8);
	hr = usb_control(&test, usb, 0xc1, REQUEST_LOAD, 0, test.out, 64);
	CHECK(hr == S_OK && test.completion.information == 8);
	CHECK(!memcmp(IWDFMemory_GetDataBuffer(test.out, NULL), "remember", 8));
	hr = usb_control(&test, usb, 0x41, 99, 0, NULL, 0);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_GEN_FAILURE));

	/* pipes */
	usb_queue(&test, usb, REQUEST_SEND_BULK, 3000);
	usb_read(&test, usb->in, big, NULL);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == S_OK && test.completion.information == 3000 && data[0] == 0 && data[2999] == (UCHAR)2999);
	IWDFIoRequest_GetCompletionParams(test.request, &params);
	hr = IWDFRequestCompletionParams_QueryInterface(params, &IID_IWDFUsbRequestCompletionParams, (void **)&usb_params);
	CHECK(hr == S_OK && IWDFUsbRequestCompletionParams_GetCompletedUsbRequestType(usb_params) == WdfUsbRequestTypePipeRead);
	IWDFUsbRequestCompletionParams_GetPipeReadParameters(usb_params, &memory, &size, &offset);
	CHECK(memory == big && size == 3000 && !offset);
	IWDFMemory_Release(memory);
	IWDFUsbRequestCompletionParams_Release(usb_params);
	IWDFRequestCompletionParams_Release(params);

	usb_control(&test, usb, 0xc1, REQUEST_LOG, 0, test.out, sizeof(log));
	for (i = 0; i < 4096; i++)
		data[i] = i;
	IWDFIoRequest2_Reuse(test.request2, S_OK);
	part.BufferOffset = 96;
	part.BufferLength = 1000;
	test.target = (IWDFIoTarget *)usb->out;
	hr = IWDFUsbTargetPipe_FormatRequestForWrite(usb->out, test.request, NULL, big, &part, NULL);
	CHECK(hr == S_OK);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == S_OK && test.completion.information == 1000 && test.completion.type == WdfRequestUsb);
	IWDFIoRequest_GetCompletionParams(test.request, &params);
	hr = IWDFRequestCompletionParams_QueryInterface(params, &IID_IWDFUsbRequestCompletionParams, (void **)&usb_params);
	CHECK(hr == S_OK && IWDFUsbRequestCompletionParams_GetCompletedUsbRequestType(usb_params) == WdfUsbRequestTypePipeWrite);
	IWDFUsbRequestCompletionParams_GetPipeWriteParameters(usb_params, &memory, &size, &offset);
	CHECK(memory == big && size == 1000 && offset == 96);
	IWDFMemory_Release(memory);
	IWDFUsbRequestCompletionParams_Release(usb_params);
	IWDFRequestCompletionParams_Release(params);
	hr = usb_control(&test, usb, 0xc1, REQUEST_LOG, 0, test.out, sizeof(log));
	IWDFMemory_CopyToBuffer(test.out, 0, &log, sizeof(log));
	for (i = 0, count = 0; i < 1000; i++)
		count = count * 31 + data[96 + i];
	CHECK(hr == S_OK && log.count == 1 && log.total == 1000 && log.sum == count);

	/* that end early */
	usb_read(&test, usb->in, big, NULL);
	hr = send_and_wait(&test, WDF_REQUEST_SEND_OPTION_TIMEOUT, -500000);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT));
	usb_read(&test, usb->in, big, NULL);
	send_async(&test);
	CHECK(WaitForSingleObject(test.completion.event, 20) == WAIT_TIMEOUT);
	CHECK(IWDFIoRequest_CancelSentRequest(test.request));
	CHECK(!WaitForSingleObject(test.completion.event, 5000));
	hr = test.completion.status;
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED) && test.completion.target == (IWDFIoTarget *)usb->in);
	usb_read(&test, usb->in, big, NULL);
	send_async(&test);
	hr = IWDFUsbTargetPipe_Abort(usb->in);
	CHECK(hr == S_OK && !WaitForSingleObject(test.completion.event, 5000));
	hr = test.completion.status;
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));

	usb_queue(&test, usb, REQUEST_HALT_BULK, 0);
	usb_read(&test, usb->in, big, NULL);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_GEN_FAILURE));
	hr = IWDFUsbTargetPipe_Reset(usb->in);
	CHECK(hr == S_OK);
	usb_queue(&test, usb, REQUEST_SEND_BULK, 100);
	part.BufferOffset = 100;
	part.BufferLength = 600;
	usb_read(&test, usb->in, big, &part);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == S_OK && test.completion.information == 100 && data[99] == 99 && data[101] == (UCHAR)(data[100] + 1));
	hr = IWDFUsbTargetPipe_Flush(usb->in);
	CHECK(hr == S_OK);

	/* policies */
	count = sizeof(value);
	hr = IWDFUsbTargetPipe_RetrievePipePolicy(usb->in, PIPE_TRANSFER_TIMEOUT, &count, &value);
	CHECK(hr == S_OK && count == sizeof(value) && !value);
	value = 60;
	hr = IWDFUsbTargetPipe_SetPipePolicy(usb->in, PIPE_TRANSFER_TIMEOUT, sizeof(value), &value);
	CHECK(hr == S_OK);
	usb_read(&test, usb->in, big, NULL);
	hr = send_and_wait(&test, 0, 0);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT));
	value = 0;
	hr = IWDFUsbTargetPipe_SetPipePolicy(usb->in, PIPE_TRANSFER_TIMEOUT, sizeof(value), &value);
	CHECK(hr == S_OK);
	flag = TRUE;
	hr = IWDFUsbTargetDevice_SetPowerPolicy(usb->target, AUTO_SUSPEND, sizeof(flag), &flag);
	CHECK(hr == S_OK);
	flag = 0;
	count = sizeof(flag);
	hr = IWDFUsbTargetDevice_RetrievePowerPolicy(usb->target, AUTO_SUSPEND, &count, &flag);
	CHECK(hr == S_OK && count == 1 && flag);
	flag = FALSE;
	IWDFUsbTargetDevice_SetPowerPolicy(usb->target, AUTO_SUSPEND, sizeof(flag), &flag);

	/* without the framework */
	handle = IWDFUsbTargetDevice_GetWinUsbHandle(usb->target);
	setup.RequestType = 0xc1;
	setup.Request = REQUEST_ECHO;
	setup.Value = 12;
	setup.Length = 12;
	memset(data, 0, 12);
	hr = WinUsb_ControlTransfer(handle, setup, data, 12, &count, NULL) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
	CHECK(hr == S_OK && count == 12 && data[1] == REQUEST_ECHO && data[11] == 11);
	ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	hr = WinUsb_ReadPipe(handle, 0x82, data, 512, NULL, &ov) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_IO_PENDING));
	usb_queue(&test, usb, REQUEST_SEND_BULK, 50);
	CHECK(!WaitForSingleObject(ov.hEvent, 5000));
	hr = WinUsb_GetOverlappedResult(handle, &ov, &count, FALSE) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
	CHECK(hr == S_OK && count == 50);
	CloseHandle(ov.hEvent);

	check_usb_reader(usb, &test);

	IWDFMemory_Release(big);
done:
	end_test(&test);
	IWDFDevice3_Release(device3);
	IWDFIoRequest_GetOutputMemory(thread->request, &memory);
	hr = IWDFMemory_CopyFromBuffer(memory, 0, report, sizeof(*report));
	IWDFMemory_Release(memory);
	IWDFIoRequest_CompleteWithInformation(thread->request, hr, sizeof(*report));
	IWDFIoRequest_Release(thread->request);
	free(thread);
	return 0;
}

static void WINAPI usb_on_ioctl(IQueueCallbackDeviceIoControl *iface, IWDFIoQueue *queue, IWDFIoRequest *request, ULONG code,
				SIZE_T in_size, SIZE_T out_size)
{
	struct callbacks *callbacks = get_callbacks(iface);

	if (code == IOCTL_UMDF1_USB)
		start_thread(check_usb, callbacks->data, request);
	else if (code == IOCTL_UMDF1_POWER)
		start_thread(usb_change_idle, callbacks->data, request);
	else
		IWDFIoRequest_Complete(request, HRESULT_FROM_WIN32(ERROR_INVALID_FUNCTION));
}

static struct IQueueCallbackDeviceIoControlVtbl usb_ioctl_vtbl = { IUNKNOWN_METHODS, usb_on_ioctl };

/* the end of a request from a program that has gone to the device */
static void WINAPI usb_on_completion(IRequestCallbackRequestCompletion *iface, IWDFIoRequest *request, IWDFIoTarget *target,
				     IWDFRequestCompletionParams *params, void *context)
{
	IWDFIoRequest_CompleteWithInformation(request, IWDFRequestCompletionParams_GetCompletionStatus(params),
					      IWDFRequestCompletionParams_GetInformation(params));
}

static struct IRequestCallbackRequestCompletionVtbl usb_completion_vtbl = { IUNKNOWN_METHODS, usb_on_completion };

static void usb_pass_on(struct callbacks *callbacks, IWDFIoRequest *request, BOOL read)
{
	struct usb *usb = callbacks->data;
	IWDFUsbTargetPipe *pipe = read ? usb->in : usb->out;
	IWDFMemory *memory = NULL;
	HRESULT hr;

	if (read) {
		IWDFIoRequest_GetOutputMemory(request, &memory);
		hr = IWDFUsbTargetPipe_FormatRequestForRead(pipe, request, NULL, memory, NULL, NULL);
	} else {
		IWDFIoRequest_GetInputMemory(request, &memory);
		hr = IWDFUsbTargetPipe_FormatRequestForWrite(pipe, request, NULL, memory, NULL, NULL);
	}
	if (memory)
		IWDFMemory_Release(memory);
	IWDFIoRequest_SetCompletionCallback(request, (IRequestCallbackRequestCompletion *)&callbacks->ifaces[COMPLETION], NULL);
	if (FAILED(hr) || FAILED(hr = IWDFIoRequest_Send(request, (IWDFIoTarget *)pipe, 0, 0)))
		IWDFIoRequest_Complete(request, hr);
}

static void WINAPI usb_on_read(IQueueCallbackRead *iface, IWDFIoQueue *queue, IWDFIoRequest *request, SIZE_T size)
{
	usb_pass_on(get_callbacks(iface), request, TRUE);
}

static struct IQueueCallbackReadVtbl usb_read_vtbl = { IUNKNOWN_METHODS, usb_on_read };

static void WINAPI usb_on_write(IQueueCallbackWrite *iface, IWDFIoQueue *queue, IWDFIoRequest *request, SIZE_T size)
{
	usb_pass_on(get_callbacks(iface), request, FALSE);
}

static struct IQueueCallbackWriteVtbl usb_write_vtbl = { IUNKNOWN_METHODS, usb_on_write };

static void destroy_usb(void *data)
{
	struct usb *usb = data;

	log_event('D');
	CloseHandle(usb->event);
	free(usb);
}

static HRESULT add_usb_device(IWDFDriver *driver, IWDFDeviceInitialize *init)
{
	struct usb *usb = calloc(1, sizeof(*usb));
	WDF_PROPERTY_STORE_DISPOSITION disposition;
	struct callbacks *callbacks;
	IWDFNamedPropertyStore *store;
	IWDFIoQueue *queue;
	PROPVARIANT value;
	HRESULT hr;

	usb->driver = driver;
	usb->event = CreateEventA(NULL, TRUE, FALSE, NULL);
	callbacks = create_callbacks(HAS(PNP) | HAS(HARDWARE) | HAS(WAKE_FROM_S0) | HAS(ON_READ) | HAS(ON_WRITE) | HAS(ON_IOCTL) |
				     HAS(COMPLETION) | HAS(CLEANUP) | HAS(READER_COMPLETED) | HAS(READERS_FAILED), usb, destroy_usb);
	callbacks->ifaces[PNP].vtbl = &usb_pnp_vtbl;
	callbacks->ifaces[HARDWARE].vtbl = &usb_hardware_vtbl;
	callbacks->ifaces[ON_READ].vtbl = &usb_read_vtbl;
	callbacks->ifaces[ON_WRITE].vtbl = &usb_write_vtbl;
	callbacks->ifaces[ON_IOCTL].vtbl = &usb_ioctl_vtbl;
	callbacks->ifaces[COMPLETION].vtbl = &usb_completion_vtbl;
	callbacks->ifaces[CLEANUP].vtbl = &memory_cleanup_vtbl;
	callbacks->old_hardware = TRUE;
	usb->callbacks = callbacks;

	IWDFDeviceInitialize_SetLockingConstraint(init, WdfDeviceLevel);
	IWDFDeviceInitialize_SetPowerPolicyOwnership(init, TRUE);
	if (!IWDFDeviceInitialize_RetrieveDevicePropertyStore(init, WDF_PROPERTY_STORE_HARDWARE_KEY_ROOT, WdfPropertyStoreNormal,
							      &store, &disposition)) {
		usb->can_wake = !IWDFNamedPropertyStore_GetNamedValue(store, L"CanWake", &value);
		IWDFNamedPropertyStore_Release(store);
	}
	hr = IWDFDriver_CreateDevice(driver, init, get_unknown(callbacks), &usb->device);
	if (!hr) {
		hr = IWDFDevice_CreateIoQueue(usb->device, get_unknown(callbacks), TRUE, WdfIoQueueDispatchParallel, TRUE, FALSE,
					      &queue);
		if (!hr)
			IWDFIoQueue_Release(queue);
		if (!hr)
			hr = IWDFDevice_CreateDeviceInterface(usb->device, &interface_guid, NULL);
		IWDFDevice_Release(usb->device);
	}
	callbacks_Release(get_unknown(callbacks));
	return hr;
}

/***** the driver *****/

static HRESULT create_default_queue(struct device *context)
{
	struct callbacks *callbacks = create_callbacks(HAS(ON_CREATE) | HAS(ON_IOCTL) | HAS(IO_STOP), context, NULL);
	IWDFIoQueue *queue, *second = (IWDFIoQueue *)1;
	HRESULT hr;

	hr = IWDFDevice3_CreateIoQueue(context->device, get_unknown(callbacks), TRUE, WdfIoQueueDispatchParallel, TRUE, FALSE,
				       &queue);
	if (!hr) {
		struct report *report = &context->state.report;

		CHECK(IWDFDevice3_CreateIoQueue(context->device, get_unknown(callbacks), TRUE, WdfIoQueueDispatchParallel, TRUE,
						FALSE, &second) && !second);
		IWDFDevice3_GetDefaultIoQueue(context->device, &second);
		CHECK(second == queue);
		IWDFIoQueue_Release(second);
		IWDFIoQueue_Release(queue);
	}
	callbacks_Release(get_unknown(callbacks));
	return hr;
}

static HRESULT create_queues(struct device *context, struct callbacks *callbacks)
{
	IWDFDevice3 *device = context->device;
	struct callbacks *queue_callbacks;
	WUDF_WORKITEM_CONFIG item = { sizeof(item), work };
	HRESULT hr;

	/* version 1 also takes it later, unlike version 2 */
	if (!context->late_queue && (hr = create_default_queue(context)))
		return hr;

	queue_callbacks = create_callbacks(HAS(ON_READ) | HAS(ON_WRITE) | HAS(ON_DEFAULT), context, NULL);
	hr = IWDFDevice3_CreateIoQueue(device, get_unknown(queue_callbacks), FALSE, WdfIoQueueDispatchSequential, TRUE, FALSE,
				       &context->others);
	callbacks_Release(get_unknown(queue_callbacks));
	if (hr)
		return hr;
	IWDFIoQueue_Release(context->others);
	if ((hr = IWDFIoQueue_ConfigureRequestDispatching(context->others, WdfRequestRead, TRUE)) ||
	    (hr = IWDFDevice3_ConfigureRequestDispatching(device, context->others, WdfRequestWrite, TRUE)) ||
	    (hr = IWDFIoQueue_ConfigureRequestDispatching(context->others, WdfRequestFlushBuffers, TRUE)) ||
	    (hr = IWDFIoQueue_ConfigureRequestDispatching(context->others, WdfRequestQueryInformation, TRUE)) ||
	    (hr = IWDFIoQueue_ConfigureRequestDispatching(context->others, WdfRequestSetInformation, TRUE)))
		return hr;

	queue_callbacks = create_callbacks(HAS(CANCELED_ON_QUEUE), context, NULL);
	hr = IWDFDevice3_CreateIoQueue(device, get_unknown(queue_callbacks), FALSE, WdfIoQueueDispatchManual, FALSE, FALSE,
				       &context->parked);
	callbacks_Release(get_unknown(queue_callbacks));
	if (hr)
		return hr;
	IWDFIoQueue_Release(context->parked);

	hr = IWDFDevice3_CreateWorkItem(device, &item, (IWDFObject *)device, &context->item);
	if (!hr)
		IWDFWorkItem_Release(context->item);
	return hr;
}

static HRESULT add_device(IWDFDriver *driver, IWDFDeviceInitialize *init)
{
	struct device *context = calloc(1, sizeof(*context));
	struct report *report = &context->state.report;
	WDF_PROPERTY_STORE_DISPOSITION disposition = 0;
	IWDFNamedPropertyStore *store;
	struct callbacks *callbacks;
	IWDFDevice *device;
	WCHAR id[100];
	DWORD length = 100;
	PROPVARIANT value;
	HRESULT hr;

	context->state.size = sizeof(context->state);
	context->state.pid = GetCurrentProcessId();
	callbacks = create_callbacks(HAS(PNP) | HAS(HARDWARE) | HAS(SELF_MANAGED) | HAS(FILE_CLEANUP) | HAS(FILE_CLOSE) |
				     HAS(REMOTE_INTERFACES), context, destroy_device);

	check_driver(report, driver);
	hr = IWDFDeviceInitialize_RetrieveDeviceInstanceId(init, id, &length);
	CHECK(hr == S_OK && length == wcslen(id) + 1 && !wcsnicmp(id, L"ROOT\\LSWUMDF1\\", 14));
	IWDFDeviceInitialize_SetLockingConstraint(init, None);
	hr = IWDFDeviceInitialize_RetrieveDevicePropertyStore(init, WDF_PROPERTY_STORE_HARDWARE_KEY_ROOT, WdfPropertyStoreNormal,
							      &store, &disposition);
	CHECK(hr == S_OK && disposition == OpenedExistingStore);
	if (!hr) {
		hr = IWDFNamedPropertyStore_GetNamedValue(store, L"FromInf", &value);
		CHECK(hr == S_OK && value.vt == VT_UI4 && value.ulVal == 0x1234);
		if (!IWDFNamedPropertyStore_GetNamedValue(store, L"Synchronized", &value))
			IWDFDeviceInitialize_SetLockingConstraint(init, WdfDeviceLevel), context->late_queue = TRUE;
		IWDFNamedPropertyStore_Release(store);
	}
	CHECK(IWDFDeviceInitialize_GetPnpCapability(init, WdfPnpCapSurpriseRemovalOk) == WdfUseDefault);
	IWDFDeviceInitialize_SetPnpCapability(init, WdfPnpCapSurpriseRemovalOk, WdfTrue);
	CHECK(IWDFDeviceInitialize_GetPnpCapability(init, WdfPnpCapSurpriseRemovalOk) == WdfTrue);
	IWDFDeviceInitialize_SetPowerPolicyOwnership(init, TRUE);

	hr = IWDFDriver_CreateDevice(driver, init, get_unknown(callbacks), &device);
	callbacks_Release(get_unknown(callbacks));
	if (hr)
		return hr;
	IWDFDevice_QueryInterface(device, &IID_IWDFDevice3, (void **)&context->device);
	IWDFDevice_Release(device);
	IWDFDevice_Release(device);
	IWDFDevice_AssignContext(device, NULL, context);

	if ((hr = create_queues(context, callbacks)) || (hr = IWDFDevice3_CreateDeviceInterface(device, &interface_guid, NULL)) ||
	    (hr = IWDFDevice3_CreateDeviceInterface(device, &reader_guid, NULL)) ||
	    (hr = IWDFDevice3_CreateSymbolicLink(device, UMDF_LINK)))
		return hr;
	check_device(report, driver, context->device);
	check_objects(report, driver, context->device);
	check_stores(report, context->device);
	check_sockets(report);
	check_interrupt(report, context->device);
	return S_OK;
}

typedef HRESULT add_device_func(IWDFDriver *driver, IWDFDeviceInitialize *init);

struct driver {
	add_device_func *add;
	IWDFDriver *driver;
};

static HRESULT WINAPI on_initialize(IDriverEntry *iface, IWDFDriver *driver)
{
	struct driver *context = get_callbacks(iface)->data;

	context->driver = driver;
	return S_OK;
}

static HRESULT WINAPI on_device_add(IDriverEntry *iface, IWDFDriver *driver, IWDFDeviceInitialize *init)
{
	struct driver *context = get_callbacks(iface)->data;

	if (driver != context->driver)
		return E_UNEXPECTED;
	return context->add(driver, init);
}

static void WINAPI on_deinitialize(IDriverEntry *iface, IWDFDriver *driver)
{
	struct driver *context = get_callbacks(iface)->data;

	if (context->add != add_filter)
		log_event('U');
}

static struct IDriverEntryVtbl driver_entry_vtbl = {
	IUNKNOWN_METHODS, on_initialize, on_device_add, on_deinitialize
};

static HRESULT WINAPI create_instance(IClassFactory *iface, IUnknown *outer, REFIID iid, void **out)
{
	struct driver *context = calloc(1, sizeof(*context));
	struct callbacks *callbacks;
	HRESULT hr;

	context->add = get_callbacks(iface)->data;
	callbacks = create_callbacks(HAS(DRIVER_ENTRY), context, free);
	hr = IUnknown_QueryInterface(get_unknown(callbacks), iid, out);
	callbacks_Release(get_unknown(callbacks));
	return hr;
}

static HRESULT WINAPI lock_server(IClassFactory *iface, BOOL lock)
{
	return S_OK;
}

static struct IClassFactoryVtbl class_factory_vtbl = { IUNKNOWN_METHODS, create_instance, lock_server };

static const struct interface_info interfaces[CALLBACKS] = {
	[DRIVER_ENTRY]		= { &IID_IDriverEntry, &driver_entry_vtbl },
	[CLASS_FACTORY]		= { &IID_IClassFactory, &class_factory_vtbl },
	[PNP]			= { &IID_IPnpCallback, &pnp_vtbl },
	[HARDWARE]		= { &IID_IPnpCallbackHardware2, &hardware_vtbl },
	[SELF_MANAGED]		= { &IID_IPnpCallbackSelfManagedIo, &self_managed_vtbl },
	[FILE_CLEANUP]		= { &IID_IFileCallbackCleanup, &file_cleanup_vtbl },
	[FILE_CLOSE]		= { &IID_IFileCallbackClose, &file_close_vtbl },
	[REMOTE_INTERFACES]	= { &IID_IPnpCallbackRemoteInterfaceNotification, &remote_arrival_vtbl },
	[WAKE_FROM_S0]		= { &IID_IPowerPolicyCallbackWakeFromS0, &wake_from_s0_vtbl },
	[ON_CREATE]		= { &IID_IQueueCallbackCreate, &create_vtbl },
	[ON_READ]		= { &IID_IQueueCallbackRead, &read_vtbl },
	[ON_WRITE]		= { &IID_IQueueCallbackWrite, &write_vtbl },
	[ON_IOCTL]		= { &IID_IQueueCallbackDeviceIoControl, &ioctl_vtbl },
	[ON_DEFAULT]		= { &IID_IQueueCallbackDefaultIoHandler, &default_vtbl },
	[IO_STOP]		= { &IID_IQueueCallbackIoStop, &io_stop_vtbl },
	[CANCELED_ON_QUEUE]	= { &IID_IQueueCallbackIoCanceledOnQueue, &canceled_vtbl },
	[STATE_CHANGE]		= { &IID_IQueueCallbackStateChange, &state_change_vtbl },
	[CLEANUP]		= { &IID_IObjectCleanup, &cleanup_vtbl },
	[CANCEL]		= { &IID_IRequestCallbackCancel, &cancel_vtbl },
	[COMPLETION]		= { &IID_IRequestCallbackRequestCompletion, &completion_vtbl },
	[REMOTE_EVENT]		= { &IID_IRemoteInterfaceCallbackEvent, &remote_event_vtbl },
	[REMOTE_REMOVAL]	= { &IID_IRemoteInterfaceCallbackRemoval, &remote_removal_vtbl },
	[IMPERSONATE]		= { &IID_IImpersonateCallback, &impersonate_vtbl },
	[READER_COMPLETED]	= { &IID_IUsbTargetPipeContinuousReaderCallbackReadComplete, &reader_vtbl },
	[READERS_FAILED]	= { &IID_IUsbTargetPipeContinuousReaderCallbackReadersFailed, &reader_failure_vtbl },
};

HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void **out)
{
	struct callbacks *callbacks;
	add_device_func *add;
	HRESULT hr;

	*out = NULL;
	if (IsEqualGUID(clsid, &driver_clsid))
		add = add_device;
	else if (IsEqualGUID(clsid, &filter_clsid))
		add = add_filter;
	else if (IsEqualGUID(clsid, &usb_clsid))
		add = add_usb_device;
	else
		return CLASS_E_CLASSNOTAVAILABLE;
	callbacks = create_callbacks(HAS(CLASS_FACTORY), add, NULL);
	hr = IUnknown_QueryInterface(get_unknown(callbacks), iid, out);
	callbacks_Release(get_unknown(callbacks));
	return hr;
}

/* for a copy of this file with the name of what brings a newer framework to an older Windows */
DWORD CALLBACK CoDeviceInstall(DI_FUNCTION function, HDEVINFO set, SP_DEVINFO_DATA *device, void *context)
{
	RegSetKeyValueA(HKEY_LOCAL_MACHINE, UMDF1_KEY, "Function", REG_DWORD, &function, sizeof(DWORD));
	return ERROR_NOT_SUPPORTED;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
	return TRUE;
}
