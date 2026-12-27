/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Devices that a program makes (SwDeviceCreate), queries that report them as they come and go
 * (DevCreateObjectQuery), and private namespaces.  All of it is what VPN programs use to have a network
 * adapter only while they run.
 */
#define INITGUID
#include "wintest.h"
#include <sddl.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include "swdevice.h"

DEFINE_DEVPROPKEY(KEY_InstanceId, 0x78c34fc8, 0x104a, 0x4aca, 0x9e, 0xa4, 0x52, 0x4d, 0x52, 0x99, 0x6e, 0x57, 256);
DEFINE_DEVPROPKEY(KEY_FriendlyName, 0xa45c254e, 0xdf1c, 0x4efd, 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0, 14);
DEFINE_DEVPROPKEY(KEY_Interface_Enabled, 0x026e516e, 0xb814, 0x414b, 0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22, 3);
DEFINE_DEVPROPKEY(KEY_Interface_ClassGuid, 0x026e516e, 0xb814, 0x414b, 0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22, 4);
DEFINE_DEVPROPKEY(KEY_Own, 0x3361c968, 0x2f2e, 0x4660, 0xb4, 0x7e, 0x69, 0x9c, 0xdc, 0x4c, 0x32, 0xb9, 7);
DEFINE_GUID(OWN_CLASS, 0x6a1b2c3d, 0x55aa, 0x4711, 0x90, 0x01, 0x4c, 0x53, 0x57, 0x00, 0x00, 0x01);

#define ROOT L"HTREE\\ROOT\\0"

struct result {
	HANDLE done;
	HRESULT hr;
	WCHAR id[MAX_DEVICE_ID_LEN];
	LONG calls;
	BOOL close;
};

static void WINAPI created(HSWDEVICE device, HRESULT hr, void *context, const WCHAR *id)
{
	struct result *result = context;

	result->hr = hr;
	if (id)
		wcscpy(result->id, id);
	InterlockedIncrement(&result->calls);
	if (result->close)
		pSwDeviceClose(device);
	SetEvent(result->done);
}

static HRESULT create(const WCHAR *instance, const TEST_DEVPROPERTY *prop, ULONG count, struct result *result, HSWDEVICE *device)
{
	SW_DEVICE_CREATE_INFO info = { sizeof(info) };
	HRESULT hr;

	info.pszInstanceId = instance;
	info.pszzHardwareIds = L"LswTest\\Device\0LswTest\\Other\0";
	info.pszDeviceDescription = L"LSW test device";
	info.pszDeviceLocation = L"nowhere";
	info.CapabilityFlags = SWCapRemovable | SWCapSilentInstall;
	result->done = CreateEventA(NULL, FALSE, FALSE, NULL);
	hr = pSwDeviceCreate(L"LswTest", ROOT, &info, count, prop, created, result, device);
	if (hr == S_OK && WaitForSingleObject(result->done, 60000))
		hr = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
	return hr;
}

static BOOL is_present(const WCHAR *id)
{
	DEVINST node;

	return !CM_Locate_DevNodeW(&node, (WCHAR *)id, CM_LOCATE_DEVNODE_NORMAL);
}

