/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* The program in the packages of the test "msix": msixapp [-o <file>] <command>... */
#define COBJMACROS
#define _WIN32_WINNT 0x0a00
#include <windows.h>
#include <stdio.h>
#include <initguid.h>
#include <roapi.h>
#include <winstring.h>
#define WINDOWS_FOUNDATION_UNIVERSALAPICONTRACT_VERSION 0x130000
#define WIDL_using_Windows_Foundation
#define WIDL_using_Windows_Foundation_Collections
#include <windows.foundation.h>
#define WIDL_using_Windows_ApplicationModel
#define WIDL_using_Windows_ApplicationModel_Core
#define WIDL_using_Windows_Storage
#define WIDL_using_Windows_System
#include <windows.applicationmodel.h>
#include <windows.applicationmodel.core.h>
#include <windows.storage.h>
#include <shlobj.h>
#include <knownfolders.h>

#define HEAD_AND_DIRECT 0x30	/* PACKAGE_FILTER_HEAD | PACKAGE_FILTER_DIRECT */

static void *get_function(const char *name)
{
	return (void *)GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), name);
}

static const char *utf8(const WCHAR *str)
{
	static char buffer[4][1024];
	static int i;

	i = (i + 1) % 4;
	WideCharToMultiByte(CP_UTF8, 0, str, -1, buffer[i], sizeof(buffer[i]), NULL, NULL);
	return buffer[i];
}

/* the current package, one value in a line */
static void identity(void)
{
	static const char *const functions[] = {"GetCurrentPackageFullName", "GetCurrentPackageFamilyName",
		"GetCurrentApplicationUserModelId", "GetCurrentPackagePath"};
	LONG (WINAPI *info)(UINT32, UINT32 *, BYTE *, UINT32 *) = get_function("GetCurrentPackageInfo");
	static ULONGLONG buffer[1024];
	UINT32 size = sizeof(buffer), count = 0;
	/* PACKAGE_INFO */
	struct package_info {
		UINT32 reserved, flags;
		WCHAR *path, *full_name, *family_name;
		struct { UINT32 reserved, arch; UINT64 version; WCHAR *name, *publisher, *resource, *publisher_id; } id;
	} *infos = (void *)buffer;
	unsigned int i;
	LONG err;

	for (i = 0; i < ARRAYSIZE(functions); i++) {
		LONG (WINAPI *function)(UINT32 *, WCHAR *) = get_function(functions[i]);
		WCHAR str[1024];

		size = ARRAYSIZE(str);
		if ((err = function(&size, str))) printf("%s=%ld\n", functions[i], err);
		else printf("%s=%s\n", functions[i], utf8(str));
	}
	size = sizeof(buffer);
	if ((err = info(HEAD_AND_DIRECT, &size, (BYTE *)buffer, &count))) printf("GetCurrentPackageInfo=%ld\n", err);
	for (i = 0; !err && i < count; i++) printf("package%u=%s in %s\n", i, utf8(infos[i].full_name), utf8(infos[i].path));
}

/* start a program and wait for it, with a value for PROC_THREAD_ATTRIBUTE_DESKTOP_APP_POLICY if it isn't 0 */
static int start(WCHAR *command, DWORD policy)
{
	STARTUPINFOEXW startup = {{sizeof(startup)}};
	PROCESS_INFORMATION process;
	DWORD code = 99;
	SIZE_T size = 0;

	fflush(stdout);
	InitializeProcThreadAttributeList(NULL, 1, 0, &size);
	startup.lpAttributeList = malloc(size);
	InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size);
	if (policy && !UpdateProcThreadAttribute(startup.lpAttributeList, 0, 0x20012, &policy, sizeof(policy), NULL, NULL))
		printf("UpdateProcThreadAttribute failed, error %lu\n", GetLastError());
	if (!CreateProcessW(NULL, command, NULL, NULL, TRUE, policy ? EXTENDED_STARTUPINFO_PRESENT : 0, NULL, NULL,
			    &startup.StartupInfo, &process)) {
		printf("CreateProcess failed, error %lu\n", GetLastError());
		return 1;
	}
	WaitForSingleObject(process.hProcess, INFINITE);
	GetExitCodeProcess(process.hProcess, &code);
	return code;
}

