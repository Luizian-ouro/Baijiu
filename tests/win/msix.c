/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Packages of applications (MSIX): reading, installing and starting them.  msix.py makes the packages that are used here. */
#define COBJMACROS
#define _WIN32_WINNT 0x0a00
#include <initguid.h>
#include "wintest.h"
#include <wincrypt.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <appmodel.h>
#include <appxpackaging.h>
#include <aclapi.h>
#include <roapi.h>
#include <winstring.h>
#define WINDOWS_FOUNDATION_UNIVERSALAPICONTRACT_VERSION 0x130000
#define WIDL_using_Windows_Foundation
#define WIDL_using_Windows_Foundation_Collections
#include <windows.foundation.h>
#define WIDL_using_Windows_ApplicationModel
#define WIDL_using_Windows_ApplicationModel_Core
#define WIDL_using_Windows_Management_Deployment
#define WIDL_using_Windows_Storage
#define WIDL_using_Windows_System
#include <windows.applicationmodel.h>
#include <windows.applicationmodel.core.h>
#include <windows.management.deployment.h>
#include <windows.storage.h>

/* mingw-w64's headers don't have all of these */
#ifndef PACKAGE_FULL_NAME_MAX_LENGTH
#define PACKAGE_FULL_NAME_MAX_LENGTH 127
#define PACKAGE_FAMILY_NAME_MAX_LENGTH 64
#endif
#ifndef E_BOUNDS
#define E_BOUNDS ((HRESULT)0x8000000b)
#endif
#ifndef APPX_E_MISSING_REQUIRED_FILE
#define APPX_E_MISSING_REQUIRED_FILE ((HRESULT)0x80080203)
#define APPX_E_INVALID_MANIFEST ((HRESULT)0x80080204)
#define APPX_E_INVALID_BLOCKMAP ((HRESULT)0x80080205)
#define APPX_E_CORRUPT_CONTENT ((HRESULT)0x80080206)
#define APPX_E_BLOCK_HASH_INVALID ((HRESULT)0x80080207)
#endif

#define NOT_FOUND HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)

static WCHAR packages[MAX_PATH];	/* the directory with the packages */
#ifdef _WIN64
#define ARCH L"x64"
#define ARCH_ID APPX_PACKAGE_ARCHITECTURE_X64
#else
#define ARCH L"x86"
#define ARCH_ID APPX_PACKAGE_ARCHITECTURE_X86
#endif

static const WCHAR publisher[] = L"CN=LSW Test, O=\"LSW, the project\", C=XX";

static IStream *open_file(const WCHAR *name)
{
	WCHAR path[MAX_PATH];
	IStream *stream = NULL;
	HRESULT hr;

	swprintf(path, MAX_PATH, L"%ls\\%ls", packages, name);
	hr = SHCreateStreamOnFileEx(path, STGM_READ | STGM_SHARE_DENY_WRITE, 0, FALSE, NULL, &stream);
	CHECK(hr == S_OK, "%ls: %#lx", path, hr);
	return stream;
}

/* compare a string that COM allocated, and free it */
static BOOL is_string(WCHAR *str, const WCHAR *expect)
{
	BOOL ret = str && expect ? !wcscmp(str, expect) : str == expect;

	if (!ret)
		printf("got \"%ls\", expected \"%ls\"\n", str ? str : L"(null)", expect ? expect : L"(null)");
	CoTaskMemFree(str);
	return ret;
}

#define CHECK_STRING(call, expect) do { \
	WCHAR *str_ = (WCHAR *)0xdeadbeef; \
	HRESULT hr_ = call; \
	CHECK(hr_ == S_OK, "%#lx", hr_); \
	if (hr_ == S_OK) \
		CHECK(is_string(str_, expect), "wrong string"); \
} while (0)

static HRESULT open_package(const WCHAR *name, IAppxPackageReader **reader)
{
	IAppxFactory *factory = NULL;
	IStream *stream = open_file(name);
	HRESULT hr;

	*reader = NULL;
	hr = CoCreateInstance(&CLSID_AppxFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IAppxFactory, (void **)&factory);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr == S_OK && stream)
		hr = IAppxFactory_CreatePackageReader(factory, stream, reader);
	if (factory)
		IAppxFactory_Release(factory);
	if (stream)
		IStream_Release(stream);
	return hr;
}

static void check_id(IAppxManifestPackageId *id, const WCHAR *name, UINT64 version, UINT32 arch, const WCHAR *resource,
		     const WCHAR *full, const WCHAR *family)
{
	APPX_PACKAGE_ARCHITECTURE a = 42;
	UINT64 v = 0;
	BOOL same;
	HRESULT hr;

	CHECK_STRING(IAppxManifestPackageId_GetName(id, &str_), name);
	CHECK_STRING(IAppxManifestPackageId_GetPublisher(id, &str_), publisher);
	CHECK_STRING(IAppxManifestPackageId_GetResourceId(id, &str_), resource);
	CHECK_STRING(IAppxManifestPackageId_GetPackageFullName(id, &str_), full);
	CHECK_STRING(IAppxManifestPackageId_GetPackageFamilyName(id, &str_), family);
	hr = IAppxManifestPackageId_GetVersion(id, &v);
	CHECK(hr == S_OK && v == version, "%#lx %#llx", hr, v);
	hr = IAppxManifestPackageId_GetArchitecture(id, &a);
	CHECK(hr == S_OK && a == arch, "%#lx %d", hr, a);
	hr = IAppxManifestPackageId_ComparePublisher(id, publisher, &same);
	CHECK(hr == S_OK && same, "%#lx", hr);
	hr = IAppxManifestPackageId_ComparePublisher(id, L"CN=Other", &same);
	CHECK(hr == S_OK && !same, "%#lx", hr);
}

static WCHAR *full_name(const WCHAR *name, UINT64 version, UINT32 arch, const WCHAR *resource, WCHAR *family)
{
	static WCHAR buffer[4][PACKAGE_FULL_NAME_MAX_LENGTH + 1];
	static int next;
	PACKAGE_ID id = { 0 };
	WCHAR *ret = buffer[next++ % 4];
	UINT32 len = PACKAGE_FULL_NAME_MAX_LENGTH + 1;
	LONG err;

	id.name = (WCHAR *)name;
	id.publisher = (WCHAR *)publisher;
	id.resourceId = (WCHAR *)(resource ? resource : L"");
	id.processorArchitecture = arch;
	id.version.Version = version;
	err = PackageFullNameFromId(&id, &len, ret);
	CHECK(!err, "%ld", err);
	len = PACKAGE_FAMILY_NAME_MAX_LENGTH + 1;
	if (family) {
		err = PackageFamilyNameFromId(&id, &len, family);
		CHECK(!err, "%ld", err);
	}
	return ret;
}

/* read all of a stream; returns a hash like the one of the block map, or fails */
static HRESULT read_stream(IStream *stream, char *start, ULONG start_size, UINT64 *total)
{
	static char buffer[50000];
	HRESULT hr;
	ULONG read;

	memset(start, 0, start_size);
	for (*total = 0;; *total += read) {
		read = 0;
		hr = IStream_Read(stream, buffer, sizeof(buffer), &read);
		if (FAILED(hr) || !read)
			return hr;
		if (!*total)
			memcpy(start, buffer, min(read, start_size - 1));
	}
}

static void test_manifest(IAppxManifestReader *manifest)
{
	IAppxManifestTargetDeviceFamiliesEnumerator *families;
	IAppxManifestPackageDependenciesEnumerator *deps;
	IAppxManifestCapabilitiesEnumerator *caps3;
	IAppxManifestResourcesEnumerator *resources;
	IAppxManifestApplicationsEnumerator *apps;
	IAppxManifestTargetDeviceFamily *device;
	IAppxManifestProperties *properties;
	IAppxManifestApplication *app;
	IAppxManifestReader3 *manifest3;
	IAppxManifestPackageId *id;
	APPX_CAPABILITIES caps;
	WCHAR family[100], aumid[200];
	STATSTG stat;
	IStream *stream;
	UINT64 value;
	WCHAR *str;
	HRESULT hr;
	BOOL has;

	hr = IAppxManifestReader_GetPackageId(manifest, &id);
	CHECK(hr == S_OK, "%#lx", hr);
	str = full_name(L"LSW.Test.App", 1ull << 48, ARCH_ID, NULL, family);
	check_id(id, L"LSW.Test.App", 1ull << 48, ARCH_ID, NULL, str, family);
	IAppxManifestPackageId_Release(id);

	hr = IAppxManifestReader_GetProperties(manifest, &properties);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK_STRING(IAppxManifestProperties_GetStringValue(properties, L"DisplayName", &str_), L"LSW Test App");
	CHECK_STRING(IAppxManifestProperties_GetStringValue(properties, L"PublisherDisplayName", &str_), L"LSW & friends");
	CHECK_STRING(IAppxManifestProperties_GetStringValue(properties, L"Logo", &str_), L"Assets\\logo.png");
	str = (WCHAR *)1;
	hr = IAppxManifestProperties_GetStringValue(properties, L"Nothing", &str);
	CHECK(hr == E_INVALIDARG && !str, "%#lx", hr);
	has = TRUE;
	hr = IAppxManifestProperties_GetBoolValue(properties, L"Framework", &has);
	CHECK(hr == E_INVALIDARG && !has, "%#lx", hr);
	IAppxManifestProperties_Release(properties);

	caps = 0xffff;
	hr = IAppxManifestReader_GetCapabilities(manifest, &caps);
	CHECK(hr == S_OK && !caps, "%#lx %#x", hr, caps);
	hr = IAppxManifestReader_GetPrerequisite(manifest, L"OSMinVersion", &value);
	CHECK(hr == S_OK && value == 0x000a000045630000, "%#lx %#llx", hr, value);
	hr = IAppxManifestReader_GetPrerequisite(manifest, L"Something", &value);
	CHECK(hr == E_INVALIDARG, "%#lx", hr);

	hr = IAppxManifestReader_GetPackageDependencies(manifest, &deps);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAppxManifestPackageDependenciesEnumerator_GetHasCurrent(deps, &has);
	CHECK(hr == S_OK && !has, "%#lx", hr);
	IAppxManifestPackageDependenciesEnumerator_Release(deps);

	hr = IAppxManifestReader_GetResources(manifest, &resources);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK_STRING(IAppxManifestResourcesEnumerator_GetCurrent(resources, &str_), L"en-us");
	hr = IAppxManifestResourcesEnumerator_MoveNext(resources, &has);
	CHECK(hr == S_OK && !has, "%#lx", hr);
	hr = IAppxManifestResourcesEnumerator_MoveNext(resources, &has);
	CHECK(hr == E_BOUNDS && !has, "%#lx", hr);
	hr = IAppxManifestResourcesEnumerator_GetCurrent(resources, &str);
	CHECK(hr == E_BOUNDS, "%#lx", hr);
	IAppxManifestResourcesEnumerator_Release(resources);

	hr = IAppxManifestReader_GetApplications(manifest, &apps);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAppxManifestApplicationsEnumerator_GetCurrent(apps, &app);
	CHECK(hr == S_OK, "%#lx", hr);
	swprintf(aumid, 200, L"%ls!App", family);
	CHECK_STRING(IAppxManifestApplication_GetAppUserModelId(app, &str_), aumid);
	CHECK_STRING(IAppxManifestApplication_GetStringValue(app, L"Id", &str_), L"App");
	CHECK_STRING(IAppxManifestApplication_GetStringValue(app, L"Executable", &str_), L"msixapp.exe");
	CHECK_STRING(IAppxManifestApplication_GetStringValue(app, L"EntryPoint", &str_), L"Windows.FullTrustApplication");
	CHECK_STRING(IAppxManifestApplication_GetStringValue(app, L"DisplayName", &str_), L"LSW test App");
	CHECK_STRING(IAppxManifestApplication_GetStringValue(app, L"Square150x150Logo", &str_), L"Assets\\logo.png");
	CHECK_STRING(IAppxManifestApplication_GetStringValue(app, L"ShortName", &str_), L"LSW");
	CHECK_STRING(IAppxManifestApplication_GetStringValue(app, L"StartPage", &str_), NULL);
	hr = IAppxManifestApplication_GetStringValue(app, L"Nothing", &str);
	CHECK(hr == E_INVALIDARG, "%#lx", hr);
	IAppxManifestApplication_Release(app);
	IAppxManifestApplicationsEnumerator_Release(apps);

	hr = IAppxManifestReader_GetStream(manifest, &stream);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IStream_Stat(stream, &stat, STATFLAG_NONAME);
	CHECK(hr == S_OK && stat.cbSize.QuadPart > 1000, "%#lx %lld", hr, stat.cbSize.QuadPart);
	IStream_Release(stream);

	hr = IAppxManifestReader_QueryInterface(manifest, &IID_IAppxManifestReader3, (void **)&manifest3);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAppxManifestReader3_GetCapabilitiesByCapabilityClass(manifest3, APPX_CAPABILITY_CLASS_RESTRICTED, &caps3);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK_STRING(IAppxManifestCapabilitiesEnumerator_GetCurrent(caps3, &str_), L"runFullTrust");
	IAppxManifestCapabilitiesEnumerator_Release(caps3);
	hr = IAppxManifestReader3_GetCapabilitiesByCapabilityClass(manifest3, APPX_CAPABILITY_CLASS_GENERAL, &caps3);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAppxManifestCapabilitiesEnumerator_GetHasCurrent(caps3, &has);
	CHECK(hr == S_OK && !has, "%#lx", hr);
	IAppxManifestCapabilitiesEnumerator_Release(caps3);
	hr = IAppxManifestReader3_GetTargetDeviceFamilies(manifest3, &families);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAppxManifestTargetDeviceFamiliesEnumerator_GetCurrent(families, &device);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK_STRING(IAppxManifestTargetDeviceFamily_GetName(device, &str_), L"Windows.Desktop");
	hr = IAppxManifestTargetDeviceFamily_GetMaxVersionTested(device, &value);
	CHECK(hr == S_OK && value == 0x000a0000585d0000, "%#lx %#llx", hr, value);
	IAppxManifestTargetDeviceFamily_Release(device);
	IAppxManifestTargetDeviceFamiliesEnumerator_Release(families);
	IAppxManifestReader3_Release(manifest3);
}