static void test_create(void)
{
	WCHAR text[256];
	TEST_DEVPROPERTY prop = { { KEY_FriendlyName }, DEVPROP_TYPE_STRING };
	SW_DEVICE_CREATE_INFO info = { sizeof(info) };
	struct result result = { 0 }, other = { 0 };
	HSWDEVICE device, device2;
	ULONG type, size, status, problem;
	DEVINST node, parent;
	HRESULT hr;
	int life;

	hr = pSwDeviceCreate(L"LswTest", ROOT, NULL, 0, NULL, created, &result, &device);
	CHECK(hr == E_INVALIDARG, "%#lx", hr);
	info.pszInstanceId = L"x";
	hr = pSwDeviceCreate(L"LswTest", ROOT, &info, 0, NULL, NULL, &result, &device);
	CHECK(hr == E_INVALIDARG, "%#lx", hr);
	info.cbSize = 7;
	hr = pSwDeviceCreate(L"LswTest", ROOT, &info, 0, NULL, created, &result, &device);
	CHECK(hr == E_INVALIDARG, "%#lx", hr);
	CHECK(!result.calls, "called");

	prop.Buffer = L"My friend";
	prop.BufferSize = sizeof(L"My friend");
	hr = create(L"one", &prop, 1, &result, &device);
	CHECK(hr == S_OK && result.hr == S_OK && result.calls == 1, "%#lx %#lx %ld", hr, result.hr, result.calls);
	CHECK(!lstrcmpiW(result.id, L"SWD\\LswTest\\one"), "%ls", result.id);
	CHECK(!CM_Locate_DevNodeW(&node, result.id, CM_LOCATE_DEVNODE_NORMAL), "not there");
	CHECK(!CM_Get_DevNode_Status(&status, &problem, node, 0), "no status");
	CHECK((status & DN_STARTED) && !problem, "status %#lx, problem %lu", status, problem);
	CHECK(!CM_Get_Parent(&parent, node, 0), "no parent");

	size = sizeof(text);
	CHECK(!CM_Get_DevNode_Registry_PropertyW(node, CM_DRP_FRIENDLYNAME, &type, text, &size, 0) &&
	      !wcscmp(text, L"My friend"), "wrong friendly name");
	size = sizeof(text);
	CHECK(!CM_Get_DevNode_Registry_PropertyW(node, CM_DRP_DEVICEDESC, &type, text, &size, 0) &&
	      !wcscmp(text, L"LSW test device"), "wrong description %ls", text);
	size = sizeof(text);
	CHECK(!CM_Get_DevNode_Registry_PropertyW(node, CM_DRP_HARDWAREID, &type, text, &size, 0) &&
	      type == REG_MULTI_SZ && !wcscmp(text, L"LswTest\\Device"), "wrong hardware id");

	/* there can be one only */
	hr = create(L"one", NULL, 0, &other, &device2);
	CHECK(hr == S_OK && other.hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), "%#lx %#lx", hr, other.hr);
	if (hr == S_OK)
		pSwDeviceClose(device2);
	CHECK(is_present(result.id), "gone");

	prop.CompKey.Key = KEY_Own;
	hr = pSwDevicePropertySet(device, 1, &prop);
	CHECK(hr == S_OK, "%#lx", hr);
	size = sizeof(text);
	CHECK(!CM_Get_DevNode_PropertyW(node, &KEY_Own, &type, (BYTE *)text, &size, 0) && type == DEVPROP_TYPE_STRING &&
	      !wcscmp(text, L"My friend"), "wrong property");

	life = 5;
	hr = pSwDeviceGetLifetime(device, &life);
	CHECK(hr == S_OK && life == SWLifetimeHandle, "%#lx %d", hr, life);

	pSwDeviceClose(device);
	CHECK(!is_present(result.id), "still there");

	/* and at once again */
	hr = create(L"one", NULL, 0, &result, &device);
	CHECK(hr == S_OK && result.hr == S_OK && result.calls == 2, "%#lx %#lx %ld", hr, result.hr, result.calls);
	CHECK(is_present(result.id), "gone");

	/* a device that stays */
	hr = pSwDeviceSetLifetime(device, SWLifetimeParentPresent);
	CHECK(hr == S_OK, "%#lx", hr);
	pSwDeviceClose(device);
	CHECK(is_present(result.id), "gone");
	hr = create(L"one", NULL, 0, &result, &device);
	CHECK(hr == S_OK && result.hr == S_OK, "%#lx %#lx", hr, result.hr);
	life = 5;
	hr = pSwDeviceGetLifetime(device, &life);
	CHECK(hr == S_OK && life == SWLifetimeParentPresent, "%#lx %d", hr, life);
	hr = pSwDeviceSetLifetime(device, SWLifetimeHandle);
	CHECK(hr == S_OK, "%#lx", hr);
	pSwDeviceClose(device);
	CHECK(!is_present(result.id), "still there");

	/* closed in the callback, and before it */
	memset(&other, 0, sizeof(other));
	other.close = TRUE;
	hr = create(L"two", NULL, 0, &other, &device);
	CHECK(hr == S_OK && other.hr == S_OK && other.calls == 1, "%#lx %#lx %ld", hr, other.hr, other.calls);
	CHECK(!is_present(other.id), "still there");
	info.cbSize = sizeof(info);
	info.pszInstanceId = L"three";
	hr = pSwDeviceCreate(L"LswTest", ROOT, &info, 0, NULL, created, &result, &device);
	CHECK(hr == S_OK, "%#lx", hr);
	pSwDeviceClose(device);
	life = result.calls;
	Sleep(500);
	CHECK(result.calls == life, "callback after the device is closed");
}

struct query {
	HANDLE event;
	LONG count[4], completed, closed;
	WCHAR path[256];
};