/* call a function of a DLL that is only in a directory of a package */
static int call_dll(const WCHAR *name)
{
	HMODULE module = LoadLibraryW(name);
	int (*answer)(void);

	if (!module) {
		printf("LoadLibrary failed, error %lu\n", GetLastError());
		return 1;
	}
	answer = (void *)GetProcAddress(module, "msix_answer");
	printf("answer=%d\n", answer ? answer() : -1);
	return 0;
}

/* the directory for data with flags of SHGetKnownFolderPath */
static int show_folder(DWORD flags)
{
	WCHAR *path;
	HRESULT hr = SHGetKnownFolderPath(&FOLDERID_LocalAppData, flags, NULL, &path);

	printf("folder=%s\n", hr == S_OK ? utf8(path) : "failed");
	return hr;
}

/* write what the program was started with to a file that the test reads */
static int save(int argc, WCHAR **argv)
{
	WCHAR path[MAX_PATH], temp[MAX_PATH];
	int i;

	ExpandEnvironmentStringsW(L"%TEMP%\\lsw-msix.tmp", temp, ARRAYSIZE(temp));
	ExpandEnvironmentStringsW(L"%TEMP%\\lsw-msix.txt", path, ARRAYSIZE(path));
	if (!_wfreopen(temp, L"w", stdout)) return 96;
	for (i = 0; i < argc; i++) printf("argument=%s\n", utf8(argv[i]));
	identity();
	fclose(stdout);
	return !MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING);
}

static int show_file(const WCHAR *name)
{
	WCHAR path[MAX_PATH];
	char buffer[1024];
	HANDLE file;
	DWORD size;

	ExpandEnvironmentStringsW(name, path, ARRAYSIZE(path));
	file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (file == INVALID_HANDLE_VALUE) {
		printf("CreateFile failed, error %lu\n", GetLastError());
		return 1;
	}
	ReadFile(file, buffer, sizeof(buffer), &size, NULL);
	fwrite(buffer, 1, size, stdout);
	CloseHandle(file);
	return 0;
}

static int show_value(HKEY root, const WCHAR *key, const WCHAR *name)
{
	WCHAR value[256];
	DWORD size = sizeof(value);
	LONG err = RegGetValueW(root, key, name, RRF_RT_REG_SZ, NULL, value, &size);

	if (err) printf("RegGetValue failed, error %ld\n", err);
	else printf("%s\n", utf8(value));
	return err != 0;
}

static HSTRING hstring(const WCHAR *str)
{
	HSTRING ret;

	WindowsCreateString(str, wcslen(str), &ret);
	return ret;	/* the program ends soon */
}

static void *get_factory(const WCHAR *class, const GUID *iid)
{
	void *factory = NULL;
	HRESULT hr = RoGetActivationFactory(hstring(class), iid, &factory);

	if (hr) printf("%s: factory %#lx\n", utf8(class), hr);
	return factory;
}

static void show_string(const char *name, HRESULT hr, HSTRING str)
{
	if (hr) printf("%s=%#lx\n", name, hr);
	else printf("%s=%s\n", name, utf8(WindowsGetStringRawBuffer(str, NULL)));
}

static void show_item(const char *name, HRESULT hr, void *object)
{
	IStorageItem *item;
	HSTRING path = NULL;

	if (!hr && !(hr = IUnknown_QueryInterface((IUnknown *)object, &IID_IStorageItem, (void **)&item)))
		hr = IStorageItem_get_Path(item, &path);
	show_string(name, hr, path);
}

static void show_uri(IUriRuntimeClassFactory *uris, IStorageFileStatics *files, const WCHAR *str)
{
	IAsyncOperation_StorageFile *operation;
	IStorageFile *file = NULL;
	IUriRuntimeClass *uri;
	HRESULT hr = IUriRuntimeClassFactory_CreateUri(uris, hstring(str), &uri);

	if (!hr) hr = IStorageFileStatics_GetFileFromApplicationUriAsync(files, uri, &operation);
	if (!hr) hr = IAsyncOperation_StorageFile_GetResults(operation, &file);
	show_item(utf8(str), hr, file);
}