static void test_block_map(IAppxPackageReader *reader)
{
	IAppxBlockMapBlocksEnumerator *blocks;
	IAppxBlockMapReader *map;
	IAppxBlockMapBlock *block;
	IAppxBlockMapFile *file;
	IStream *stream, *other;
	BYTE *hash;
	IAppxFile *payload;
	UINT32 size;
	UINT64 size64;
	HRESULT hr;
	IUri *uri;
	BOOL has;
	BSTR str;
	int count;

	hr = IAppxPackageReader_GetBlockMap(reader, &map);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAppxBlockMapReader_GetHashMethod(map, &uri);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IUri_GetAbsoluteUri(uri, &str);
	CHECK(hr == S_OK && !wcscmp(str, L"http://www.w3.org/2001/04/xmlenc#sha256"), "%#lx %ls", hr, str);
	SysFreeString(str);
	IUri_Release(uri);

	hr = IAppxBlockMapReader_GetFile(map, L"nothing.txt", &file);
	CHECK(hr == NOT_FOUND, "%#lx", hr);
	hr = IAppxBlockMapReader_GetFile(map, L"Data\\large.txt", &file);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAppxBlockMapFile_GetUncompressedSize(file, &size64);
	CHECK(hr == S_OK && size64 == 140000, "%#lx %llu", hr, size64);
	hr = IAppxBlockMapFile_GetLocalFileHeaderSize(file, &size);
	CHECK(hr == S_OK && size == 30 + 14, "%#lx %u", hr, size);
	hr = IAppxBlockMapFile_GetBlocks(file, &blocks);
	CHECK(hr == S_OK, "%#lx", hr);
	for (count = 0, hr = IAppxBlockMapBlocksEnumerator_GetHasCurrent(blocks, &has); hr == S_OK && has;
	     hr = IAppxBlockMapBlocksEnumerator_MoveNext(blocks, &has)) {
		hr = IAppxBlockMapBlocksEnumerator_GetCurrent(blocks, &block);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = IAppxBlockMapBlock_GetHash(block, &size, &hash);
		CHECK(hr == S_OK && size == 32, "%#lx %u", hr, size);
		CoTaskMemFree(hash);
		hr = IAppxBlockMapBlock_GetCompressedSize(block, &size);
		CHECK(hr == S_OK && size > 100 && size < 0x10000, "%#lx %u", hr, size);
		IAppxBlockMapBlock_Release(block);
		count++;
	}
	CHECK(count == 3, "%d", count);
	IAppxBlockMapBlocksEnumerator_Release(blocks);

	/* whole files can be compared with it */
	hr = IAppxPackageReader_GetPayloadFile(reader, L"Data\\large.txt", &payload);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAppxFile_GetStream(payload, &stream);
	CHECK(hr == S_OK, "%#lx", hr);
	IAppxFile_Release(payload);
	hr = IAppxPackageReader_GetPayloadFile(reader, L"readme.txt", &payload);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAppxFile_GetStream(payload, &other);
	CHECK(hr == S_OK, "%#lx", hr);
	IAppxFile_Release(payload);
	hr = IAppxBlockMapFile_ValidateFileHash(file, stream, &has);
	CHECK(hr == S_OK && has, "%#lx %d", hr, has);
	hr = IAppxBlockMapFile_ValidateFileHash(file, other, &has);
	CHECK((hr == S_OK || hr == S_FALSE) && !has, "%#lx %d", hr, has);
	IStream_Release(stream);
	IStream_Release(other);
	IAppxBlockMapFile_Release(file);
	IAppxBlockMapReader_Release(map);
}

static void test_reader(void)
{
	static const struct { const WCHAR *name; const char *start; UINT64 size; const WCHAR *type; } files[] = {
		{ L"readme.txt", "This is the file of", 32, L"text/plain" },
		{ L"Data\\large.txt", "000000\n000001\n", 140000, L"text/plain" },
		{ L"Data\\noise.dat", "", 160000, L"application/octet-stream" },
		{ L"Data\\empty.txt", "", 0, L"text/plain" },
		{ L"Data\\with space \x00e9.txt", "This is", 32, L"text/plain" },
		{ L"Assets\\logo.png", "\x89PNG", 537, L"image/png" },
	};
	IAppxManifestReader *manifest;
	IAppxFilesEnumerator *list;
	IAppxPackageReader *reader;
	APPX_COMPRESSION_OPTION option;
	LARGE_INTEGER pos;
	ULARGE_INTEGER new_pos;
	IStream *stream;
	IAppxFile *file;
	char start[20], text[8];
	UINT64 size;
	HRESULT hr;
	ULONG read;
	BOOL has;
	int i;

	hr = open_package(L"app-" ARCH L".msix", &reader);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr != S_OK)
		return;
	for (i = 0; i < ARRAYSIZE(files); i++) {
		hr = IAppxPackageReader_GetPayloadFile(reader, files[i].name, &file);
		CHECK(hr == S_OK, "%ls %#lx", files[i].name, hr);
		if (hr != S_OK)
			continue;
		CHECK_STRING(IAppxFile_GetName(file, &str_), files[i].name);
		CHECK_STRING(IAppxFile_GetContentType(file, &str_), files[i].type);
		hr = IAppxFile_GetSize(file, &size);
		CHECK(hr == S_OK && size == files[i].size, "%#lx %llu", hr, size);
		hr = IAppxFile_GetCompressionOption(file, &option);
		CHECK(hr == S_OK && (option == APPX_COMPRESSION_OPTION_NONE) == !!wcsstr(files[i].name, L".png"),
		      "%ls %#lx %d", files[i].name, hr, option);
		hr = IAppxFile_GetStream(file, &stream);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = read_stream(stream, start, sizeof(start), &size);
		CHECK(SUCCEEDED(hr) && size == files[i].size, "%ls %#lx %llu", files[i].name, hr, size);
		CHECK(!strncmp(start, files[i].start, strlen(files[i].start)), "%s", start);
		if (i == 1) {
			/* back, forth, and over the border of two blocks */
			pos.QuadPart = 7 * 9362 - 1;
			hr = IStream_Seek(stream, pos, STREAM_SEEK_SET, &new_pos);
			CHECK(hr == S_OK && new_pos.QuadPart == pos.QuadPart, "%#lx", hr);
			hr = IStream_Read(stream, text, 8, &read);
			CHECK(hr == S_OK && read == 8 && !memcmp(text, "\n009362\n", 8), "%#lx %lu %.8s", hr, read, text);
			pos.QuadPart = -8;
			hr = IStream_Seek(stream, pos, STREAM_SEEK_END, NULL);
			CHECK(hr == S_OK, "%#lx", hr);
			hr = IStream_Read(stream, text, 8, &read);
			CHECK(hr == S_OK && !memcmp(text, "\n019999\n", 8), "%#lx %.8s", hr, text);
		}
		IStream_Release(stream);
		IAppxFile_Release(file);
	}
	hr = IAppxPackageReader_GetPayloadFile(reader, L"nothing.txt", &file);
	CHECK(hr == NOT_FOUND, "%#lx", hr);
	hr = IAppxPackageReader_GetPayloadFile(reader, L"AppxManifest.xml", &file);
	CHECK(hr == NOT_FOUND, "%#lx", hr);

	for (i = 0; i < 4; i++) {
		hr = IAppxPackageReader_GetFootprintFile(reader, i, &file);
		CHECK(hr == (i == APPX_FOOTPRINT_FILE_TYPE_CODEINTEGRITY ? NOT_FOUND : S_OK), "%d %#lx", i, hr);
		if (hr == S_OK)
			IAppxFile_Release(file);
	}
	hr = IAppxPackageReader_GetFootprintFile(reader, 42, &file);
	CHECK(hr == E_INVALIDARG, "%#lx", hr);

	hr = IAppxPackageReader_GetPayloadFiles(reader, &list);
	CHECK(hr == S_OK, "%#lx", hr);
	for (i = 0, hr = IAppxFilesEnumerator_GetHasCurrent(list, &has); hr == S_OK && has; i++)
		hr = IAppxFilesEnumerator_MoveNext(list, &has);
	CHECK(i == 8, "%d files", i);
	IAppxFilesEnumerator_Release(list);

	hr = IAppxPackageReader_GetManifest(reader, &manifest);
	CHECK(hr == S_OK, "%#lx", hr);
	test_manifest(manifest);
	test_block_map(reader);
	IAppxPackageReader_Release(reader);

	/* it lives as long as anything else needs it */
	hr = IAppxManifestReader_GetStream(manifest, &stream);
	CHECK(hr == S_OK, "%#lx", hr);
	IAppxManifestReader_Release(manifest);
	hr = IStream_Read(stream, text, 5, &read);
	CHECK(hr == S_OK && !memcmp(text, "<?xml", 5), "%#lx", hr);
	IStream_Release(stream);
}

static void test_bad_packages(void)
{
	static const struct { const WCHAR *name; HRESULT hr, hr2; } bad[] = {
		/* the reader does not look at the signature */
		{ L"unsigned.msix", S_OK },
		{ L"unknown.msix", S_OK },
		{ L"tampered-contents.msix", S_OK },
		{ L"tampered-blockmap.msix", S_OK },
		{ L"traversal.msix", APPX_E_CORRUPT_CONTENT, APPX_E_INVALID_BLOCKMAP },
		{ L"traversal2.msix", APPX_E_CORRUPT_CONTENT, APPX_E_INVALID_BLOCKMAP },
		{ L"absolute.msix", APPX_E_CORRUPT_CONTENT, APPX_E_INVALID_BLOCKMAP },
		{ L"unmapped.msix", APPX_E_INVALID_BLOCKMAP, APPX_E_INVALID_BLOCKMAP },
		{ L"manifest.msix", APPX_E_INVALID_MANIFEST, APPX_E_INVALID_MANIFEST },
	};
	IAppxPackageReader *reader;
	IAppxBlockMapReader *map;
	IAppxFactory *factory;
	IAppxFile *file;
	IStream *stream, *empty;
	WCHAR path[MAX_PATH];
	char start[20];
	UINT64 size;
	ULONG written;
	HRESULT hr;
	HANDLE handle;
	DWORD read;
	void *data;
	int i;

	for (i = 0; i < ARRAYSIZE(bad); i++) {
		hr = open_package(bad[i].name, &reader);
		CHECK(hr == bad[i].hr || (FAILED(hr) && hr == bad[i].hr2), "%ls %#lx", bad[i].name, hr);
		if (hr != S_OK)
			continue;
		hr = IAppxPackageReader_GetPayloadFile(reader, L"readme.txt", &file);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = IAppxFile_GetStream(file, &stream);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = read_stream(stream, start, sizeof(start), &size);
		if (wcsstr(bad[i].name, L"contents"))
			CHECK(FAILED(hr), "%#lx", hr);
		else
			CHECK(SUCCEEDED(hr) && size == 32, "%#lx %llu", hr, size);
		IStream_Release(stream);
		IAppxFile_Release(file);
		IAppxPackageReader_Release(reader);
	}

	/* a block map with its signature */
	hr = CoCreateInstance(&CLSID_AppxFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IAppxFactory, (void **)&factory);
	CHECK(hr == S_OK, "%#lx", hr);
	GetTempPathW(MAX_PATH, path);
	wcscat(path, L"msixtest.p7x");
	for (i = 0; i < 3; i++) {
		static const WCHAR *names[] = { L"unknown.msix", L"tampered-blockmap.msix", L"tampered-signature.msix" };

		hr = open_package(names[i], &reader);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = IAppxPackageReader_GetFootprintFile(reader, APPX_FOOTPRINT_FILE_TYPE_SIGNATURE, &file);
		CHECK(hr == S_OK, "%#lx", hr);
		IAppxFile_GetSize(file, &size);
		IAppxFile_GetStream(file, &stream);
		data = malloc(size);
		hr = IStream_Read(stream, data, size, &read);
		CHECK(hr == S_OK && read == size, "%#lx", hr);
		IStream_Release(stream);
		IAppxFile_Release(file);
		handle = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, 0);
		WriteFile(handle, data, size, &written, NULL);
		CloseHandle(handle);
		free(data);
		hr = IAppxPackageReader_GetFootprintFile(reader, APPX_FOOTPRINT_FILE_TYPE_BLOCKMAP, &file);
		CHECK(hr == S_OK, "%#lx", hr);
		IAppxFile_GetStream(file, &stream);
		hr = IAppxFactory_CreateValidatedBlockMapReader(factory, stream, path, &map);
		if (!i)
			CHECK(hr == S_OK, "%#lx", hr);
		else
			CHECK(FAILED(hr), "%ls %#lx", names[i], hr);
		if (hr == S_OK)
			IAppxBlockMapReader_Release(map);
		IStream_Release(stream);
		IAppxFile_Release(file);
		IAppxPackageReader_Release(reader);
	}
	DeleteFileW(path);

	/* not an archive at all */
	CreateStreamOnHGlobal(NULL, TRUE, &empty);
	hr = IAppxFactory_CreatePackageReader(factory, empty, &reader);
	CHECK(FAILED(hr), "%#lx", hr);
	IStream_Write(empty, "PK\5\6 and then something else, that is long enough for a directory", 60, NULL);
	hr = IAppxFactory_CreatePackageReader(factory, empty, &reader);
	CHECK(FAILED(hr), "%#lx", hr);
	IStream_Release(empty);
	IAppxFactory_Release(factory);
}