static void WINAPI query_result(HDEVQUERY handle, void *context, const DEV_QUERY_RESULT_ACTION_DATA *data)
{
	struct query *query = context;

	if (data->Action == QueryResultStateChange) {
		CHECK(data->Data.State == QueryStateEnumCompleted || data->Data.State == QueryStateClosed, "state %d",
		      data->Data.State);
		if (data->Data.State == QueryStateClosed)
			query->closed++;
		else
			query->completed++;
	} else {
		if (data->Action == QueryResultAdd)
			lstrcpynW(query->path, data->Data.DeviceObject.pszObjectId, 256);
		else
			CHECK(!lstrcmpiW(query->path, data->Data.DeviceObject.pszObjectId), "%ls", data->Data.DeviceObject.pszObjectId);
	}
	InterlockedIncrement(&query->count[data->Action]);
	SetEvent(query->event);
}

static BOOL wait_result(struct query *query, int action, LONG count)
{
	double end = seconds() + 20;

	while (query->count[action] < count && seconds() < end)
		WaitForSingleObject(query->event, 500);
	return query->count[action] == count;
}

static ULONG count_objects(const DEVPROP_FILTER_EXPRESSION *filters, ULONG count)
{
	const DEV_OBJECT *objects = NULL;
	ULONG ret = ~0u;
	HRESULT hr;

	hr = pDevGetObjects(ObjectTypeDeviceInterface, 0, 0, NULL, count, filters, &ret, &objects);
	CHECK(hr == S_OK, "%#lx", hr);
	pDevFreeObjects(ret, objects);
	return ret;
}