static IInspectable *make_string(IPropertyValueStatics *values, const WCHAR *str)
{
	IInspectable *ret = NULL;

	IPropertyValueStatics_CreateString(values, hstring(str), &ret);
	return ret;
}

static void show_setting(const char *name, HRESULT hr, IInspectable *value)
{
	IPropertyValue *property;
	PropertyType type;
	HSTRING str;
	INT32 number;

	if (hr) printf("%s=%#lx\n", name, hr);
	else if (!value) printf("%s=null\n", name);
	else if (IInspectable_QueryInterface(value, &IID_IPropertyValue, (void **)&property)) printf("%s=?\n", name);
	else if (IPropertyValue_get_Type(property, &type), type == PropertyType_String) {
		hr = IPropertyValue_GetString(property, &str);
		show_string(name, hr, str);
	} else if (!IPropertyValue_GetInt32(property, &number)) printf("%s=%d\n", name, number);
	else printf("%s has type %d\n", name, type);
}

static HRESULT WINAPI handler_QueryInterface(IMapChangedEventHandler_HSTRING_IInspectable *iface, REFIID iid, void **out)
{
	*out = iface;
	return S_OK;
}

static ULONG WINAPI handler_AddRef(IMapChangedEventHandler_HSTRING_IInspectable *iface)
{
	return 2;
}

static HRESULT WINAPI handler_Invoke(IMapChangedEventHandler_HSTRING_IInspectable *iface,
				     IObservableMap_HSTRING_IInspectable *sender, IMapChangedEventArgs_HSTRING *args)
{
	CollectionChange change;
	HSTRING key;

	IMapChangedEventArgs_HSTRING_get_CollectionChanged(args, &change);
	IMapChangedEventArgs_HSTRING_get_Key(args, &key);
	printf("change=%d %s\n", change, utf8(WindowsGetStringRawBuffer(key, NULL)));
	return S_OK;
}

static IMapChangedEventHandler_HSTRING_IInspectableVtbl handler_vtbl = {
	handler_QueryInterface, handler_AddRef, handler_AddRef, handler_Invoke
};
static IMapChangedEventHandler_HSTRING_IInspectable handler = {&handler_vtbl};