static void test_bundle_reader(void)
{
	IAppxBundleManifestPackageInfoEnumerator *infos;
	IAppxManifestQualifiedResourcesEnumerator *resources;
	IAppxBundleManifestPackageInfo *info;
	IAppxManifestQualifiedResource *resource;
	IAppxBundleManifestReader *manifest;
	APPX_BUNDLE_PAYLOAD_PACKAGE_TYPE type;
	IAppxBundleReader *reader = NULL;
	IAppxPackageReader *package;
	IAppxFilesEnumerator *files;
	IAppxManifestPackageId *id;
	IAppxBundleFactory *factory;
	IAppxFactory *appx_factory;
	WCHAR family[100], *str;
	IStream *stream, *inner;
	IAppxFile *file;
	UINT64 size, size2, offset;
	HRESULT hr;
	BOOL has;
	int i;

	hr = CoCreateInstance(&CLSID_AppxBundleFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IAppxBundleFactory, (void **)&factory);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = CoCreateInstance(&CLSID_AppxFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IAppxFactory, (void **)&appx_factory);
	CHECK(hr == S_OK, "%#lx", hr);
	stream = open_file(L"app-" ARCH L".msix");
	hr = IAppxBundleFactory_CreateBundleReader(factory, stream, &reader);
	CHECK(hr == APPX_E_MISSING_REQUIRED_FILE || hr == APPX_E_INVALID_MANIFEST, "%#lx", hr);
	IStream_Release(stream);
	stream = open_file(L"app.msixbundle");
	hr = IAppxFactory_CreatePackageReader(appx_factory, stream, &package);
	CHECK(FAILED(hr), "%#lx", hr);
	hr = IAppxBundleFactory_CreateBundleReader(factory, stream, &reader);
	CHECK(hr == S_OK, "%#lx", hr);
	IStream_Release(stream);
	if (hr != S_OK)
		return;
	hr = IAppxBundleReader_GetFootprintFile(reader, APPX_BUNDLE_FOOTPRINT_FILE_TYPE_MANIFEST, &file);
	CHECK(hr == S_OK, "%#lx", hr);
	IAppxFile_Release(file);
	hr = IAppxBundleReader_GetManifest(reader, &manifest);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAppxBundleManifestReader_GetPackageId(manifest, &id);
	CHECK(hr == S_OK, "%#lx", hr);
	str = full_name(L"LSW.Test.Bundle", 0x07e8000100000000, APPX_PACKAGE_ARCHITECTURE_NEUTRAL, L"~", family);
	check_id(id, L"LSW.Test.Bundle", 0x07e8000100000000, APPX_PACKAGE_ARCHITECTURE_NEUTRAL, L"~", str, family);
	IAppxManifestPackageId_Release(id);

	hr = IAppxBundleManifestReader_GetPackageInfoItems(manifest, &infos);
	CHECK(hr == S_OK, "%#lx", hr);
	for (i = 0, hr = IAppxBundleManifestPackageInfoEnumerator_GetHasCurrent(infos, &has); hr == S_OK && has;
	     i++, hr = IAppxBundleManifestPackageInfoEnumerator_MoveNext(infos, &has)) {
		static const WCHAR *names[] = { L"app_x64.msix", L"app_x86.msix", L"app_lang-de.msix", L"app_lang-fr.msix" };
		static const UINT32 archs[] = { APPX_PACKAGE_ARCHITECTURE_X64, APPX_PACKAGE_ARCHITECTURE_X86,
			APPX_PACKAGE_ARCHITECTURE_NEUTRAL, APPX_PACKAGE_ARCHITECTURE_NEUTRAL };
		static const WCHAR *ids[] = { NULL, NULL, L"split.language-de", L"split.language-fr" };
		static const WCHAR *langs[] = { L"en-us", L"en-us", L"de", L"fr" };

		if (i >= 4)
			break;
		hr = IAppxBundleManifestPackageInfoEnumerator_GetCurrent(infos, &info);
		CHECK(hr == S_OK, "%#lx", hr);
		CHECK_STRING(IAppxBundleManifestPackageInfo_GetFileName(info, &str_), names[i]);
		hr = IAppxBundleManifestPackageInfo_GetPackageType(info, &type);
		CHECK(hr == S_OK && type == (i < 2 ? APPX_BUNDLE_PAYLOAD_PACKAGE_TYPE_APPLICATION :
			APPX_BUNDLE_PAYLOAD_PACKAGE_TYPE_RESOURCE), "%#lx %d", hr, type);
		hr = IAppxBundleManifestPackageInfo_GetPackageId(info, &id);
		CHECK(hr == S_OK, "%#lx", hr);
		str = full_name(L"LSW.Test.Bundle", 0x0003000100000000, archs[i], ids[i], family);
		check_id(id, L"LSW.Test.Bundle", 0x0003000100000000, archs[i], ids[i], str, family);
		IAppxManifestPackageId_Release(id);
		hr = IAppxBundleManifestPackageInfo_GetResources(info, &resources);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = IAppxManifestQualifiedResourcesEnumerator_GetCurrent(resources, &resource);
		CHECK(hr == S_OK, "%#lx", hr);
		CHECK_STRING(IAppxManifestQualifiedResource_GetLanguage(resource, &str_), langs[i]);
		IAppxManifestQualifiedResource_Release(resource);
		IAppxManifestQualifiedResourcesEnumerator_Release(resources);
		IAppxBundleManifestPackageInfo_GetOffset(info, &offset);
		IAppxBundleManifestPackageInfo_GetSize(info, &size);

		hr = IAppxBundleReader_GetPayloadPackage(reader, names[i], &file);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = IAppxFile_GetSize(file, &size2);
		CHECK(hr == S_OK && size == size2 && (i ? offset > 1000 : offset == 30 + 12), "%#lx %llu %llu", hr, size2, offset);
		hr = IAppxFile_GetStream(file, &inner);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = IAppxFactory_CreatePackageReader(appx_factory, inner, &package);
		CHECK(hr == S_OK, "%#lx", hr);
		if (hr == S_OK)
			IAppxPackageReader_Release(package);
		IStream_Release(inner);
		IAppxFile_Release(file);
		IAppxBundleManifestPackageInfo_Release(info);
	}
	CHECK(i == 4, "%d packages", i);
	IAppxBundleManifestPackageInfoEnumerator_Release(infos);
	hr = IAppxBundleReader_GetPayloadPackages(reader, &files);
	CHECK(hr == S_OK, "%#lx", hr);
	for (i = 0, hr = IAppxFilesEnumerator_GetHasCurrent(files, &has); hr == S_OK && has; i++)
		hr = IAppxFilesEnumerator_MoveNext(files, &has);
	CHECK(i == 4, "%d packages", i);
	IAppxFilesEnumerator_Release(files);
	IAppxBundleManifestReader_Release(manifest);
	IAppxBundleReader_Release(reader);
	IAppxFactory_Release(appx_factory);
	IAppxBundleFactory_Release(factory);
}

/*
 * installing and removing
 */

typedef IAsyncOperationWithProgress_DeploymentResult_DeploymentProgress deployment;
#define deployment_GetResults IAsyncOperationWithProgress_DeploymentResult_DeploymentProgress_GetResults
#define deployment_Release IAsyncOperationWithProgress_DeploymentResult_DeploymentProgress_Release

static IPackageManager *manager;
static WCHAR error_text[2048];		/* of the last deployment */

static HSTRING hstring(const WCHAR *str)
{
	HSTRING ret = NULL;

	WindowsCreateString(str, wcslen(str), &ret);
	return ret;
}

/* compare a string of the Windows Runtime, and free it */
static BOOL is_hstring(HSTRING str, const WCHAR *expect)
{
	BOOL ret = !wcscmp(WindowsGetStringRawBuffer(str, NULL), expect);

	if (!ret)
		printf("got \"%ls\", expected \"%ls\"\n", WindowsGetStringRawBuffer(str, NULL), expect);
	WindowsDeleteString(str);
	return ret;
}

#define CHECK_HSTRING(call, expect) do { \
	HSTRING str_ = NULL; \
	HRESULT hr_ = call; \
	CHECK(hr_ == S_OK, "%#lx", hr_); \
	if (hr_ == S_OK) \
		CHECK(is_hstring(str_, expect), "wrong string"); \
} while (0)

#define CHECK_BOOLEAN(call, expect) do { \
	boolean bool_ = 0x55; \
	HRESULT hr_ = call; \
	CHECK(hr_ == S_OK && bool_ == (expect), "%#lx, %d", hr_, bool_); \
} while (0)

static void *get_factory(const WCHAR *name, REFIID iid)
{
	HSTRING str = hstring(name);
	void *factory = NULL;
	HRESULT hr;

	hr = RoGetActivationFactory(str, iid, &factory);
	CHECK(hr == S_OK, "%ls: %#lx", name, hr);
	WindowsDeleteString(str);
	return factory;
}

static void *create_object(const WCHAR *name, REFIID iid)
{
	HSTRING str = hstring(name);
	IInspectable *object = NULL;
	void *ret = NULL;
	HRESULT hr;

	hr = RoActivateInstance(str, &object);
	CHECK(hr == S_OK, "%ls: %#lx", name, hr);
	WindowsDeleteString(str);
	if (hr != S_OK)
		return NULL;
	hr = IInspectable_QueryInterface(object, iid, &ret);
	CHECK(hr == S_OK, "%ls: %#lx", name, hr);
	IInspectable_Release(object);
	return ret;
}

static void *query(void *object, REFIID iid)
{
	void *ret = NULL;
	HRESULT hr = IUnknown_QueryInterface((IUnknown *)object, iid, &ret);

	CHECK(hr == S_OK, "%#lx", hr);
	return ret;
}

/* the URI of a file in the directory of the packages, or of another path */
static IUriRuntimeClass *get_uri(const WCHAR *name)
{
	IUriRuntimeClassFactory *factory = get_factory(RuntimeClass_Windows_Foundation_Uri, &IID_IUriRuntimeClassFactory);
	WCHAR path[MAX_PATH];
	IUriRuntimeClass *uri = NULL;
	HSTRING str;
	HRESULT hr;

	if (wcschr(name, ':'))
		wcscpy(path, name);
	else
		swprintf(path, MAX_PATH, L"%ls\\%ls", packages, name);
	str = hstring(path);
	hr = IUriRuntimeClassFactory_CreateUri(factory, str, &uri);
	CHECK(hr == S_OK, "%ls: %#lx", path, hr);
	WindowsDeleteString(str);
	IUriRuntimeClassFactory_Release(factory);
	return uri;
}