static void test_interface(void)
{
	DEVPROP_BOOLEAN yes = DEVPROP_TRUE;
	WCHAR own[] = L"a Text of the program";
	TEST_DEVPROPERTY prop = { { KEY_Own }, DEVPROP_TYPE_STRING, sizeof(own), own };
	DEVPROP_FILTER_EXPRESSION filters[4] = {
		{ OpEquals | OpIgnoreCase, { { KEY_InstanceId }, DEVPROP_TYPE_STRING } },
		{ OpEquals, { { KEY_Interface_Enabled }, DEVPROP_TYPE_BOOLEAN, sizeof(yes), &yes } },
		{ OpEquals, { { KEY_Interface_ClassGuid }, DEVPROP_TYPE_GUID, sizeof(GUID), (void *)&OWN_CLASS } },
	};
	static const struct {
		int op;
		const WCHAR *text;
		ULONG count;
	} tests[] = {
		{ OpEquals, L"a Text of the program", 1 }, { OpEquals, L"a text of the program", 0 },
		{ OpEquals | OpIgnoreCase, L"a text of the program", 1 }, { OpEquals | OpNot, L"a Text of the program", 0 },
		{ OpBeginsWith, L"a Text", 1 }, { OpBeginsWith, L"a text", 0 }, { OpBeginsWith | OpIgnoreCase, L"a text", 1 },
		{ OpEndsWith, L"program", 1 }, { OpEndsWith, L"Text", 0 }, { OpContains, L"of", 1 },
		{ OpContains, L"off", 0 }, { OpContains | OpIgnoreCase, L"OF", 1 }, { OpContains | OpNot, L"off", 1 },
		{ OpGreaterThan, L"a", 1 }, { OpLessThan, L"a", 0 }, { OpLessThan, L"b", 1 },
		{ OpGreaterEquals, L"a Text of the program", 1 }, { OpGreaterThan, L"a Text of the program", 0 },
		{ OpLessEquals, L"a Text of the program", 1 }, { OpLessThan, L"a Text of the program", 0 },
	};
	struct result result = { 0 };
	struct query query = { CreateEventA(NULL, FALSE, FALSE, NULL) };
	HSWDEVICE device;
	WCHAR *path = NULL, list[512];
	HDEVQUERY handle;
	HRESULT hr;
	LONG added;
	ULONG i;

	hr = create(L"Interface", NULL, 0, &result, &device);
	CHECK(hr == S_OK && result.hr == S_OK, "%#lx %#lx", hr, result.hr);
	if (FAILED(hr) || FAILED(result.hr))
		return;
	filters[0].Property.Buffer = CharUpperW(wcsdup(result.id));
	filters[0].Property.BufferSize = (wcslen(result.id) + 1) * sizeof(WCHAR);
	filters[3] = filters[2];
	filters[3].Operator = OpEquals;
	filters[3].Property = prop;

	hr = pDevCreateObjectQuery(ObjectTypeDeviceInterface, QueryFlagUpdateResults, 0, NULL, 3, filters, query_result,
				   &query, &handle);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(wait_result(&query, QueryResultStateChange, 1) && query.completed == 1, "not completed");
	CHECK(!query.count[QueryResultAdd], "there is something");

	hr = pSwDeviceInterfaceRegister(device, &OWN_CLASS, L"ref", 1, &prop, FALSE, &path);
	CHECK(hr == S_OK && path, "%#lx", hr);
	if (path) {
		CHECK(!wcsncmp(path, L"\\\\?\\", 4) && wcsstr(path, L"\\ref"), "%ls", path);
		CHECK(count_objects(filters, 3) == 0, "it isn't enabled");
		hr = pSwDeviceInterfaceSetState(device, path, TRUE);
		CHECK(hr == S_OK, "%#lx", hr);
		CHECK(wait_result(&query, QueryResultAdd, 1), "not added");
		CHECK(!lstrcmpiW(query.path, path), "%ls instead of %ls", query.path, path);
		CHECK(count_objects(filters, 3) == 1, "not there");
		CHECK(!CM_Get_Device_Interface_ListW((GUID *)&OWN_CLASS, result.id, list, 512, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) &&
		      !lstrcmpiW(list, path), "wrong list");
		for (i = 0; i < ARRAYSIZE(tests); i++) {
			ULONG count;

			filters[3].Operator = tests[i].op;
			filters[3].Property.Buffer = (void *)tests[i].text;
			filters[3].Property.BufferSize = (wcslen(tests[i].text) + 1) * sizeof(WCHAR);
			count = count_objects(filters, 4);
			CHECK(count == tests[i].count, "%#x %ls: %lu", tests[i].op, tests[i].text, count);
		}
		filters[3].Operator = OpExists;
		CHECK(count_objects(filters, 4) == 1, "doesn't exist");
		filters[3].Operator = OpExists | OpNot;
		CHECK(count_objects(filters, 4) == 0, "exists");

		hr = pSwDeviceInterfaceSetState(device, path, FALSE);
		CHECK(hr == S_OK, "%#lx", hr);
		CHECK(wait_result(&query, QueryResultRemove, 1), "not removed");
		hr = pSwDeviceInterfaceSetState(device, path, TRUE);
		CHECK(hr == S_OK, "%#lx", hr);
		CHECK(wait_result(&query, QueryResultAdd, 2), "not added");
		pSwMemFree(path);
	}
	pSwDeviceClose(device);
	CHECK(wait_result(&query, QueryResultRemove, 2), "not removed with the device");
	CHECK(count_objects(filters, 3) == 0, "still there");

	pDevCloseObjectQuery(handle);
	added = query.count[QueryResultAdd];
	hr = create(L"Interface", NULL, 0, &result, &device);
	CHECK(hr == S_OK && result.hr == S_OK, "%#lx %#lx", hr, result.hr);
	pSwDeviceInterfaceRegister(device, &OWN_CLASS, L"ref", 0, NULL, TRUE, NULL);
	Sleep(200);
	CHECK(query.count[QueryResultAdd] == added && !query.closed, "called after it is closed");

	/* one that is there already */
	memset(query.count, 0, sizeof(query.count));
	query.completed = 0;
	hr = pDevCreateObjectQuery(ObjectTypeDeviceInterface, QueryFlagUpdateResults | QueryFlagAsyncClose, 0, NULL, 3, filters,
				   query_result, &query, &handle);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(wait_result(&query, QueryResultStateChange, 1) && query.count[QueryResultAdd] == 1, "not found");
	pDevCloseObjectQuery(handle);
	CHECK(wait_result(&query, QueryResultStateChange, 2) && query.closed == 1, "not closed");
	pSwDeviceClose(device);
	CloseHandle(query.event);
}

static DWORD child_result(const char *arg)
{
	char cmd[MAX_PATH + 40];
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	DWORD code = ~0u;

	cmd[0] = '"';
	GetModuleFileNameA(NULL, cmd + 1, MAX_PATH);
	sprintf(cmd + strlen(cmd), "\" %s", arg);
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
		return code;
	WaitForSingleObject(pi.hProcess, 60000);
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return code;
}