/* the data of the application through the Windows Runtime; with a word, it's written before it's read */
static int application_data(const WCHAR *word)
{
	IApplicationDataStatics *statics;
	IApplicationData *data;
	IApplicationData2 *data2;
	IApplicationDataContainer *settings, *child = NULL;
	IPropertyValueStatics *values;
	IUriRuntimeClassFactory *uris;
	IStorageFileStatics *files;
	IPackageStatics *packages;
	IPackageId *id;
	IPackage *package;
	IPropertySet *set;
	IMap_HSTRING_IInspectable *map, *composite;
	IMapView_HSTRING_ApplicationDataContainer *children;
	IObservableMap_HSTRING_IInspectable *observable;
	IStorageFolder *folder = NULL;
	IInspectable *value = NULL;
	EventRegistrationToken token;
	boolean replaced = 2;
	HSTRING str = NULL;
	UINT32 count = 99;
	HRESULT hr;

	RoInitialize(RO_INIT_MULTITHREADED);
	if (!(statics = get_factory(L"Windows.Storage.ApplicationData", &IID_IApplicationDataStatics))) return 1;
	if (!(values = get_factory(L"Windows.Foundation.PropertyValue", &IID_IPropertyValueStatics))) return 1;
	if (!(uris = get_factory(L"Windows.Foundation.Uri", &IID_IUriRuntimeClassFactory))) return 1;
	if (!(files = get_factory(L"Windows.Storage.StorageFile", &IID_IStorageFileStatics))) return 1;
	if (!(packages = get_factory(L"Windows.ApplicationModel.Package", &IID_IPackageStatics))) return 1;

	if (!(hr = IPackageStatics_get_Current(packages, &package)) && !(hr = IPackage_get_Id(package, &id)))
		hr = IPackageId_get_FullName(id, &str);
	show_string("Package", hr, str);
	if ((hr = IApplicationDataStatics_get_Current(statics, &data))) {
		printf("Current=%#lx\n", hr);
		return 1;
	}
	hr = IApplicationData_get_LocalFolder(data, &folder);
	show_item("LocalFolder", hr, folder);
	hr = IApplicationData_get_RoamingFolder(data, &folder);
	show_item("RoamingFolder", hr, folder);
	hr = IApplicationData_get_TemporaryFolder(data, &folder);
	show_item("TemporaryFolder", hr, folder);
	if (!(hr = IApplicationData_QueryInterface(data, &IID_IApplicationData2, (void **)&data2)))
		hr = IApplicationData2_get_LocalCacheFolder(data2, &folder);
	show_item("LocalCacheFolder", hr, folder);
	show_uri(uris, files, L"ms-appx:///msixapp.exe");
	show_uri(uris, files, L"ms-appx:///missing.txt");
	show_uri(uris, files, L"ms-appdata:///local/some%20file.txt");

	if ((hr = IApplicationData_get_LocalSettings(data, &settings)) || (hr = IApplicationDataContainer_get_Values(settings, &set)) ||
	    (hr = IPropertySet_QueryInterface(set, &IID_IMap_HSTRING_IInspectable, (void **)&map)) ||
	    (hr = IPropertySet_QueryInterface(set, &IID_IObservableMap_HSTRING_IInspectable, (void **)&observable))) {
		printf("LocalSettings=%#lx\n", hr);
		return 1;
	}
	if (word) {
		IObservableMap_HSTRING_IInspectable_add_MapChanged(observable, &handler, &token);
		IMap_HSTRING_IInspectable_Insert(map, hstring(L"text"), make_string(values, word), &replaced);
		printf("replaced=%d\n", replaced);
		IMap_HSTRING_IInspectable_Insert(map, hstring(L"text"), make_string(values, word), &replaced);
		printf("replaced again=%d\n", replaced);
		IObservableMap_HSTRING_IInspectable_remove_MapChanged(observable, token);
		IPropertyValueStatics_CreateInt32(values, -17, &value);
		IMap_HSTRING_IInspectable_Insert(map, hstring(L"number"), value, &replaced);
		hr = RoActivateInstance(hstring(L"Windows.Storage.ApplicationDataCompositeValue"), &value);
		if (!hr) hr = IInspectable_QueryInterface(value, &IID_IMap_HSTRING_IInspectable, (void **)&composite);
		if (!hr) {
			IMap_HSTRING_IInspectable_Insert(composite, hstring(L"a"), make_string(values, L"first"), &replaced);
			IMap_HSTRING_IInspectable_Insert(composite, hstring(L"b"), make_string(values, L"second"), &replaced);
			hr = IMap_HSTRING_IInspectable_Insert(map, hstring(L"composite"), value, &replaced);
		}
		printf("composite stored: %#lx\n", hr);
		hr = IMap_HSTRING_IInspectable_Insert(map, hstring(L"bad"), (IInspectable *)settings, &replaced);
		printf("bad=%#lx\n", hr);
		hr = IApplicationDataContainer_CreateContainer(settings, hstring(L"child"),
							       ApplicationDataCreateDisposition_Existing, &child);
		printf("existing=%#lx\n", hr);
		hr = IApplicationDataContainer_CreateContainer(settings, hstring(L"child"),
							       ApplicationDataCreateDisposition_Always, &child);
		if (!hr) IApplicationDataContainer_get_Values(child, &set);
		if (!hr) IPropertySet_QueryInterface(set, &IID_IMap_HSTRING_IInspectable, (void **)&composite);
		if (!hr) hr = IMap_HSTRING_IInspectable_Insert(composite, hstring(L"text"), make_string(values, L"in the child"), &replaced);
		printf("child=%#lx\n", hr);
	}
	value = NULL;
	hr = IMap_HSTRING_IInspectable_Lookup(map, hstring(L"text"), &value);
	show_setting("text", hr, value);
	hr = IMap_HSTRING_IInspectable_Lookup(map, hstring(L"number"), &value);
	show_setting("number", hr, value);
	hr = IMap_HSTRING_IInspectable_Lookup(map, hstring(L"missing"), &value);
	show_setting("missing", hr, value);
	IMap_HSTRING_IInspectable_get_Size(map, &count);
	printf("size=%u\n", count);
	hr = IMap_HSTRING_IInspectable_Lookup(map, hstring(L"composite"), &value);
	if (!hr && value && !IInspectable_QueryInterface(value, &IID_IMap_HSTRING_IInspectable, (void **)&composite)) {
		IInspectable_GetRuntimeClassName(value, &str);
		show_string("class", hr, str);
		hr = IMap_HSTRING_IInspectable_Lookup(composite, hstring(L"b"), &value);
		show_setting("composite b", hr, value);
	}
	hr = IApplicationDataContainer_get_Containers(settings, &children);
	if (!hr) hr = IMapView_HSTRING_ApplicationDataContainer_get_Size(children, &count);
	printf("children=%u\n", hr ? 99 : count);
	if (!hr && count && !(hr = IMapView_HSTRING_ApplicationDataContainer_Lookup(children, hstring(L"child"), &child))) {
		IApplicationDataContainer_get_Values(child, &set);
		IPropertySet_QueryInterface(set, &IID_IMap_HSTRING_IInspectable, (void **)&composite);
		hr = IMap_HSTRING_IInspectable_Lookup(composite, hstring(L"text"), &value);
		show_setting("child text", hr, value);
	}
	if (!word) {
		IMap_HSTRING_IInspectable_Remove(map, hstring(L"text"));
		IApplicationDataContainer_DeleteContainer(settings, hstring(L"child"));
		IMap_HSTRING_IInspectable_get_Size(map, &count);
		printf("left=%u\n", count);
		IMap_HSTRING_IInspectable_Clear(map);
		IMap_HSTRING_IInspectable_get_Size(map, &count);
		printf("cleared=%u\n", count);
		IApplicationDataContainer_get_Containers(settings, &children);
		IMapView_HSTRING_ApplicationDataContainer_get_Size(children, &count);
		printf("children left=%u\n", count);
	}
	return 0;
}