/* wait for the end of a deployment, and get its result */
static HRESULT finish_deployment(HRESULT hr, deployment *operation)
{
	IDeploymentResult *result = NULL;
	AsyncStatus status = Started;
	IAsyncInfo *info;
	HSTRING text;
	HRESULT code = 0xdeadbeef, extended = 0xdeadbeef;
	int i;

	error_text[0] = 0;
	CHECK(hr == S_OK && operation, "%#lx", hr);
	if (hr != S_OK || !operation)
		return hr;
	info = query(operation, &IID_IAsyncInfo);
	for (i = 0; i < 30000 && status == Started; i++) {
		hr = IAsyncInfo_get_Status(info, &status);
		CHECK(hr == S_OK, "%#lx", hr);
		if (status == Started)
			Sleep(10);
	}
	CHECK(status == Completed || status == Error, "status %d", status);
	hr = IAsyncInfo_get_ErrorCode(info, &code);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(status == Completed ? code == S_OK : FAILED(code), "status %d, %#lx", status, code);
	hr = deployment_GetResults(operation, &result);
	CHECK((status == Error || hr == S_OK) && result, "%#lx, %p", hr, result);
	if (result) {
		hr = IDeploymentResult_get_ExtendedErrorCode(result, &extended);
		CHECK(hr == S_OK && extended == code, "%#lx, %#lx, %#lx", hr, extended, code);
		hr = IDeploymentResult_get_ErrorText(result, &text);
		CHECK(hr == S_OK, "%#lx", hr);
		wcsncpy(error_text, WindowsGetStringRawBuffer(text, NULL), ARRAYSIZE(error_text) - 1);
		CHECK(!error_text[0] == (code == S_OK), "%#lx: \"%ls\"", code, error_text);
		WindowsDeleteString(text);
		IDeploymentResult_Release(result);
	}
	IAsyncInfo_Release(info);
	deployment_Release(operation);
	return code;
}

static HRESULT install(const WCHAR *name)
{
	IUriRuntimeClass *uri = get_uri(name);
	deployment *operation = NULL;
	HRESULT hr;

	hr = IPackageManager_AddPackageAsync(manager, uri, NULL, DeploymentOptions_None, &operation);
	IUriRuntimeClass_Release(uri);
	return finish_deployment(hr, operation);
}

static HRESULT uninstall(const WCHAR *name)
{
	deployment *operation = NULL;
	HSTRING str = hstring(name);
	HRESULT hr;

	hr = IPackageManager_RemovePackageAsync(manager, str, &operation);
	WindowsDeleteString(str);
	return finish_deployment(hr, operation);
}

/* the full name of a package with our publisher */
static const WCHAR *our_name(const WCHAR *name, const WCHAR *version, const WCHAR *arch)
{
	static WCHAR buffer[4][PACKAGE_FULL_NAME_MAX_LENGTH + 1];
	static unsigned int next;
	WCHAR *ret = buffer[next++ % 4];

	swprintf(ret, PACKAGE_FULL_NAME_MAX_LENGTH + 1, L"LSW.Test.%ls_%ls_%ls__k716nbfp7zp4w", name, version, arch);
	return ret;
}

static IPackage *find_package(const WCHAR *full_name)
{
	IPackage *package = (IPackage *)0xdeadbeef;
	HSTRING user = NULL, str = hstring(full_name);
	HRESULT hr;

	hr = IPackageManager_FindPackageByUserSecurityIdPackageFullName(manager, user, str, &package);
	CHECK(hr == S_OK, "%#lx", hr);
	WindowsDeleteString(str);
	return hr == S_OK ? package : NULL;
}

static BOOL is_installed(const WCHAR *full_name)
{
	IPackage *package = find_package(full_name);

	if (package)
		IPackage_Release(package);
	return !!package;
}

static UINT32 count_packages(IIterable_Package *packages)
{
	IIterator_Package *iterator = NULL;
	IPackage *package;
	UINT32 count = 0;
	boolean more;
	HRESULT hr;

	hr = IIterable_Package_First(packages, &iterator);
	CHECK(hr == S_OK, "%#lx", hr);
	for (hr = IIterator_Package_get_HasCurrent(iterator, &more); hr == S_OK && more;
	     hr = IIterator_Package_MoveNext(iterator, &more)) {
		hr = IIterator_Package_get_Current(iterator, &package);
		CHECK(hr == S_OK, "%#lx", hr);
		IPackage_Release(package);
		count++;
	}
	CHECK(hr == S_OK, "%#lx", hr);
	IIterator_Package_Release(iterator);
	IIterable_Package_Release(packages);
	return count;
}

static UINT32 count_family(const WCHAR *family)
{
	IIterable_Package *found = NULL;
	HSTRING str = hstring(family);
	HRESULT hr;

	hr = IPackageManager_FindPackagesByUserSecurityIdPackageFamilyName(manager, NULL, str, &found);
	CHECK(hr == S_OK, "%#lx", hr);
	WindowsDeleteString(str);
	return found ? count_packages(found) : 0;
}

/* the directory of a package, or of one of its files */
static WCHAR *package_dir(const WCHAR *full_name, const WCHAR *file)
{
	static WCHAR path[MAX_PATH];
	WCHAR root[MAX_PATH];

	if (!GetEnvironmentVariableW(L"ProgramW6432", root, MAX_PATH))
		GetEnvironmentVariableW(L"ProgramFiles", root, MAX_PATH);
	swprintf(path, MAX_PATH, L"%ls\\WindowsApps\\%ls%ls%ls", root, full_name, file ? L"\\" : L"", file ? file : L"");
	return path;
}

static BOOL exists(const WCHAR *path)
{
	return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

/* the number of files and directories in a directory, without what's in them */
static int count_files(const WCHAR *dir)
{
	WIN32_FIND_DATAW data;
	WCHAR path[MAX_PATH];
	HANDLE find;
	int count = 0;

	swprintf(path, MAX_PATH, L"%ls\\*", dir);
	if ((find = FindFirstFileW(path, &data)) == INVALID_HANDLE_VALUE)
		return 0;
	do
		count += wcscmp(data.cFileName, L".") && wcscmp(data.cFileName, L"..") && wcsicmp(data.cFileName, L"Staging");
	while (FindNextFileW(find, &data));
	FindClose(find);
	return count;
}

static BOOL has_contents(const WCHAR *path, const char *expect)
{
	char buffer[256];
	DWORD size = 0;
	HANDLE file;

	file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	if (file == INVALID_HANDLE_VALUE)
		return FALSE;
	ReadFile(file, buffer, sizeof(buffer) - 1, &size, NULL);
	CloseHandle(file);
	buffer[size] = 0;
	return !strcmp(buffer, expect);
}

static BOOL trust(const WCHAR *name, const WCHAR *store_name, BOOL add)
{
	WCHAR path[MAX_PATH];
	const CERT_CONTEXT *cert, *found;
	HCERTSTORE store;
	BYTE buffer[4096];
	DWORD size = 0;
	HANDLE file;
	BOOL ret;

	swprintf(path, MAX_PATH, L"%ls\\%ls", packages, name);
	file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	ret = ReadFile(file, buffer, sizeof(buffer), &size, NULL);
	CloseHandle(file);
	cert = CertCreateCertificateContext(X509_ASN_ENCODING, buffer, size);
	CHECK(ret && cert, "%ls: %lu", path, GetLastError());
	store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_LOCAL_MACHINE, store_name);
	CHECK(store != NULL, "%lu", GetLastError());
	if (add)
		ret = CertAddCertificateContextToStore(store, cert, CERT_STORE_ADD_REPLACE_EXISTING, NULL);
	else if ((found = CertFindCertificateInStore(store, X509_ASN_ENCODING, 0, CERT_FIND_EXISTING, cert, NULL)))
		ret = CertDeleteCertificateFromStore(found);
	CHECK(ret, "%lu", GetLastError());
	CertCloseStore(store, 0);
	CertFreeCertificateContext(cert);
	return ret;
}

/* remove what an earlier run of the test has left */
static void clean_up(void)
{
	static const WCHAR *const names[] = {L"Optional", L"App", L"Needs", L"Identity", L"Framework", L"Sparse", L"Loose", L"Bundle", L"Bad"};
	IIterable_Package *packages_;
	IIterator_Package *iterator;
	IPackageId *id;
	IPackage *package;
	HSTRING family, name;
	WCHAR str[64], path[MAX_PATH];
	int i, tries;

	for (i = 0; i < ARRAYSIZE(names); i++) {
		swprintf(str, ARRAYSIZE(str), L"LSW.Test.%ls_k716nbfp7zp4w", names[i]);
		for (tries = 0; tries < 5; tries++) {
			family = hstring(str);
			IPackageManager_FindPackagesByUserSecurityIdPackageFamilyName(manager, NULL, family, &packages_);
			WindowsDeleteString(family);
			IIterable_Package_First(packages_, &iterator);
			IIterable_Package_Release(packages_);
			if (IIterator_Package_get_Current(iterator, &package) != S_OK) {
				IIterator_Package_Release(iterator);
				break;
			}
			IIterator_Package_Release(iterator);
			IPackage_get_Id(package, &id);
			IPackageId_get_FullName(id, &name);
			uninstall(WindowsGetStringRawBuffer(name, NULL));
			WindowsDeleteString(name);
			IPackageId_Release(id);
			IPackage_Release(package);
		}
	}
	trust(L"trusted.cer", L"TrustedPeople", FALSE);
	ExpandEnvironmentStringsW(L"%TEMP%\\lsw-msix.txt", path, MAX_PATH);	/* see wait_for_program() */
	DeleteFileW(path);
}