static HANDLE make_boundary(const char *name, BOOL other_order)
{
	static const char *const sids[2] = { "S-1-1-0", "S-1-5-11" };	/* everyone, authenticated users */
	HANDLE ret = CreateBoundaryDescriptorA(name, 0);
	PSID sid;
	int i;

	CHECK(ret != NULL, "no boundary");
	for (i = 0; i < 2; i++) {
		ConvertStringSidToSidA(sids[i ^ other_order], &sid);
		CHECK(AddSIDToBoundaryDescriptor(&ret, sid), "failed to add %s", sids[i]);
		LocalFree(sid);
	}
	return ret;
}

static int namespace_child(void)
{
	HANDLE boundary = make_boundary("LSW test", TRUE), space, mutex;
	int ret = 0;

	/* the alias is only for this process */
	if (OpenMutexA(SYNCHRONIZE, FALSE, "mine\\mutex"))
		ret |= 1;
	if (!(space = OpenPrivateNamespaceW(boundary, L"theirs")))
		return ret | 2;
	if (!(mutex = OpenMutexA(SYNCHRONIZE, FALSE, "theirs\\mutex")))
		ret |= 4;
	CloseHandle(mutex);
	ClosePrivateNamespace(space, 0);
	return failures ? ret | 8 : ret;
}

static void test_namespace(void)
{
	HANDLE boundary = make_boundary("LSW test", FALSE), other = make_boundary("LSW other", FALSE), foreign, space, handle, mutex;
	PSID sid;

	SetLastError(0);
	handle = OpenPrivateNamespaceW(boundary, L"mine");
	CHECK(!handle && GetLastError() == ERROR_PATH_NOT_FOUND, "opened %p", handle);
	SetLastError(0);
	CHECK(!CreateMutexA(NULL, FALSE, "mine\\mutex") && GetLastError() == ERROR_PATH_NOT_FOUND, "created");

	space = CreatePrivateNamespaceA(NULL, boundary, "mine");
	CHECK(space != NULL, "no namespace");
	mutex = CreateMutexA(NULL, FALSE, "mine\\mutex");
	CHECK(mutex != NULL && GetLastError() != ERROR_ALREADY_EXISTS, "no mutex");
	handle = CreateMutexA(NULL, FALSE, "mine\\mutex");
	CHECK(handle != NULL && GetLastError() == ERROR_ALREADY_EXISTS, "not the same");
	CloseHandle(handle);
	handle = OpenMutexA(SYNCHRONIZE, FALSE, "mutex");
	CHECK(!handle, "it is in the usual place");
	handle = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, "mine\\section");
	CHECK(handle != NULL, "no section");
	CloseHandle(handle);

	SetLastError(0);
	handle = CreatePrivateNamespaceW(NULL, boundary, L"again");
	CHECK(!handle && GetLastError() == ERROR_ALREADY_EXISTS, "created again");
	handle = CreatePrivateNamespaceW(NULL, other, L"other");
	CHECK(handle != NULL, "no other namespace");
	CHECK(!OpenMutexA(SYNCHRONIZE, FALSE, "other\\mutex"), "the same namespace");
	CHECK(ClosePrivateNamespace(handle, PRIVATE_NAMESPACE_FLAG_DESTROY), "not closed");

	/* one must be inside of the boundary: this is a user that doesn't exist */
	foreign = make_boundary("LSW foreign", FALSE);
	ConvertStringSidToSidA("S-1-5-21-1-2-3-12345", &sid);
	CHECK(AddSIDToBoundaryDescriptor(&foreign, sid), "failed");
	SetLastError(0);
	handle = CreatePrivateNamespaceW(NULL, foreign, L"foreign");
	CHECK(!handle && GetLastError() == ERROR_ACCESS_DENIED, "created %p", handle);

	CHECK(!child_result("namespace"), "another process can't use it");

	CloseHandle(mutex);
	CHECK(ClosePrivateNamespace(space, 0), "not closed");
	CHECK(!CreateMutexA(NULL, FALSE, "mine\\mutex"), "the alias is still there");
	handle = OpenPrivateNamespaceW(boundary, L"mine");
	CHECK(!handle, "still there");
	DeleteBoundaryDescriptor(boundary);
	DeleteBoundaryDescriptor(other);
	DeleteBoundaryDescriptor(foreign);
	LocalFree(sid);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "namespace"))
		return namespace_child();
	RUN(test_namespace);
	if (!load_swdevice_funcs()) {
		printf("there are no software devices, which came with Windows 8\n");
		return finish("swdevice");
	}
	RUN(test_create);
	RUN(test_interface);
	return finish("swdevice");
}