int main(void)
{
	WCHAR **argv, *rest;
	int argc, i = 1, ret = 0;

	argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	if (argc > 2 && !wcscmp(argv[1], L"-o")) {
		if (!_wfreopen(argv[2], L"w", stdout)) return 98;
		i = 3;
	}
	if (i >= argc) {
		printf("hello\n");
		return 0;
	}
	if (!wcscmp(argv[i], L"identity")) identity();
	else if (!wcscmp(argv[i], L"save")) return save(argc - i - 1, argv + i + 1);
	else if (!wcscmp(argv[i], L"dll")) ret = call_dll(argv[i + 1]);
	else if (!wcscmp(argv[i], L"folder")) ret = show_folder(wcstoul(argv[i + 1], NULL, 0));
	else if (!wcscmp(argv[i], L"file")) ret = show_file(argv[i + 1]);
	else if (!wcscmp(argv[i], L"value"))
		ret = show_value(!wcscmp(argv[i + 1], L"HKLM") ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER, argv[i + 2], argv[i + 3]);
	else if (!wcscmp(argv[i], L"start") && (rest = wcsstr(GetCommandLineW(), L" -- ")))	/* start <policy> -- <command> */
		ret = start(rest + 4, wcstoul(argv[i + 1], NULL, 0));
	else if (!wcscmp(argv[i], L"data")) ret = application_data(argv[i + 1]);
	else if (!wcscmp(argv[i], L"wait")) Sleep(_wtoi(argv[i + 1]));
	else ret = 97;
	fflush(stdout);
	return ret;
}