static void test_install(void)
{
	static const WCHAR family[] = L"LSW.Test.App_k716nbfp7zp4w";
	const WCHAR *app = our_name(L"App", L"1.0.0.0", ARCH), *app2 = our_name(L"App", L"1.2.0.0", ARCH);
	IStorageItem *item;
	IStorageFolder *folder;
	IPackageId *id;
	IPackage *package;
	IPackage2 *package2;
	IPackage3 *package3;
	IPackage8 *package8;
	IPackageStatus *status;
	IVectorView_AppListEntry *entries;
	IVectorView_Package *dependencies;
	IAppDisplayInfo *display;
	IAppListEntry *entry;
	PackageVersion version;
	ProcessorArchitecture arch;
	DateTime date;
	ULARGE_INTEGER now;
	FILETIME ft;
	UINT32 count;
	HRESULT hr;

	/* nobody trusts the certificate yet */
	hr = install(L"app-" ARCH L".msix");
	CHECK(hr == CERT_E_CHAINING, "%#lx", hr);
	CHECK(!is_installed(app), "it's installed");
	trust(L"trusted.cer", L"TrustedPeople", TRUE);

	hr = install(L"app-" ARCH L".msix");
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	CHECK(exists(package_dir(app, L"msixapp.exe")), "%ls", package_dir(app, L"msixapp.exe"));
	CHECK(has_contents(package_dir(app, L"readme.txt"), "This is the file of a package.\r\n"), "wrong contents");
	CHECK(has_contents(package_dir(app, L"Data\\with space \x00e9.txt"), "This is the file of a package.\r\n"), "wrong contents");
	CHECK(has_contents(package_dir(app, L"Data\\empty.txt"), ""), "wrong contents");
	CHECK(exists(package_dir(app, L"AppxManifest.xml")) && exists(package_dir(app, L"AppxBlockMap.xml")) &&
	      exists(package_dir(app, L"AppxSignature.p7x")), "no footprint files");
	CHECK(count_files(package_dir(L"Staging", NULL)) == 0, "something is left");

	package = find_package(app);
	CHECK(package != NULL, "%ls not found", app);
	if (!package)
		return;
	hr = IPackage_get_Id(package, &id);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK_HSTRING(IPackageId_get_Name(id, &str_), L"LSW.Test.App");
	CHECK_HSTRING(IPackageId_get_FullName(id, &str_), app);
	CHECK_HSTRING(IPackageId_get_FamilyName(id, &str_), family);
	CHECK_HSTRING(IPackageId_get_PublisherId(id, &str_), L"k716nbfp7zp4w");
	CHECK_HSTRING(IPackageId_get_Publisher(id, &str_), publisher);
	CHECK_HSTRING(IPackageId_get_ResourceId(id, &str_), L"");
	hr = IPackageId_get_Version(id, &version);
	CHECK(hr == S_OK && version.Major == 1 && !version.Minor && !version.Build && !version.Revision, "%#lx, %u.%u.%u.%u",
	      hr, version.Major, version.Minor, version.Build, version.Revision);
	hr = IPackageId_get_Architecture(id, &arch);
	CHECK(hr == S_OK && arch == (sizeof(void *) == 8 ? ProcessorArchitecture_X64 : ProcessorArchitecture_X86), "%#lx, %d", hr, arch);
	IPackageId_Release(id);
	CHECK_BOOLEAN(IPackage_get_IsFramework(package, &bool_), FALSE);
	hr = IPackage_get_Dependencies(package, &dependencies);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IVectorView_Package_get_Size(dependencies, &count);
	CHECK(hr == S_OK && count == 0, "%#lx, %u", hr, count);
	IVectorView_Package_Release(dependencies);
	hr = IPackage_get_InstalledLocation(package, &folder);
	CHECK(hr == S_OK, "%#lx", hr);
	item = query(folder, &IID_IStorageItem);
	CHECK_HSTRING(IStorageItem_get_Path(item, &str_), package_dir(app, NULL));
	CHECK_HSTRING(IStorageItem_get_Name(item, &str_), app);
	IStorageItem_Release(item);
	IStorageFolder_Release(folder);

	package2 = query(package, &IID_IPackage2);
	CHECK_HSTRING(IPackage2_get_DisplayName(package2, &str_), L"LSW Test App");
	CHECK_HSTRING(IPackage2_get_PublisherDisplayName(package2, &str_), L"LSW & friends");
	CHECK_HSTRING(IPackage2_get_Description(package2, &str_), L"A package for tests");
	CHECK_BOOLEAN(IPackage2_get_IsResourcePackage(package2, &bool_), FALSE);
	CHECK_BOOLEAN(IPackage2_get_IsBundle(package2, &bool_), FALSE);
	CHECK_BOOLEAN(IPackage2_get_IsDevelopmentMode(package2, &bool_), FALSE);
	IPackage2_Release(package2);

	package3 = query(package, &IID_IPackage3);
	hr = IPackage3_get_Status(package3, &status);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK_BOOLEAN(IPackageStatus_VerifyIsOK(status, &bool_), TRUE);
	CHECK_BOOLEAN(IPackageStatus_get_NotAvailable(status, &bool_), FALSE);
	IPackageStatus_Release(status);
	hr = IPackage3_get_InstalledDate(package3, &date);
	GetSystemTimeAsFileTime(&ft);
	now.LowPart = ft.dwLowDateTime;
	now.HighPart = ft.dwHighDateTime;
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(date.UniversalTime < now.QuadPart && now.QuadPart - date.UniversalTime < 600000000, "%#lx, %#lx",
	      (ULONG)(date.UniversalTime >> 32), now.HighPart);
	IPackage3_Release(package3);

	package8 = query(package, &IID_IPackage8);
	CHECK_HSTRING(IPackage8_get_InstalledPath(package8, &str_), package_dir(app, NULL));
	CHECK_HSTRING(IPackage8_get_EffectivePath(package8, &str_), package_dir(app, NULL));
	CHECK_HSTRING(IPackage8_get_EffectiveExternalPath(package8, &str_), L"");
	hr = IPackage8_GetAppListEntries(package8, &entries);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IVectorView_AppListEntry_get_Size(entries, &count);
	CHECK(hr == S_OK && count == 1, "%#lx, %u", hr, count);
	hr = IVectorView_AppListEntry_GetAt(entries, 0, &entry);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAppListEntry_get_DisplayInfo(entry, &display);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK_HSTRING(IAppDisplayInfo_get_DisplayName(display, &str_), L"LSW test App");
	IAppDisplayInfo_Release(display);
	IAppListEntry_Release(entry);
	IVectorView_AppListEntry_Release(entries);
	IPackage8_Release(package8);
	IPackage_Release(package);

	/* once more: nothing happens.  Other contents would need another version. */
	hr = install(L"app-" ARCH L".msix");
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	CHECK(count_family(family) == 1, "%u", count_family(family));

	/* an update takes its place */
	hr = install(L"app-1.2-" ARCH L".msix");
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	CHECK(is_installed(app2) && !is_installed(app), "it was not updated");
	CHECK(count_family(family) == 1, "%u", count_family(family));
	CHECK(has_contents(package_dir(app2, L"readme.txt"), "This is another version.\r\n"), "wrong contents");
	CHECK(!exists(package_dir(app, NULL)), "the old version is still there");

	hr = install(L"app-" ARCH L".msix");
	CHECK(hr == HRESULT_FROM_WIN32(15622), "%#lx", hr);	/* ERROR_INSTALL_PACKAGE_DOWNGRADE */
	CHECK(is_installed(app2) && !exists(package_dir(app, NULL)), "wrong version");

	hr = uninstall(app);
	CHECK(hr == HRESULT_FROM_WIN32(15601), "%#lx", hr);	/* ERROR_INSTALL_PACKAGE_NOT_FOUND */
	hr = uninstall(app2);
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	CHECK(!is_installed(app2) && !exists(package_dir(app2, NULL)), "it's still there");
	CHECK(count_files(package_dir(L"Staging", NULL)) == 0, "something is left");
	CHECK(count_family(family) == 0, "%u", count_family(family));
}

#define CANNOT_OPEN HRESULT_FROM_WIN32(15600)	/* ERROR_INSTALL_OPEN_PACKAGE_FAILED */

/* what can't be installed must leave nothing behind */
static void test_install_errors(void)
{
	static const struct {
		const WCHAR *name;
		HRESULT hr, hr2;
		const WCHAR *text;	/* has to be in the explanation */
	} tests[] = {
		{L"unsigned.msix", CANNOT_OPEN, 0, L"0x800B0100"},
		{L"unsigned-allowed.msix", CANNOT_OPEN, 0, L"0x800B0100"},
		{L"unknown.msix", CERT_E_UNTRUSTEDROOT},
		{L"tampered-contents.msix", APPX_E_CORRUPT_CONTENT, APPX_E_BLOCK_HASH_INVALID},
		{L"tampered-blockmap.msix", TRUST_E_BAD_DIGEST},
		{L"tampered-signature.msix", TRUST_E_BAD_DIGEST, NTE_BAD_SIGNATURE},
		{L"tampered-directory.msix", TRUST_E_BAD_DIGEST},
		{L"traversal.msix", CANNOT_OPEN, 0, L"0x80080206"},
		{L"traversal2.msix", CANNOT_OPEN, 0, L"0x80080206"},
		{L"absolute.msix", CANNOT_OPEN, 0, L"0x80080206"},
		{L"unmapped.msix", APPX_E_CORRUPT_CONTENT, APPX_E_INVALID_BLOCKMAP},
		{L"manifest.msix", APPX_E_INVALID_MANIFEST},
		{L"publisher.msix", HRESULT_FROM_WIN32(ERROR_BAD_FORMAT)},
		{L"arm64.msix", HRESULT_FROM_WIN32(15632)},	/* ERROR_INSTALL_WRONG_PROCESSOR_ARCHITECTURE */
		{L"future.msix", HRESULT_FROM_WIN32(15613)},	/* ERROR_INSTALL_PREREQUISITE_FAILED */
		{L"missing-" ARCH L".msix", HRESULT_FROM_WIN32(15603), 0, L"LSW.Test.Nowhere"},
								/* ERROR_INSTALL_RESOLVE_DEPENDENCY_FAILED */
		{L"optional.msix", HRESULT_FROM_WIN32(15634), 0, L"LSW.Test.App"},
							/* ERROR_INSTALL_OPTIONAL_PACKAGE_REQUIRES_MAIN_PACKAGE */
		{L"nothing.msix", CANNOT_OPEN, 0, L"0x80070002"},
	};
	int i, count = count_files(package_dir(L".", NULL));
	WCHAR outside[MAX_PATH];
	HRESULT hr;

	wcscpy(outside, package_dir(L"..\\readme.txt", NULL));
	for (i = 0; i < ARRAYSIZE(tests); i++) {
		hr = install(tests[i].name);
		CHECK(hr == tests[i].hr || (tests[i].hr2 && hr == tests[i].hr2), "%ls: %#lx %ls", tests[i].name, hr, error_text);
		if (tests[i].text)
			CHECK(wcsstr(error_text, tests[i].text) != NULL, "%ls: %ls", tests[i].name, error_text);
		CHECK(count_files(package_dir(L".", NULL)) == count, "%ls: something is left", tests[i].name);
		CHECK(count_files(package_dir(L"Staging", NULL)) == 0, "%ls: something is left", tests[i].name);
	}
	CHECK(!exists(outside) && !exists(package_dir(L"readme.txt", NULL)), "a file is outside of its package");

	/* the certificate has expired, and there is no time stamp from when it was valid */
	trust(L"expired-root.cer", L"Root", TRUE);
	hr = install(L"expired.msix");
	CHECK(hr == CERT_E_EXPIRED, "%#lx %ls", hr, error_text);
	trust(L"expired-root.cer", L"Root", FALSE);
	CHECK(!is_installed(our_name(L"Bad", L"1.0.0.0", L"neutral")), "it's installed");
}

static void test_dependencies(void)
{
	const WCHAR *needs = our_name(L"Needs", L"1.0.0.0", ARCH), *framework = our_name(L"Framework", L"1.0.0.0", ARCH);
	const WCHAR *framework2 = our_name(L"Framework", L"1.1.0.0", ARCH), *optional = our_name(L"Optional", L"1.0.0.0", L"neutral");
	IPackageManager5 *manager5;
	IAddPackageOptions *options;
	IPackageManager9 *manager9;
	IVector_Uri *uris = NULL;
	IVectorView_Package *list;
	IUriRuntimeClass *uri;
	deployment *operation;
	IPackage *package, *item;
	UINT32 count = 0;
	HRESULT hr;

	hr = install(L"needs-" ARCH L".msix");
	CHECK(hr == HRESULT_FROM_WIN32(15603), "%#lx", hr);
	CHECK(wcsstr(error_text, L"LSW.Test.Framework") != NULL, "%ls", error_text);

	/* what it needs is installed with it */
	options = create_object(RuntimeClass_Windows_Management_Deployment_AddPackageOptions, &IID_IAddPackageOptions);
	hr = IAddPackageOptions_get_DependencyPackageUris(options, &uris);
	CHECK(hr == S_OK, "%#lx", hr);
	uri = get_uri(L"framework-1.0-" ARCH L".msix");
	hr = IVector_Uri_Append(uris, uri);
	CHECK(hr == S_OK, "%#lx", hr);
	IUriRuntimeClass_Release(uri);
	IVector_Uri_Release(uris);
	manager9 = query(manager, &IID_IPackageManager9);
	uri = get_uri(L"needs-" ARCH L".msix");
	hr = IPackageManager9_AddPackageByUriAsync(manager9, uri, options, &operation);
	hr = finish_deployment(hr, operation);
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	IUriRuntimeClass_Release(uri);
	IAddPackageOptions_Release(options);
	IPackageManager9_Release(manager9);
	CHECK(is_installed(needs) && is_installed(framework), "not installed");

	package = find_package(needs);
	hr = IPackage_get_Dependencies(package, &list);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IVectorView_Package_get_Size(list, &count);
	CHECK(hr == S_OK && count == 1, "%#lx, %u", hr, count);
	if (count == 1) {
		IPackageId *id;
		IVectorView_Package_GetAt(list, 0, &item);
		CHECK_BOOLEAN(IPackage_get_IsFramework(item, &bool_), TRUE);
		IPackage_get_Id(item, &id);
		CHECK_HSTRING(IPackageId_get_FullName(id, &str_), framework);
		IPackageId_Release(id);
		IPackage_Release(item);
	}
	IVectorView_Package_Release(list);
	IPackage_Release(package);

	/* it's in use */
	hr = uninstall(framework);
	CHECK(FAILED(hr), "%#lx", hr);
	CHECK(is_installed(framework), "it's gone");

	/* with a newer version the program gets that one */
	hr = install(L"framework-1.1-" ARCH L".msix");
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	package = find_package(needs);
	hr = IPackage_get_Dependencies(package, &list);
	CHECK(hr == S_OK, "%#lx", hr);
	if (IVectorView_Package_GetAt(list, 0, &item) == S_OK) {
		IPackageId *id;
		IPackage_get_Id(item, &id);
		CHECK_HSTRING(IPackageId_get_FullName(id, &str_), framework2);
		IPackageId_Release(id);
		IPackage_Release(item);
	}
	IVectorView_Package_Release(list);
	IPackage_Release(package);

	hr = uninstall(needs);
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	hr = uninstall(framework2);
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	if (is_installed(framework))
		CHECK((hr = uninstall(framework)) == S_OK, "%#lx %ls", hr, error_text);
	CHECK(!exists(package_dir(framework, NULL)) && !exists(package_dir(framework2, NULL)), "something is left");

	/* an optional package goes with its main package */
	hr = install(L"app-" ARCH L".msix");
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	hr = install(L"optional.msix");
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	CHECK(is_installed(optional), "not installed");
	manager5 = query(manager, &IID_IPackageManager5);
	IPackageManager5_Release(manager5);
	hr = uninstall(our_name(L"App", L"1.0.0.0", ARCH));
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	CHECK(!is_installed(optional) && !exists(package_dir(optional, NULL)), "it's still there");
}

/* --- identity of programs --- */

static char output[16384];	/* of the last program */

/* run a program and keep what it prints; returns its exit code */
static DWORD run(const WCHAR *format, ...)
{
	SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
	STARTUPINFOW si = {sizeof(si)};
	PROCESS_INFORMATION process;
	WCHAR command[4 * MAX_PATH];
	DWORD code = ~0u, size, pos = 0;
	HANDLE read, write;
	char *p, *q;
	va_list args;

	va_start(args, format);
	vswprintf(command, ARRAYSIZE(command), format, args);
	va_end(args);
	output[0] = 0;
	CreatePipe(&read, &write, &sa, 0);
	SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdOutput = write;
	si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
	if (CreateProcessW(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &si, &process)) {
		CloseHandle(write);
		while (pos < sizeof(output) - 1 && ReadFile(read, output + pos, sizeof(output) - 1 - pos, &size, NULL) && size)
			pos += size;
		output[pos] = 0;
		WaitForSingleObject(process.hProcess, 20000);
		GetExitCodeProcess(process.hProcess, &code);
		CloseHandle(process.hProcess);
		CloseHandle(process.hThread);
	} else {
		sprintf(output, "error %lu\n", GetLastError());
		CloseHandle(write);
	}
	CloseHandle(read);
	for (p = q = output; *p; p++)
		if (*p != '\r')
			*q++ = *p;
	*q = 0;
	return code;
}

/* was there a line in the output? */
static BOOL has_line(const char *name, const WCHAR *value)
{
	char line[1024];
	const char *p;
	int len = sprintf(line, "%s=", name);

	len += WideCharToMultiByte(CP_UTF8, 0, value, -1, line + len, sizeof(line) - len, NULL, NULL) - 1;
	for (p = strstr(output, line); p; p = strstr(p + 1, line))
		if ((p == output || p[-1] == '\n') && p[len] == '\n')
			return TRUE;
	printf("no line \"%s\" in \"%s\"\n", line, output);
	return FALSE;
}
#define CHECK_LINE(name, value) CHECK(has_line(name, value), "wrong output")

static void check_identity(const WCHAR *name, const WCHAR *family, const WCHAR *application, const WCHAR *path)
{
	WCHAR id[256];

	CHECK_LINE("GetCurrentPackageFullName", name ? name : L"15700");
	CHECK_LINE("GetCurrentPackageFamilyName", name ? family : L"15700");
	swprintf(id, ARRAYSIZE(id), L"%ls!%ls", family, application);
	CHECK_LINE("GetCurrentApplicationUserModelId", name ? id : L"15703");
	CHECK_LINE("GetCurrentPackagePath", name ? path : L"15700");
}

/* what a program has written that somebody else has started */
static BOOL wait_for_program(void)
{
	WCHAR path[MAX_PATH];
	DWORD size;
	HANDLE file;
	char *p, *q;
	int i;

	ExpandEnvironmentStringsW(L"%TEMP%\\lsw-msix.txt", path, MAX_PATH);
	output[0] = 0;
	for (i = 0; i < 100 && !exists(path); i++)
		Sleep(100);
	file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (file == INVALID_HANDLE_VALUE)
		return FALSE;
	ReadFile(file, output, sizeof(output) - 1, &size, NULL);
	output[size] = 0;
	CloseHandle(file);
	DeleteFileW(path);
	for (p = q = output; *p; p++)
		if (*p != '\r')
			*q++ = *p;
	*q = 0;
	return TRUE;
}

static void test_other_kinds(void)
{
	const WCHAR *sparse = our_name(L"Sparse", L"1.0.0.0", L"neutral"), *loose = our_name(L"Loose", L"1.0.0.0", ARCH);
	const WCHAR *bundle = our_name(L"Bundle", L"3.1.0.0", ARCH);
	WCHAR unsigned_name[PACKAGE_FULL_NAME_MAX_LENGTH + 1], path[MAX_PATH];
	IRegisterPackageOptions *register_options;
	IAddPackageOptions *options;
	IPackageManager9 *manager9 = query(manager, &IID_IPackageManager9);
	IIterable_Package *found;
	IPackageId *id;
	IUriRuntimeClass *uri, *external;
	deployment *operation;
	IPackage *package;
	IPackage2 *package2;
	IPackage8 *package8;
	IPackage4 *package4;
	PackageSignatureKind kind;
	HSTRING name, pub, str;
	HRESULT hr;

	/* a manifest whose files are somewhere else */
	options = create_object(RuntimeClass_Windows_Management_Deployment_AddPackageOptions, &IID_IAddPackageOptions);
	swprintf(path, MAX_PATH, L"%ls\\external-" ARCH, packages);
	external = get_uri(path);
	hr = IAddPackageOptions_put_ExternalLocationUri(options, external);
	CHECK(hr == S_OK, "%#lx", hr);
	uri = get_uri(L"optional.msix");
	IUriRuntimeClass_Release(uri);
	uri = get_uri(L"app-" ARCH L".msix");
	hr = IPackageManager9_AddPackageByUriAsync(manager9, uri, options, &operation);
	hr = finish_deployment(hr, operation);
	CHECK(hr == HRESULT_FROM_WIN32(15662), "%#lx %ls", hr, error_text);	/* ERROR_PACKAGE_EXTERNAL_LOCATION_NOT_ALLOWED */
	IUriRuntimeClass_Release(uri);
	uri = get_uri(L"sparse.msix");
	hr = IPackageManager9_AddPackageByUriAsync(manager9, uri, options, &operation);
	hr = finish_deployment(hr, operation);
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	IUriRuntimeClass_Release(uri);
	IUriRuntimeClass_Release(external);
	IAddPackageOptions_Release(options);
	if ((package = find_package(sparse))) {
		package8 = query(package, &IID_IPackage8);
		CHECK_HSTRING(IPackage8_get_InstalledPath(package8, &str_), package_dir(sparse, NULL));
		CHECK_HSTRING(IPackage8_get_EffectiveExternalPath(package8, &str_), path);
		CHECK_HSTRING(IPackage8_get_EffectivePath(package8, &str_), path);
		IPackage8_Release(package8);
		IPackage_Release(package);
		/* its program says itself where it belongs to */
		run(L"\"%ls\\msixapp.exe\" identity", path);
		check_identity(sparse, L"LSW.Test.Sparse_k716nbfp7zp4w", L"App", package_dir(sparse, NULL));
		hr = uninstall(sparse);
		CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	} else
		CHECK(0, "not installed");
	CHECK(exists(path), "somebody else's files are gone");

	/* files that are used where they are */
	swprintf(path, MAX_PATH, L"%ls\\loose-" ARCH L"\\AppxManifest.xml", packages);
	uri = get_uri(path);
	hr = IPackageManager_RegisterPackageAsync(manager, uri, NULL, DeploymentOptions_None, &operation);
	hr = finish_deployment(hr, operation);
	CHECK(FAILED(hr), "%#lx", hr);
	register_options = create_object(RuntimeClass_Windows_Management_Deployment_RegisterPackageOptions, &IID_IRegisterPackageOptions);
	hr = IRegisterPackageOptions_put_DeveloperMode(register_options, TRUE);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IPackageManager9_RegisterPackageByUriAsync(manager9, uri, register_options, &operation);
	hr = finish_deployment(hr, operation);
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	IUriRuntimeClass_Release(uri);
	IRegisterPackageOptions_Release(register_options);
	if ((package = find_package(loose))) {
		*wcsrchr(path, '\\') = 0;
		package8 = query(package, &IID_IPackage8);
		CHECK_HSTRING(IPackage8_get_InstalledPath(package8, &str_), path);
		IPackage8_Release(package8);
		package2 = query(package, &IID_IPackage2);
		CHECK_BOOLEAN(IPackage2_get_IsDevelopmentMode(package2, &bool_), TRUE);
		IPackage2_Release(package2);
		IPackage_Release(package);
		hr = uninstall(loose);
		CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	} else
		CHECK(0, "not installed");
	CHECK(exists(path), "the files are gone");

	/* packages without a signature need the publisher that says so, and somebody who allows it */
	options = create_object(RuntimeClass_Windows_Management_Deployment_AddPackageOptions, &IID_IAddPackageOptions);
	hr = IAddPackageOptions_put_AllowUnsigned(options, TRUE);
	CHECK(hr == S_OK, "%#lx", hr);
	uri = get_uri(L"unsigned.msix");
	hr = IPackageManager9_AddPackageByUriAsync(manager9, uri, options, &operation);
	hr = finish_deployment(hr, operation);
	CHECK(FAILED(hr), "%#lx", hr);
	IUriRuntimeClass_Release(uri);
	uri = get_uri(L"unsigned-allowed.msix");
	hr = IPackageManager9_AddPackageByUriAsync(manager9, uri, options, &operation);
	hr = finish_deployment(hr, operation);
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	IUriRuntimeClass_Release(uri);
	IAddPackageOptions_Release(options);
	name = hstring(L"LSW.Test.Unsigned");
	pub = hstring(L"CN=LSW Test, OID.2.25.311729368913984317654407730594956997722=1");
	hr = IPackageManager_FindPackagesByUserSecurityIdNamePublisher(manager, NULL, name, pub, &found);
	CHECK(hr == S_OK, "%#lx", hr);
	package = NULL;
	if (hr == S_OK) {
		IIterator_Package *iterator;
		IIterable_Package_First(found, &iterator);
		IIterator_Package_get_Current(iterator, &package);
		IIterator_Package_Release(iterator);
		CHECK(count_packages(found) == 1, "not found");
	}
	WindowsDeleteString(name);
	WindowsDeleteString(pub);
	if (package) {
		package4 = query(package, &IID_IPackage4);
		hr = IPackage4_get_SignatureKind(package4, &kind);
		CHECK(hr == S_OK && kind == PackageSignatureKind_None, "%#lx, %d", hr, kind);
		IPackage4_Release(package4);
		IPackage_get_Id(package, &id);
		IPackageId_get_FullName(id, &str);
		wcscpy(unsigned_name, WindowsGetStringRawBuffer(str, NULL));
		WindowsDeleteString(str);
		IPackageId_Release(id);
		IPackage_Release(package);
		hr = uninstall(unsigned_name);
		CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	}
	IPackageManager9_Release(manager9);

	/* the package for this machine is taken from a bundle */
	hr = install(L"app.msixbundle");
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
#ifndef _WIN64
	{
		BOOL wow64 = FALSE;
		if (IsWow64Process(GetCurrentProcess(), &wow64) && wow64)
			bundle = our_name(L"Bundle", L"3.1.0.0", L"x64");
	}
#endif
	CHECK(is_installed(bundle) && exists(package_dir(bundle, L"msixapp.exe")), "%ls isn't installed", bundle);
	hr = uninstall(bundle);
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	CHECK(count_family(L"LSW.Test.Bundle_k716nbfp7zp4w") == 0, "something is left");
}

static void *kernel_function(const char *name)
{
	void *function = (void *)GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), name);

	CHECK(function != NULL, "no %s", name);
	return function;
}

static BOOL shell_execute(const WCHAR *file)
{
	SHELLEXECUTEINFOW info = {sizeof(info), SEE_MASK_FLAG_NO_UI};

	info.lpFile = file;
	info.nShow = SW_SHOWNORMAL;
	return ShellExecuteExW(&info);
}

static LONG get_registry(HKEY root, const WCHAR *key, const WCHAR *name, WCHAR *value)
{
	DWORD size = MAX_PATH * sizeof(WCHAR);

	return RegGetValueW(root, key, name, RRF_RT_REG_SZ, NULL, value, &size);
}

static void test_identity(void)
{
	static const WCHAR family[] = L"LSW.Test.Identity_k716nbfp7zp4w", class_id[] = L"{5a1c8f0e-7f1e-4b61-9d34-2f1a40a6c801}";
	const WCHAR *name = our_name(L"Identity", L"1.0.0.0", ARCH), *framework = our_name(L"Framework", L"1.0.0.0", ARCH);
	LONG (WINAPI *get_full_name)(HANDLE, UINT32 *, WCHAR *) = kernel_function("GetPackageFullName");
	LONG (WINAPI *get_model_id)(HANDLE, UINT32 *, WCHAR *) = kernel_function("GetApplicationUserModelId");
	LONG (WINAPI *get_path)(const WCHAR *, UINT32 *, WCHAR *) = kernel_function("GetPackagePathByFullName");
	LONG (WINAPI *get_packages)(const WCHAR *, UINT32 *, WCHAR **, UINT32 *, WCHAR *) = kernel_function("GetPackagesByPackageFamily");
	LONG (WINAPI *open_info)(const WCHAR *, UINT32, void **) = kernel_function("OpenPackageInfoByFullName");
	LONG (WINAPI *get_ids)(void *, UINT32 *, BYTE *, UINT32 *) = kernel_function("GetPackageApplicationIds");
	LONG (WINAPI *close_info)(void *) = kernel_function("ClosePackageInfo");
	WCHAR dir[MAX_PATH], outside[MAX_PATH], str[MAX_PATH], line[MAX_PATH], alias[MAX_PATH], *names[4];
	static ULONGLONG buffer[512];
	STARTUPINFOW si = {sizeof(si)};
	PROCESS_INFORMATION process;
	UINT32 size, count;
	void *info;
	HRESULT hr;
	DWORD ret;
	LONG err;

	hr = install(L"framework-1.0-" ARCH L".msix");
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	hr = install(L"identity-" ARCH L".msix");
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	if (hr != S_OK)
		return;
	wcscpy(dir, package_dir(name, NULL));
	swprintf(outside, MAX_PATH, L"%ls\\external-" ARCH L"\\msixapp.exe", packages);

	/* programs of the package, and one that isn't */
	ret = run(L"\"%ls\\msixapp.exe\" identity", dir);
	CHECK(ret == 0, "%lu", ret);
	check_identity(name, family, L"App", dir);
	swprintf(line, MAX_PATH, L"%ls in %ls", name, dir);
	CHECK_LINE("package0", line);
	swprintf(line, MAX_PATH, L"%ls in %ls", framework, package_dir(framework, NULL));
	CHECK_LINE("package1", line);
	run(L"\"%ls\\bin\\second.exe\" identity", dir);
	check_identity(name, family, L"Second", dir);
	run(L"\"%ls\" identity", outside);
	check_identity(NULL, NULL, NULL, NULL);
	CHECK_LINE("GetCurrentPackageInfo", L"15700");

	/* DLLs of the package and of the framework */
	run(L"\"%ls\\bin\\second.exe\" dll msixdll.dll", dir);
	CHECK_LINE("answer", L"42");
	run(L"\"%ls\\bin\\second.exe\" dll msixdll2.dll", dir);
	CHECK_LINE("answer", L"42");
	ret = run(L"\"%ls\" dll msixdll.dll", outside);
	CHECK(ret == 1, "%lu", ret);

	/* what the programs start themselves belongs to the package if it's a part of it, or if they want that */
	run(L"\"%ls\\msixapp.exe\" start 0 -- \"%ls\\bin\\second.exe\" identity", dir, dir);
	check_identity(name, family, L"App", dir);
	run(L"\"%ls\\msixapp.exe\" start 0 -- \"%ls\" identity", dir, outside);
	check_identity(NULL, NULL, NULL, NULL);
	run(L"\"%ls\\msixapp.exe\" start 2 -- \"%ls\" identity", dir, outside);
	check_identity(name, family, L"App", dir);
	run(L"\"%ls\\msixapp.exe\" start 2 -- \"%ls\" start 0 -- \"%ls\" identity", dir, outside, outside);
	check_identity(name, family, L"App", dir);
	run(L"\"%ls\\msixapp.exe\" start 4 -- \"%ls\" identity", dir, outside);
	check_identity(name, family, L"App", dir);
	run(L"\"%ls\\msixapp.exe\" start 4 -- \"%ls\" start 0 -- \"%ls\" identity", dir, outside, outside);
	check_identity(NULL, NULL, NULL, NULL);

	/* directories */
	ExpandEnvironmentStringsW(L"%LOCALAPPDATA%", str, MAX_PATH);
	run(L"\"%ls\\msixapp.exe\" folder 0x50000", dir);	/* KF_FLAG_NO_PACKAGE_REDIRECTION, KF_FLAG_RETURN_FILTER_REDIRECTION_TARGET */
	CHECK_LINE("folder", str);
	swprintf(line, MAX_PATH, L"%ls\\Packages\\%ls\\LocalState", str, family);
	run(L"\"%ls\\msixapp.exe\" folder 0x80000", dir);	/* KF_FLAG_FORCE_APP_DATA_REDIRECTION */
	CHECK_LINE("folder", line);

	/* the data of the application, first written, then read by another process */
	{
		static const struct { const char *key; const WCHAR *path; } folders[] = {
			{"LocalFolder", L"LocalState"}, {"RoamingFolder", L"RoamingState"}, {"TemporaryFolder", L"TempState"},
			{"LocalCacheFolder", L"LocalCache"}, {"ms-appdata:///local/some%20file.txt", L"LocalState\\some file.txt"},
		};
		WCHAR file[MAX_PATH];
		unsigned int i;
		HANDLE handle;

		swprintf(file, MAX_PATH, L"%ls\\some file.txt", line);
		handle = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
		CHECK(handle != INVALID_HANDLE_VALUE, "%lu", GetLastError());
		CloseHandle(handle);
		run(L"\"%ls\\msixapp.exe\" data \"some text\"", dir);
		CHECK_LINE("Package", name);
		for (i = 0; i < ARRAYSIZE(folders); i++) {
			swprintf(line, MAX_PATH, L"%ls\\Packages\\%ls\\%ls", str, family, folders[i].path);
			CHECK_LINE(folders[i].key, line);
		}
		swprintf(line, MAX_PATH, L"%ls\\msixapp.exe", dir);
		CHECK_LINE("ms-appx:///msixapp.exe", line);
		CHECK_LINE("ms-appx:///missing.txt", L"0x80070002");
		CHECK_LINE("change", L"1 text");
		CHECK_LINE("change", L"3 text");
		CHECK_LINE("replaced", L"0");
		CHECK_LINE("replaced again", L"1");
		CHECK_LINE("bad", L"0x8007065e");
		CHECK_LINE("existing", L"0x80070002");
		for (i = 0; i < 2; i++) {
			if (i) run(L"\"%ls\\msixapp.exe\" data", dir);
			CHECK_LINE("text", L"some text");
			CHECK_LINE("number", L"-17");
			CHECK_LINE("missing", L"null");
			CHECK_LINE("size", L"3");
			CHECK_LINE("class", L"Windows.Storage.ApplicationDataCompositeValue");
			CHECK_LINE("composite b", L"second");
			CHECK_LINE("children", L"1");
			CHECK_LINE("child text", L"in the child");
		}
		CHECK_LINE("left", L"2");
		CHECK_LINE("cleared", L"0");
		CHECK_LINE("children left", L"0");
	}

	/* aliases */
	ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Microsoft\\WindowsApps", alias, MAX_PATH);
	run(L"\"%ls\\lsw-msix-test.exe\" identity", alias);
	check_identity(name, family, L"App", dir);
	GetEnvironmentVariableW(L"PATH", str, MAX_PATH);
	SetEnvironmentVariableW(L"PATH", alias);
	run(L"lsw-msix-test identity");
	check_identity(name, family, L"App", dir);
	run(L"cmd.exe /c lsw-msix-test identity");
	check_identity(name, family, L"App", dir);
	SetEnvironmentVariableW(L"PATH", str);

	/* from outside */
	swprintf(line, MAX_PATH, L"\"%ls\\msixapp.exe\" wait 60000", dir);
	ret = CreateProcessW(NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &si, &process);
	CHECK(ret, "%lu", GetLastError());
	for (count = 0; count < 100; count++) {
		size = ARRAYSIZE(str);
		if ((err = get_full_name(process.hProcess, &size, str)) != 15700)
			break;
		Sleep(50);
	}
	CHECK(!err && !wcscmp(str, name) && size == wcslen(name) + 1, "%ld, %u", err, size);
	size = ARRAYSIZE(str);
	err = get_model_id(process.hProcess, &size, str);
	CHECK(!err && !wcsncmp(str, family, wcslen(family)) && !wcscmp(str + wcslen(family), L"!App"), "%ld", err);
	size = 0;
	err = get_path(name, &size, NULL);
	CHECK(err == ERROR_INSUFFICIENT_BUFFER && size == wcslen(dir) + 1, "%ld, %u", err, size);
	err = get_path(name, &size, str);
	CHECK(!err && !wcscmp(str, dir), "%ld, %ls", err, str);
	size = count = 0;
	err = get_packages(family, &count, NULL, &size, NULL);
	CHECK(err == ERROR_INSUFFICIENT_BUFFER && count == 1 && size == wcslen(name) + 1, "%ld, %u, %u", err, count, size);
	err = get_packages(family, &count, names, &size, str);
	CHECK(!err && !wcscmp(names[0], name), "%ld", err);
	err = open_info(name, 0, &info);
	CHECK(!err, "%ld", err);
	size = sizeof(buffer);
	err = get_ids(info, &size, (BYTE *)buffer, &count);
	CHECK(!err && count == 4, "%ld, %u", err, count);
	if (!err && count == 4) {
		swprintf(line, MAX_PATH, L"%ls!Second", family);
		for (size = 0; size < count && wcscmp(((WCHAR **)buffer)[size], line); size++)
			;
		CHECK(size < count, "no %ls", line);
	}
	close_info(info);

	/* what the system starts */
	err = get_registry(HKEY_CLASSES_ROOT, L"lsw-msix-test", NULL, str);
	CHECK(!err && !wcscmp(str, L"URL:LSW test protocol"), "%ld", err);
	CHECK(shell_execute(L"lsw-msix-test:something"), "%lu", GetLastError());
	CHECK(wait_for_program(), "not started");
	CHECK_LINE("argument", L"lsw-msix-test:something");
	check_identity(name, family, L"App", dir);
	ExpandEnvironmentStringsW(L"%TEMP%\\lsw test.lswmsix", str, MAX_PATH);
	CloseHandle(CreateFileW(str, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL));
	CHECK(shell_execute(str), "%lu", GetLastError());
	CHECK(wait_for_program(), "not started");
	CHECK_LINE("argument", str);
	check_identity(name, family, L"App", dir);
	DeleteFileW(str);

	/* the rest is for others, too */
	swprintf(line, MAX_PATH, L"CLSID\\%ls\\LocalServer32", class_id);
	err = get_registry(HKEY_CLASSES_ROOT, line, NULL, str);
	CHECK(!err && wcsstr(str, L"msixapp.exe\" com"), "%ld", err);
	swprintf(line, MAX_PATH, L"%ls!LswTask", family);
	err = get_registry(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", line, str);
	CHECK(!err && wcsstr(str, L"msixapp.exe"), "%ld", err);

	/* removing the package ends its programs */
	hr = uninstall(name);
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	ret = WaitForSingleObject(process.hProcess, 5000);
	CHECK(ret == WAIT_OBJECT_0, "still running");
	TerminateProcess(process.hProcess, 1);
	CloseHandle(process.hProcess);
	CloseHandle(process.hThread);
	err = get_registry(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", line, str);
	CHECK(err == ERROR_FILE_NOT_FOUND, "%ld", err);
	swprintf(line, MAX_PATH, L"CLSID\\%ls\\LocalServer32", class_id);
	err = get_registry(HKEY_CLASSES_ROOT, line, NULL, str);
	CHECK(err == ERROR_FILE_NOT_FOUND, "%ld", err);
	err = get_registry(HKEY_CLASSES_ROOT, L"lsw-msix-test", NULL, str);
	CHECK(err == ERROR_FILE_NOT_FOUND, "%ld", err);
	err = get_registry(HKEY_CLASSES_ROOT, L".lswmsix", NULL, str);
	CHECK(err == ERROR_FILE_NOT_FOUND, "%ld", err);
	CHECK(!shell_execute(L"lsw-msix-test:something"), "still there");
	wcscat(alias, L"\\lsw-msix-test.exe");
	CHECK(!exists(alias), "%ls is still there", alias);
	CHECK(!exists(dir), "%ls is still there", dir);
}

/* links are opened by an object for single-threaded apartments */
static DWORD CALLBACK open_link(void *link)
{
	BOOL ret;

	CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	ret = shell_execute(link);
	CoUninitialize();
	return ret;
}

/* starting the applications, and the program that installs packages */
static void test_starting(void)
{
	static const WCHAR family[] = L"LSW.Test.Identity_k716nbfp7zp4w";
	static const WCHAR uninstall_key[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\";
	const WCHAR *name = our_name(L"Identity", L"1.0.0.0", ARCH);
	WCHAR dir[MAX_PATH], str[MAX_PATH], key[MAX_PATH], link[MAX_PATH], link2[MAX_PATH];
	IApplicationActivationManager *activation;
	IShellItemArray *items;
	IShellItem *item;
	HANDLE process, thread;
	DWORD pid, ret;
	HRESULT hr;
	LONG err;

	hr = CoCreateInstance(&CLSID_ApplicationActivationManager, NULL, CLSCTX_INPROC_SERVER, &IID_IApplicationActivationManager,
		(void **)&activation);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr != S_OK)
		return;
	pid = 1;
	hr = IApplicationActivationManager_ActivateApplication(activation, L"LSW.Test.Identity_k716nbfp7zp4w!App", NULL, AO_NONE, &pid);
	CHECK(hr == 0x80270254 && !pid, "%#lx, %lu", hr, pid);	/* E_APPLICATION_NOT_REGISTERED */

	/* installed by the program */
	hr = install(L"framework-1.0-" ARCH L".msix");
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
	ret = run(L"appinstaller.exe /quiet \"%ls\\unknown.msix\"", packages);
	CHECK(ret == 0x800b0109 || ret == 0x800b010a, "%#lx: %s", ret, output);
	ret = run(L"appinstaller.exe /quiet \"%ls\\nothing.msix\"", packages);
	CHECK(ret == NOT_FOUND, "%#lx: %s", ret, output);
	ret = run(L"appinstaller.exe /quiet \"%ls\\identity-" ARCH L".msix\"", packages);
	CHECK(ret == S_OK, "%#lx: %s", ret, output);
	CHECK(is_installed(name), "not installed");
	if (!is_installed(name)) {
		IApplicationActivationManager_Release(activation);
		return;
	}
	wcscpy(dir, package_dir(name, NULL));

	/* the manager; the arguments replace those of the manifest */
	hr = IApplicationActivationManager_ActivateApplication(activation, L"LSW.Test.Identity_k716nbfp7zp4w!App", L"save \"by the manager\"",
		AO_NONE, &pid);
	CHECK(hr == S_OK && pid, "%#lx", hr);
	CHECK(wait_for_program(), "not started");
	CHECK_LINE("argument", L"by the manager");
	check_identity(name, family, L"App", dir);
	hr = IApplicationActivationManager_ActivateApplication(activation, L"LSW.Test.Identity_k716nbfp7zp4w!App", L"wait 60000", AO_NONE, &pid);
	CHECK(hr == S_OK && pid, "%#lx", hr);
	process = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
	CHECK(process != NULL, "%lu", GetLastError());
	CHECK(WaitForSingleObject(process, 200) == WAIT_TIMEOUT, "ended");
	TerminateProcess(process, 0);
	CloseHandle(process);
	hr = IApplicationActivationManager_ActivateApplication(activation, L"LSW.Test.Identity_k716nbfp7zp4w!Second", NULL, AO_NONE, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(wait_for_program(), "not started");
	CHECK_LINE("argument", L"second program");
	check_identity(name, family, L"Second", dir);
	hr = IApplicationActivationManager_ActivateApplication(activation, L"LSW.Test.Identity_k716nbfp7zp4w!Third", NULL, AO_NONE, &pid);
	CHECK(hr == 0x80270254, "%#lx", hr);
	hr = IApplicationActivationManager_ActivateApplication(activation, L"nonsense", NULL, AO_NONE, &pid);
	CHECK(FAILED(hr), "%#lx", hr);
	hr = IApplicationActivationManager_ActivateApplication(activation, NULL, NULL, AO_NONE, &pid);
	CHECK(hr == E_INVALIDARG, "%#lx", hr);
	/* not a desktop application */
	hr = IApplicationActivationManager_ActivateApplication(activation, L"LSW.Test.Identity_k716nbfp7zp4w!Universal", NULL, AO_NONE, &pid);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED) && !pid, "%#lx", hr);
	CHECK(!shell_execute(L"shell:AppsFolder\\LSW.Test.Identity_k716nbfp7zp4w!Universal") &&
		GetLastError() == ERROR_NOT_SUPPORTED, "%lu", GetLastError());

	hr = SHCreateItemFromParsingName(dir, NULL, &IID_IShellItem, (void **)&item);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = SHCreateShellItemArrayFromShellItem(item, &IID_IShellItemArray, (void **)&items);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IApplicationActivationManager_ActivateForFile(activation, L"LSW.Test.Identity_k716nbfp7zp4w!App", items, L"open", &pid);
	CHECK(hr == S_OK && pid, "%#lx", hr);
	IShellItemArray_Release(items);
	IShellItem_Release(item);
	IApplicationActivationManager_Release(activation);

	/* the folder with the applications */
	CHECK(shell_execute(L"shell:AppsFolder\\LSW.Test.Identity_k716nbfp7zp4w!Second"), "%lu", GetLastError());
	CHECK(wait_for_program(), "not started");
	CHECK_LINE("argument", L"second program");
	check_identity(name, family, L"Second", dir);
	CHECK(!shell_execute(L"shell:appsFolder\\LSW.Test.Nothing_k716nbfp7zp4w!App") && GetLastError() == ERROR_FILE_NOT_FOUND,
		"%lu", GetLastError());
	run(L"explorer.exe shell:AppsFolder\\LSW.Test.Identity_k716nbfp7zp4w!Second");
	CHECK(wait_for_program(), "not started");
	CHECK_LINE("argument", L"second program");

	/* the start menu */
	ExpandEnvironmentStringsW(L"%APPDATA%\\Microsoft\\Windows\\Start Menu\\Programs\\LSW test App.lnk", link, MAX_PATH);
	ExpandEnvironmentStringsW(L"%APPDATA%\\Microsoft\\Windows\\Start Menu\\Programs\\LSW test Second.lnk", link2, MAX_PATH);
	CHECK(exists(link), "no %ls", link);
	CHECK(exists(link2), "no %ls", link2);
	ExpandEnvironmentStringsW(L"%APPDATA%\\Microsoft\\Windows\\Start Menu\\Programs\\LSW test Hidden.lnk", str, MAX_PATH);
	CHECK(!exists(str), "%ls is there", str);
	thread = CreateThread(NULL, 0, open_link, link2, 0, NULL);
	CHECK(WaitForSingleObject(thread, 20000) == WAIT_OBJECT_0, "hangs");
	CHECK(GetExitCodeThread(thread, &ret) && ret, "not started");
	CloseHandle(thread);
	CHECK(wait_for_program(), "not started");
	CHECK_LINE("argument", L"second program");
	check_identity(name, family, L"Second", dir);

	/* removed as the control panel does it */
	swprintf(key, MAX_PATH, L"%ls%ls", uninstall_key, name);
	err = get_registry(HKEY_CURRENT_USER, key, L"DisplayName", str);
	CHECK(!err && *str, "%ld", err);
	err = get_registry(HKEY_CURRENT_USER, key, L"DisplayVersion", str);
	CHECK(!err && !wcscmp(str, L"1.0.0.0"), "%ld, %ls", err, str);
	err = get_registry(HKEY_CURRENT_USER, key, L"InstallLocation", str);
	CHECK(!err && !wcscmp(str, dir), "%ld", err);
	err = get_registry(HKEY_CURRENT_USER, key, L"UninstallString", str);
	CHECK(!err && wcsstr(str, L"appinstaller.exe"), "%ld", err);
	err = get_registry(HKEY_CURRENT_USER, key, L"QuietUninstallString", str);
	CHECK(!err, "%ld", err);
	ret = run(L"%ls", str);
	CHECK(ret == S_OK, "%#lx: %s", ret, output);
	CHECK(!is_installed(name), "still installed");
	CHECK(!exists(link) && !exists(link2), "still in the start menu");
	err = get_registry(HKEY_CURRENT_USER, key, L"DisplayName", str);
	CHECK(err == ERROR_FILE_NOT_FOUND, "%ld", err);
	ret = run(L"appinstaller.exe /quiet /remove %ls", name);
	CHECK(FAILED((HRESULT)ret), "%#lx", ret);

	/* the file that says where the package is */
	swprintf(str, MAX_PATH, L"%ls\\identity-" ARCH L".appinstaller", packages);
	ret = run(L"appinstaller.exe /quiet \"%ls\"", str);
	CHECK(ret == S_OK, "%#lx: %s", ret, output);
	CHECK(is_installed(name), "not installed");
	hr = uninstall(name);
	CHECK(hr == S_OK, "%#lx %ls", hr, error_text);
}

/* programs without a package can use framework packages */
static void test_dynamic_dependencies(void)
{
	static const WCHAR family[] = L"LSW.Test.Framework_k716nbfp7zp4w";
	const WCHAR *framework = our_name(L"Framework", L"1.0.0.0", ARCH);
	HRESULT (WINAPI *create)(PSID, const WCHAR *, UINT64, int, int, const WCHAR *, int, WCHAR **) = kernel_function("TryCreatePackageDependency");
	HRESULT (WINAPI *add)(const WCHAR *, INT32, int, void **, WCHAR **) = kernel_function("AddPackageDependency");
	HRESULT (WINAPI *remove)(void *) = kernel_function("RemovePackageDependency");
	HRESULT (WINAPI *delete)(const WCHAR *) = kernel_function("DeletePackageDependency");
	HRESULT (WINAPI *resolve)(const WCHAR *, WCHAR **) = kernel_function("GetResolvedPackageFullNameForPackageDependency");
	LONG (WINAPI *get_info)(UINT32, UINT32 *, BYTE *, UINT32 *) = kernel_function("GetCurrentPackageInfo");
	WCHAR *id = NULL, *full_name = NULL, *str;
	static BYTE buffer[4096];
	HMODULE module;
	void *context;
	UINT32 size, count;
	HRESULT hr;
	LONG err;

	CHECK(is_installed(framework), "%ls isn't installed", framework);
	hr = create(NULL, L"LSW.Test.Nowhere_k716nbfp7zp4w", 0, 0, 0, NULL, 0, &id);
	CHECK(FAILED(hr) && !id, "%#lx", hr);
	hr = create(NULL, family, 0x0005000000000000, 0, 0, NULL, 0, &id);	/* 5.0.0.0 */
	CHECK(FAILED(hr) && !id, "%#lx", hr);
	hr = create(NULL, family, 0x0001000000000000, 0, 0, NULL, 0, &id);
	CHECK(hr == S_OK && id, "%#lx", hr);
	if (hr != S_OK)
		return;
	module = LoadLibraryW(L"msixdll.dll");
	CHECK(!module, "it's there already");
	hr = add(id, 0, 0, &context, &full_name);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(full_name && !wcscmp(full_name, framework), "%ls", full_name);
	HeapFree(GetProcessHeap(), 0, full_name);
	module = LoadLibraryW(L"msixdll.dll");
	CHECK(module != NULL, "%lu", GetLastError());
	FreeLibrary(module);
	size = count = 0;
	err = get_info(0x100030, &size, NULL, &count);	/* PACKAGE_FILTER_HEAD | PACKAGE_FILTER_DIRECT | PACKAGE_FILTER_DYNAMIC */
	CHECK(err == ERROR_INSUFFICIENT_BUFFER, "%ld", err);
	size = sizeof(buffer);
	err = get_info(0x100030, &size, buffer, &count);
	CHECK(!err && count == 1, "%ld, %u", err, count);
	hr = resolve(id, &str);
	CHECK(hr == S_OK && str && !wcscmp(str, framework), "%#lx", hr);
	HeapFree(GetProcessHeap(), 0, str);
	hr = remove(context);
	CHECK(hr == S_OK, "%#lx", hr);
	module = LoadLibraryW(L"msixdll.dll");
	CHECK(!module, "it's still there");
	hr = delete(id);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = add(id, 0, 0, &context, &full_name);
	CHECK(FAILED(hr), "%#lx", hr);
	HeapFree(GetProcessHeap(), 0, id);
}

/* msix install <file>, msix remove <full name>, or without arguments the tests */
int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	GetModuleFileNameW(NULL, packages, MAX_PATH);
	wcscpy(wcsrchr(packages, '\\') + 1, L"msix");
	RoInitialize(RO_INIT_MULTITHREADED);

	if (argc == 3) {
		WCHAR name[MAX_PATH];
		HRESULT hr;

		MultiByteToWideChar(CP_ACP, 0, argv[2], -1, name, MAX_PATH);
		manager = create_object(RuntimeClass_Windows_Management_Deployment_PackageManager, &IID_IPackageManager);
		if (!strcmp(argv[1], "install") && !wcschr(name, ':'))	/* one of ours */
			trust(L"trusted.cer", L"TrustedPeople", TRUE);
		hr = !strcmp(argv[1], "install") ? install(name) : uninstall(name);
		printf("%#lx %ls\n", hr, error_text);
		return FAILED(hr);
	}

	RUN(test_reader);
	RUN(test_bad_packages);
	RUN(test_bundle_reader);

	if ((manager = create_object(RuntimeClass_Windows_Management_Deployment_PackageManager, &IID_IPackageManager))) {
		clean_up();
		RUN(test_install);
		RUN(test_install_errors);
		RUN(test_dependencies);
		RUN(test_other_kinds);
		RUN(test_identity);
		RUN(test_starting);
		RUN(test_dynamic_dependencies);
		uninstall(our_name(L"Framework", L"1.0.0.0", ARCH));
		trust(L"trusted.cer", L"TrustedPeople", FALSE);
		IPackageManager_Release(manager);
	}

	return finish("msix");
}
