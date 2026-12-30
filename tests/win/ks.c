// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * AVStream drivers: installs the driver of a camera without hardware
 * (testks.c) and looks at the properties of its filters, and at the pictures
 * that programs get from it.
 *
 *	ks64.exe [32]	install the 64-bit or the 32-bit driver, test, remove it
 *	ks32.exe test	test only
 */
#define COBJMACROS
#include "wintest.h"
#include <setupapi.h>
#include <newdev.h>
#define STRSAFE_NO_DEPRECATE
#include <dshow.h>
#include <qedit.h>
#include <ks.h>
#include <ksmedia.h>
#include "testks.h"
#include <initguid.h>	/* only for the ones below */

DEFINE_GUID(camera_class, 0xca3e7ab9, 0xb4c3, 0x4ae6, 0x82, 0x51, 0x57, 0x9e, 0xf9, 0x33, 0x89, 0x0f);
DEFINE_GUID(category_capture, 0x65e8773d, 0x8f56, 0x11d0, 0xa3, 0xb9, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96);
DEFINE_GUID(category_video, 0x6994ad05, 0x93ef, 0x11d0, 0xa3, 0xcc, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96);
DEFINE_GUID(category_camera, 0xe5323777, 0xf976, 0x4f5b, 0x9b, 0x55, 0xb9, 0x46, 0x99, 0xc4, 0x6e, 0x44);
DEFINE_GUID(invert_category, 0x7d1f6a30, 0x54e2, 0x4c0b, 0xa1, 0x3e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x03);
DEFINE_GUID(test_set, 0x7d1f6a30, 0x54e2, 0x4c0b, 0xa1, 0x3e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x01);
DEFINE_GUID(bytes_type, 0x7d1f6a30, 0x54e2, 0x4c0b, 0xa1, 0x3e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x02);
DEFINE_GUID(component, 0x7d1f6a30, 0x54e2, 0x4c0b, 0xa1, 0x3e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x05);
/* libksguid.a of mingw-w64 has another value for this one */
DEFINE_GUID(topology_set, 0x720d4ac0, 0x7533, 0x11d0, 0xa5, 0xd6, 0x28, 0xdb, 0x04, 0xc1, 0x00, 0x00);
DEFINE_GUID(rgb24, 0xe436eb7d, 0x524f, 0x11ce, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
DEFINE_GUID(yuy2, 0x32595559, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(nv12, 0x3231564e, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(CLSID_SampleGrabber, 0xc1f400a0, 0x3f08, 0x11d3, 0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37);
DEFINE_GUID(CLSID_NullRenderer, 0xc1f400a4, 0x3f08, 0x11d3, 0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37);
DEFINE_GUID(rgb32, 0xe436eb7e, 0x524f, 0x11ce, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);

static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=Camera\n"
	"ClassGuid={ca3e7ab9-b4c3-4ae6-8251-579ef933890f}\n"
	"Provider=%Provider%\n"
	"DriverVer=12/29/2026,1.0.0.0\n"
	"[Manufacturer]\n"
	"%Provider%=Models,NTamd64\n"
	"[Models.NTamd64]\n"
	"%DeviceName%=Install," HARDWARE_ID "\n"
	"[DestinationDirs]\n"
	"DefaultDestDir=12\n"
	"[Install.NT]\n"
	"Include=ks.inf,kscaptur.inf\n"
	"Needs=KS.Registration,KSCAPTUR.Registration.NT\n"
	"CopyFiles=Files\n"
	"[Files]\n"
	DRIVER ".sys\n"
	"[Install.NT.Interfaces]\n"
	"AddInterface={65e8773d-8f56-11d0-a3b9-00a0c9223196},{6994AD05-93EF-11D0-A3CC-00A0C9223196},Interface\n"
	"AddInterface={6994ad05-93ef-11d0-a3cc-00a0c9223196},{6994AD05-93EF-11D0-A3CC-00A0C9223196},Interface\n"
	"AddInterface={e5323777-f976-4f5b-9b55-b94699c46e44},{6994AD05-93EF-11D0-A3CC-00A0C9223196},Interface\n"
	"[Interface]\n"
	"AddReg=InterfaceReg\n"
	"[InterfaceReg]\n"
	"HKR,,CLSID,,\"{17cca71b-ecd7-11d0-b908-00a0c9223196}\"\n"
	"HKR,,FriendlyName,,%DeviceName%\n"
	"[Install.NT.Services]\n"
	"AddService=" DRIVER ",2,Service\n"
	"[Service]\n"
	"ServiceType=1\n"
	"StartType=3\n"
	"ErrorControl=1\n"
	"ServiceBinary=%12%\\" DRIVER ".sys\n"
	"[SourceDisksNames]\n"
	"1=%DeviceName%\n"
	"[SourceDisksFiles]\n"
	DRIVER ".sys=1\n"
	"[Strings]\n"
	"Provider=\"LSW\"\n"
	"DeviceName=\"" DEVICE_NAME "\"\n";

/***********************************************************************
 * installation
 */

static HDEVINFO device_set;
static SP_DEVINFO_DATA device = { sizeof(device) };
static char inf_path[MAX_PATH];

/* a test that didn't end properly leaves it */
static void remove_old_devices(void)
{
	HDEVINFO set = SetupDiGetClassDevsA(&camera_class, NULL, NULL, 0);
	SP_DEVINFO_DATA data = { sizeof(data) };
	char id[200];
	DWORD i;

	for (i = 0; SetupDiEnumDeviceInfo(set, i, &data); i++) {
		if (!SetupDiGetDeviceRegistryPropertyA(set, &data, SPDRP_HARDWAREID, NULL, (BYTE *)id, sizeof(id), NULL) ||
		    stricmp(id, HARDWARE_ID)) continue;
		printf("removing a device that an earlier test has left\n");
		SetupDiCallClassInstaller(DIF_REMOVE, set, &data);
	}
	SetupDiDestroyDeviceInfoList(set);
}

static void add_device(void)
{
	BOOL reboot = 2;

	device_set = SetupDiCreateDeviceInfoList(&camera_class, NULL);
	CHECK(device_set != INVALID_HANDLE_VALUE);
	CHECK(SetupDiCreateDeviceInfoA(device_set, "LswTestCamera", &camera_class, NULL, NULL, DICD_GENERATE_ID, &device));
	CHECK(SetupDiSetDeviceRegistryPropertyA(device_set, &device, SPDRP_HARDWAREID, (BYTE *)HARDWARE_ID "\0",
						sizeof(HARDWARE_ID "\0")));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, device_set, &device));
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, HARDWARE_ID, inf_path, INSTALLFLAG_FORCE, &reboot));
	CHECK(!reboot);
}

static void install(int bits)
{
	char dir[MAX_PATH], path[MAX_PATH + 20], src[MAX_PATH], *p;
	FILE *file;

	remove_old_devices();

	GetModuleFileNameA(NULL, src, sizeof(src));
	p = strrchr(src, '\\') + 1;
	sprintf(p, "testks%d.sys", bits);
	GetTempPathA(sizeof(dir), dir);
	strcat(dir, DRIVER);
	CreateDirectoryA(dir, NULL);
	sprintf(path, "%s\\" DRIVER ".sys", dir);
	CHECK(CopyFileA(src, path, FALSE), "%s", src);
	sprintf(inf_path, "%s\\" DRIVER ".inf", dir);
	if (!(file = fopen(inf_path, "w"))) return;
	fputs(inf, file);
	fclose(file);
	add_device();
}

static void remove_device(void)
{
	SC_HANDLE manager, service;
	SERVICE_STATUS status = { 0 };
	char name[MAX_PATH], *p = NULL;
	int i;

	CHECK(SetupDiCallClassInstaller(DIF_REMOVE, device_set, &device));
	SetupDiDestroyDeviceInfoList(device_set);

	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	service = OpenServiceA(manager, DRIVER, SERVICE_ALL_ACCESS);
	CHECK(service != NULL);
	ControlService(service, SERVICE_CONTROL_STOP, &status);
	for (i = 0; i < 200 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_STOPPED; i++)
		Sleep(50);
	CHECK(status.dwCurrentState == SERVICE_STOPPED, "%lu", status.dwCurrentState);
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
	if (!SetupCopyOEMInfA(inf_path, NULL, SPOST_NONE, SP_COPY_NOOVERWRITE, name, sizeof(name), NULL, &p) && p)
		SetupUninstallOEMInfA(p, SUOI_FORCEDELETE, NULL);
}

/***********************************************************************
 * requests
 */

static DWORD ks_ioctl(HANDLE file, DWORD code, void *in, DWORD in_size, void *out, DWORD out_size, DWORD *ret_size)
{
	OVERLAPPED ovl = { 0 };
	DWORD ret = 0, dummy;

	if (!ret_size) ret_size = &dummy;
	*ret_size = 0;
	ovl.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	if (!DeviceIoControl(file, code, in, in_size, out, out_size, ret_size, &ovl)) {
		ret = GetLastError();
		if (ret == ERROR_IO_PENDING) ret = GetOverlappedResult(file, &ovl, ret_size, TRUE) ? 0 : GetLastError();
	}
	CloseHandle(ovl.hEvent);
	return ret;
}

static DWORD property(HANDLE file, const GUID *set, ULONG id, ULONG flags, void *data, DWORD size, DWORD *ret_size)
{
	KSPROPERTY request = { { { *set, id, flags } } };

	return ks_ioctl(file, IOCTL_KS_PROPERTY, &request, sizeof(request), data, size, ret_size);
}

static DWORD get(HANDLE file, const GUID *set, ULONG id, void *data, DWORD size)
{
	DWORD ret_size, ret = property(file, set, id, KSPROPERTY_TYPE_GET, data, size, &ret_size);

	if (!ret && ret_size != size) return 100000 + ret_size;
	return ret;
}

static DWORD set(HANDLE file, const GUID *set, ULONG id, void *data, DWORD size)
{
	return property(file, set, id, KSPROPERTY_TYPE_SET, data, size, NULL);
}

static DWORD pin_property(HANDLE filter, ULONG id, ULONG pin, void *data, DWORD size, DWORD *ret_size)
{
	KSP_PIN request;

	memset(&request, 0, sizeof(request));
	request.Property.Set = KSPROPSETID_Pin;
	request.Property.Id = id;
	request.Property.Flags = KSPROPERTY_TYPE_GET;
	request.PinId = pin;
	return ks_ioctl(filter, IOCTL_KS_PROPERTY, &request, sizeof(request), data, size, ret_size);
}

static struct test_stats get_stats(HANDLE filter)
{
	struct test_stats stats;
	DWORD ret;

	memset(&stats, 0xcc, sizeof(stats));
	ret = get(filter, &test_set, TEST_STATS, &stats, sizeof(stats));
	CHECK(!ret, "%lu", ret);
	return stats;
}

static void set_mode(HANDLE filter, LONG mode)
{
	DWORD ret = set(filter, &test_set, TEST_MODE, &mode, sizeof(mode));
	CHECK(!ret, "%lu", ret);
}

static BOOL find_interface(const GUID *category, char *path)
{
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	char buffer[1000];
	SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail = (void *)buffer;
	BOOL ret = FALSE;
	HDEVINFO set;
	DWORD i;

	set = SetupDiGetClassDevsA(category, NULL, NULL, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
	for (i = 0; !ret && SetupDiEnumDeviceInterfaces(set, NULL, category, i, &iface); i++) {
		detail->cbSize = sizeof(*detail);
		if (!SetupDiGetDeviceInterfaceDetailA(set, &iface, detail, sizeof(buffer), NULL, NULL)) continue;
		strlwr(detail->DevicePath);
		if (!strstr(detail->DevicePath, "#lswtestcamera#")) continue;
		strcpy(path, detail->DevicePath);
		ret = TRUE;
	}
	SetupDiDestroyDeviceInfoList(set);
	return ret;
}

static HANDLE open_filter(const GUID *category)
{
	char path[1000] = "";
	HANDLE ret;

	CHECK(find_interface(category, path));
	ret = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
	CHECK(ret != INVALID_HANDLE_VALUE, "%s: %lu", path, GetLastError());
	if (ret == INVALID_HANDLE_VALUE) exit(finish("ks"));	/* nothing goes without it */
	return ret;
}

/***********************************************************************
 * the filter
 */

static void test_filter(void)
{
	HANDLE filter = open_filter(&category_capture);
	struct test_result result = { 0 };
	KSPIN_DATAFLOW flow = 0;
	KSPIN_COMMUNICATION communication = 0;
	KSPIN_CINSTANCES instances;
	KSCOMPONENTID id;
	struct {
		KSMULTIPLE_ITEM item;
		BYTE data[2000];
	} list;
	struct {
		KSP_NODE node;
	} node;
	struct {
		KSMETHOD method;
		LONG numbers[2];
	} add;
	const KS_DATARANGE_VIDEO *video;
	const KSIDENTIFIER *identifier;
	const GUID *guids;
	KSPROPERTY_DESCRIPTION description;
	DWORD ret, size;
	LONG value;
	ULONG access;
	GUID guid;

	/* pins */
	value = 0;
	ret = get(filter, &KSPROPSETID_Pin, KSPROPERTY_PIN_CTYPES, &value, sizeof(value));
	CHECK(!ret && value == 1, "%lu %ld", ret, value);
	ret = pin_property(filter, KSPROPERTY_PIN_DATAFLOW, 0, &flow, sizeof(flow), NULL);
	CHECK(!ret && flow == KSPIN_DATAFLOW_OUT, "%lu %d", ret, flow);
	ret = pin_property(filter, KSPROPERTY_PIN_DATAFLOW, 1, &flow, sizeof(flow), NULL);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%lu", ret);
	ret = pin_property(filter, KSPROPERTY_PIN_COMMUNICATION, 0, &communication, sizeof(communication), NULL);
	CHECK(!ret && communication == KSPIN_COMMUNICATION_BOTH, "%lu %d", ret, communication);
	ret = pin_property(filter, KSPROPERTY_PIN_CATEGORY, 0, &guid, sizeof(guid), &size);
	CHECK(!ret && size == sizeof(guid) && IsEqualGUID(&guid, &PINNAME_VIDEO_CAPTURE), "%lu", ret);
	ret = pin_property(filter, KSPROPERTY_PIN_CINSTANCES, 0, &instances, sizeof(instances), NULL);
	CHECK(!ret && instances.PossibleCount == 1 && !instances.CurrentCount, "%lu %lu %lu", ret, instances.PossibleCount,
	      instances.CurrentCount);
	ret = pin_property(filter, KSPROPERTY_PIN_NECESSARYINSTANCES, 0, &value, sizeof(value), NULL);
	CHECK(!ret && value == 1, "%lu %ld", ret, value);

	/* lists tell their sizes first */
	ret = pin_property(filter, KSPROPERTY_PIN_DATARANGES, 0, NULL, 0, &size);
	CHECK(ret == ERROR_MORE_DATA && size == sizeof(KSMULTIPLE_ITEM) + 3 * sizeof(KS_DATARANGE_VIDEO), "%lu %lu", ret, size);
	memset(&list, 0, sizeof(list));
	ret = pin_property(filter, KSPROPERTY_PIN_DATARANGES, 0, &list.item, sizeof(list.item), &size);
	CHECK(!ret && list.item.Size == sizeof(KSMULTIPLE_ITEM) + 3 * sizeof(KS_DATARANGE_VIDEO) && list.item.Count == 3,
	      "%lu %lu %lu", ret, size, list.item.Count);
	ret = pin_property(filter, KSPROPERTY_PIN_DATARANGES, 0, &list, sizeof(list), &size);
	CHECK(!ret && size == list.item.Size && list.item.Count == 3, "%lu %lu %lu %lu", ret, size, list.item.Size, list.item.Count);
	video = (const KS_DATARANGE_VIDEO *)list.data;
	CHECK(sizeof(*video) % 8 == 0, "%u", (int)sizeof(*video));
	CHECK(IsEqualGUID(&video[0].DataRange.SubFormat, &rgb24) && IsEqualGUID(&video[1].DataRange.SubFormat, &yuy2) &&
	      IsEqualGUID(&video[2].DataRange.SubFormat, &nv12));
	CHECK(video[1].ConfigCaps.MaxOutputSize.cx == MAX_WIDTH && video[1].VideoInfoHeader.bmiHeader.biBitCount == 16);

	/* those that all the pins have if they don't say anything else */
	ret = pin_property(filter, KSPROPERTY_PIN_INTERFACES, 0, &list, sizeof(list), &size);
	identifier = (const KSIDENTIFIER *)list.data;
	CHECK(!ret && list.item.Count == 1 && IsEqualGUID(&identifier->Set, &KSINTERFACESETID_Standard) &&
	      identifier->Id == KSINTERFACE_STANDARD_STREAMING, "%lu %lu", ret, list.item.Count);
	ret = pin_property(filter, KSPROPERTY_PIN_MEDIUMS, 0, &list, sizeof(list), &size);
	CHECK(!ret && list.item.Count == 1 && IsEqualGUID(&identifier->Set, &KSMEDIUMSETID_Standard) &&
	      identifier->Id == KSMEDIUM_TYPE_ANYINSTANCE, "%lu %lu", ret, list.item.Count);

	/* topology */
	ret = property(filter, &topology_set, KSPROPERTY_TOPOLOGY_CATEGORIES, KSPROPERTY_TYPE_GET, &list, sizeof(list), &size);
	guids = (const GUID *)list.data;
	CHECK(!ret && list.item.Count == 3 && size == sizeof(KSMULTIPLE_ITEM) + 3 * sizeof(GUID), "%lu %lu", ret, list.item.Count);
	CHECK(IsEqualGUID(&guids[0], &category_video) && IsEqualGUID(&guids[1], &category_capture) &&
	      IsEqualGUID(&guids[2], &category_camera));
	ret = property(filter, &topology_set, KSPROPERTY_TOPOLOGY_NODES, KSPROPERTY_TYPE_GET, &list, sizeof(list), &size);
	CHECK(!ret && list.item.Count == 1, "%lu %lu", ret, list.item.Count);
	ret = get(filter, &KSPROPSETID_General, KSPROPERTY_GENERAL_COMPONENTID, &id, sizeof(id));
	CHECK(!ret && IsEqualGUID(&id.Manufacturer, &component) && id.Version == 3 && id.Revision == 4, "%lu", ret);

	/* properties of the driver, and what there is not */
	set_mode(filter, MODE_TIMEOUT);
	value = 100;
	ret = get(filter, &test_set, TEST_MODE, &value, sizeof(value));
	CHECK(!ret && value == MODE_TIMEOUT, "%lu %ld", ret, value);
	value = 100;
	ret = set(filter, &test_set, TEST_MODE, &value, sizeof(value));
	CHECK(ret == ERROR_INVALID_PARAMETER, "%lu", ret);
	ret = property(filter, &test_set, TEST_MODE, KSPROPERTY_TYPE_GET, &value, 2, &size);
	CHECK(ret == ERROR_INSUFFICIENT_BUFFER, "%lu", ret);
	ret = property(filter, &test_set, TEST_MODE, KSPROPERTY_TYPE_GET, NULL, 0, &size);
	CHECK(ret == ERROR_MORE_DATA && size == sizeof(LONG), "%lu %lu", ret, size);
	ret = set(filter, &test_set, TEST_STATS, &value, sizeof(value));
	CHECK(ret == ERROR_NOT_FOUND, "%lu", ret);
	ret = get(filter, &test_set, 1000, &value, sizeof(value));
	CHECK(ret == ERROR_NOT_FOUND, "%lu", ret);
	ret = get(filter, &bytes_type, 0, &value, sizeof(value));
	CHECK(ret == ERROR_SET_NOT_FOUND, "%lu", ret);
	ret = property(filter, &test_set, 0, KSPROPERTY_TYPE_SETSUPPORT, NULL, 0, NULL);
	CHECK(!ret, "%lu", ret);
	ret = property(filter, &bytes_type, 0, KSPROPERTY_TYPE_SETSUPPORT, NULL, 0, NULL);
	CHECK(ret == ERROR_SET_NOT_FOUND, "%lu", ret);
	access = 0;
	ret = property(filter, &test_set, TEST_MODE, KSPROPERTY_TYPE_BASICSUPPORT, &access, sizeof(access), &size);
	CHECK(!ret && access == (KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET), "%lu %#lx", ret, access);
	ret = property(filter, &test_set, TEST_STATS, KSPROPERTY_TYPE_BASICSUPPORT, &description, sizeof(description), &size);
	CHECK(!ret && size == sizeof(description) && description.AccessFlags == KSPROPERTY_TYPE_GET &&
	      description.DescriptionSize == sizeof(description), "%lu %lu %#lx", ret, size, description.AccessFlags);

	/* a property of a node */
	memset(&node, 0, sizeof(node));
	node.node.Property.Set = test_set;
	node.node.Property.Id = TEST_NODE;
	node.node.Property.Flags = KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_TOPOLOGY;
	value = 77;
	ret = ks_ioctl(filter, IOCTL_KS_PROPERTY, &node, sizeof(node), &value, sizeof(value), NULL);
	CHECK(!ret, "%lu", ret);
	node.node.Property.Flags = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_TOPOLOGY;
	value = 0;
	ret = ks_ioctl(filter, IOCTL_KS_PROPERTY, &node, sizeof(node), &value, sizeof(value), NULL);
	CHECK(!ret && value == 77, "%lu %ld", ret, value);
	node.node.NodeId = 1;
	ret = ks_ioctl(filter, IOCTL_KS_PROPERTY, &node, sizeof(node), &value, sizeof(value), NULL);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%lu", ret);
	ret = get(filter, &test_set, TEST_NODE, &value, sizeof(value));
	CHECK(ret == ERROR_NOT_FOUND, "%lu", ret);

	/* a method */
	memset(&add, 0, sizeof(add));
	add.method.Set = test_set;
	add.method.Id = TEST_ADD;
	add.method.Flags = KSMETHOD_TYPE_SEND;
	add.numbers[0] = 20;
	add.numbers[1] = 22;
	value = 0;
	ret = ks_ioctl(filter, IOCTL_KS_METHOD, &add, sizeof(add), &value, sizeof(value), &size);
	CHECK(!ret && value == 42 && size == sizeof(value), "%lu %ld", ret, value);
	ret = ks_ioctl(filter, IOCTL_KS_METHOD, &add, sizeof(add.method), &value, sizeof(value), &size);
	CHECK(ret == ERROR_INVALID_USER_BUFFER, "%lu", ret);

	/* and what only the driver sees */
	ret = get(filter, &test_set, TEST_SELFTEST, &result, sizeof(result));
	CHECK(!ret && result.checks > 40 && !result.failures, "%lu: %ld checks, %ld failures, %s", ret, result.checks,
	      result.failures, result.failure);
	/* this file has got a pin factory and a node more by that, but others haven't */
	ret = get(filter, &KSPROPSETID_Pin, KSPROPERTY_PIN_CTYPES, &value, sizeof(value));
	CHECK(!ret && value == 2, "%lu %ld", ret, value);
	CloseHandle(filter);
	filter = open_filter(&category_camera);
	ret = get(filter, &KSPROPSETID_Pin, KSPROPERTY_PIN_CTYPES, &value, sizeof(value));
	CHECK(!ret && value == 1, "%lu %ld", ret, value);
	CHECK(get_stats(filter).filters == 1);
	CloseHandle(filter);
}

/***********************************************************************
 * the pin
 */

struct request {
	KSPIN_CONNECT connect;
	KS_DATAFORMAT_VIDEOINFOHEADER video;
};

static void init_video(KS_DATAFORMAT_VIDEOINFOHEADER *video, const GUID *type, int width, int height)
{
	KS_BITMAPINFOHEADER *bitmap = &video->VideoInfoHeader.bmiHeader;

	memset(video, 0, sizeof(*video));
	bitmap->biSize = sizeof(*bitmap);
	bitmap->biWidth = width;
	bitmap->biHeight = height;
	bitmap->biPlanes = 1;
	if (IsEqualGUID(type, &rgb24)) bitmap->biBitCount = 24;
	else {
		bitmap->biBitCount = IsEqualGUID(type, &yuy2) ? 16 : 12;
		bitmap->biCompression = type->Data1;
	}
	bitmap->biSizeImage = width * height * bitmap->biBitCount / 8;
	video->VideoInfoHeader.AvgTimePerFrame = FRAME_TIME;
	video->DataFormat.FormatSize = sizeof(*video);
	video->DataFormat.SampleSize = bitmap->biSizeImage;
	video->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_VIDEO;
	video->DataFormat.SubFormat = *type;
	video->DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_VIDEOINFO;
}

static void init_connect(KSPIN_CONNECT *connect, ULONG pin)
{
	memset(connect, 0, sizeof(*connect));
	connect->Interface.Set = KSINTERFACESETID_Standard;
	connect->Interface.Id = KSINTERFACE_STANDARD_STREAMING;
	connect->Medium.Set = KSMEDIUMSETID_Standard;
	connect->Medium.Id = KSMEDIUM_TYPE_ANYINSTANCE;
	connect->PinId = pin;
	connect->Priority.PriorityClass = KSPRIORITY_NORMAL;
	connect->Priority.PrioritySubClass = 1;
}

static DWORD create_pin(HANDLE filter, const GUID *type, int width, int height, HANDLE *pin)
{
	struct request request;

	init_connect(&request.connect, 0);
	init_video(&request.video, type, width, height);
	*pin = NULL;
	return KsCreatePin(filter, &request.connect, GENERIC_READ, pin);
}

static DWORD set_state(HANDLE pin, KSSTATE state)
{
	return set(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_STATE, &state, sizeof(state));
}

static KSSTATE get_state(HANDLE pin)
{
	KSSTATE state = -1;

	get(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_STATE, &state, sizeof(state));
	return state;
}

/* a request for one picture */
struct frame {
	struct {
		KSSTREAM_HEADER header;
		KS_FRAME_INFO info;
	} header;
	OVERLAPPED ovl;
	BYTE *data;
	DWORD size;
	BOOL pending;
};

static void init_frame(struct frame *frame, DWORD size)
{
	memset(frame, 0, sizeof(*frame));
	frame->ovl.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	frame->data = VirtualAlloc(NULL, size, MEM_COMMIT, PAGE_READWRITE);
	frame->size = size;
}

static void free_frame(struct frame *frame)
{
	CloseHandle(frame->ovl.hEvent);
	VirtualFree(frame->data, 0, MEM_RELEASE);
}

static DWORD queue_frame(HANDLE pin, struct frame *frame)
{
	DWORD ret;

	memset(&frame->header, 0, sizeof(frame->header));
	frame->header.header.Size = sizeof(frame->header);
	frame->header.header.PresentationTime.Numerator = frame->header.header.PresentationTime.Denominator = 1;
	frame->header.header.FrameExtent = frame->size;
	frame->header.header.Data = frame->data;
	frame->header.info.ExtendedHeaderSize = sizeof(frame->header.info);
	memset(frame->data, 0xcc, frame->size);
	ResetEvent(frame->ovl.hEvent);
	if (DeviceIoControl(pin, IOCTL_KS_READ_STREAM, NULL, 0, &frame->header, sizeof(frame->header), NULL, &frame->ovl))
		ret = ERROR_IO_PENDING;
	else ret = GetLastError();
	frame->pending = ret == ERROR_IO_PENDING;
	return ret;
}

static DWORD wait_frame(HANDLE pin, struct frame *frame, DWORD timeout)
{
	DWORD size;

	if (!frame->pending) return ERROR_INVALID_HANDLE;
	if (WaitForSingleObject(frame->ovl.hEvent, timeout)) return WAIT_TIMEOUT;
	frame->pending = FALSE;
	return GetOverlappedResult(pin, &frame->ovl, &size, FALSE) ? 0 : GetLastError();
}

/* returns the number of the picture, or -1 */
static LONG check_picture(const struct frame *frame, DWORD size)
{
	const BYTE *data = frame->data;
	DWORD i;
	LONG n = *(LONG *)data;

	if (frame->header.header.DataUsed != size) return -1;
	for (i = 4; i < size; i++) if (data[i] != PICTURE_BYTE(n, i)) return -1;
	if (frame->header.info.PictureNumber != n) return -1;
	return n;
}

static const struct {
	const GUID *type;
	const char *name;
	int width, height, bits;
} formats[] = {
	{ &rgb24, "RGB24", 320, 240, 24 },
	{ &yuy2, "YUY2", 640, 480, 16 },
	{ &nv12, "NV12", 160, 96, 12 },
};

static void test_connect(void)
{
	HANDLE filter = open_filter(&category_capture), pin, pin2;
	KSPIN_CINSTANCES instances;
	KS_DATAFORMAT_VIDEOINFOHEADER video, video2;
	KSALLOCATOR_FRAMING framing;
	struct request request;
	struct {
		KSP_PIN pin;
		KSMULTIPLE_ITEM item;
		KS_DATARANGE_VIDEO range;
	} intersect;
	struct {
		KSMULTIPLE_ITEM item;
		BYTE data[2000];
	} list;
	DWORD ret, size;
	GUID guid;
	int i;

	for (i = 0; i < 3; i++) {
		ret = create_pin(filter, formats[i].type, formats[i].width, formats[i].height, &pin);
		CHECK(!ret && pin, "%s: %lu", formats[i].name, ret);
		if (ret) continue;
		ret = pin_property(filter, KSPROPERTY_PIN_CINSTANCES, 0, &instances, sizeof(instances), NULL);
		CHECK(!ret && instances.PossibleCount == 1 && instances.CurrentCount == 1, "%lu %lu", ret, instances.CurrentCount);
		/* there is only one */
		ret = create_pin(filter, formats[i].type, formats[i].width, formats[i].height, &pin2);
		CHECK(ret, "%lu", ret);
		CHECK(get_state(pin) == KSSTATE_STOP);

		init_video(&video2, formats[i].type, formats[i].width, formats[i].height);
		ret = property(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_DATAFORMAT, KSPROPERTY_TYPE_GET, NULL, 0, &size);
		CHECK(ret == ERROR_MORE_DATA && size == sizeof(video), "%lu %lu", ret, size);
		ret = get(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_DATAFORMAT, &video, sizeof(video));
		CHECK(!ret && !memcmp(&video, &video2, sizeof(video)), "%lu", ret);
		memset(&framing, 0, sizeof(framing));
		ret = get(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_ALLOCATORFRAMING, &framing, sizeof(framing));
		CHECK(!ret && framing.Frames == 3 && framing.FrameSize == video.DataFormat.SampleSize, "%lu %lu %lu", ret, framing.Frames,
		      framing.FrameSize);
		CloseHandle(pin);
	}
	ret = pin_property(filter, KSPROPERTY_PIN_CINSTANCES, 0, &instances, sizeof(instances), NULL);
	CHECK(!ret && !instances.CurrentCount, "%lu", instances.CurrentCount);
	CHECK(get_stats(filter).pins == 0);

	/* formats that it doesn't have */
	ret = create_pin(filter, &rgb24, 321, 240, &pin);
	CHECK(ret == ERROR_NO_MATCH, "%lu", ret);
	ret = create_pin(filter, &rgb24, MAX_WIDTH + STEP, 240, &pin);
	CHECK(ret == ERROR_NO_MATCH, "%lu", ret);
	ret = create_pin(filter, &rgb32, 320, 240, &pin);
	CHECK(ret == ERROR_NO_MATCH, "%lu", ret);
	init_connect(&request.connect, 1);
	init_video(&request.video, &rgb24, 320, 240);
	ret = KsCreatePin(filter, &request.connect, GENERIC_READ, &pin);
	CHECK(ret, "%lu", ret);
	init_connect(&request.connect, 0);
	request.connect.Interface.Id = KSINTERFACE_STANDARD_LOOPED_STREAMING;
	ret = KsCreatePin(filter, &request.connect, GENERIC_READ, &pin);
	CHECK(ret == ERROR_NO_MATCH, "%lu", ret);
	init_connect(&request.connect, 0);
	request.video.DataFormat.FormatSize = sizeof(KSDATAFORMAT) - 1;
	ret = KsCreatePin(filter, &request.connect, GENERIC_READ, &pin);
	CHECK(ret, "%lu", ret);

	/* which format there is for a range */
	pin_property(filter, KSPROPERTY_PIN_DATARANGES, 0, &list, sizeof(list), &size);
	memset(&intersect, 0, sizeof(intersect));
	intersect.pin.Property.Set = KSPROPSETID_Pin;
	intersect.pin.Property.Id = KSPROPERTY_PIN_DATAINTERSECTION;
	intersect.pin.Property.Flags = KSPROPERTY_TYPE_GET;
	intersect.item.Size = sizeof(intersect.item) + sizeof(intersect.range);
	intersect.item.Count = 1;
	memcpy(&intersect.range, list.data + sizeof(KS_DATARANGE_VIDEO), sizeof(intersect.range));
	intersect.range.VideoInfoHeader.bmiHeader.biWidth = 320;
	intersect.range.VideoInfoHeader.bmiHeader.biHeight = 240;
	ret = ks_ioctl(filter, IOCTL_KS_PROPERTY, &intersect, sizeof(intersect), NULL, 0, &size);
	CHECK(ret == ERROR_MORE_DATA && size == sizeof(video), "%lu %lu", ret, size);
	ret = ks_ioctl(filter, IOCTL_KS_PROPERTY, &intersect, sizeof(intersect), &video, sizeof(video), &size);
	CHECK(!ret && size == sizeof(video) && IsEqualGUID(&video.DataFormat.SubFormat, &yuy2) &&
	      video.VideoInfoHeader.bmiHeader.biSizeImage == 320 * 240 * 2, "%lu %lu", ret, video.VideoInfoHeader.bmiHeader.biSizeImage);
	guid = intersect.range.DataRange.SubFormat = rgb32;
	ret = ks_ioctl(filter, IOCTL_KS_PROPERTY, &intersect, sizeof(intersect), &video, sizeof(video), &size);
	CHECK(ret == ERROR_NO_MATCH, "%lu", ret);
	(void)guid;
	CloseHandle(filter);
}

/***********************************************************************
 * pictures
 */

#define FRAMES 4

/* takes COUNT pictures, all of which have to be right, and usually one after the other */
static void take_pictures(HANDLE pin, struct frame *frames, int *next, DWORD size, int count, BOOL ordered, const char *name)
{
	LONG number, last = -1;
	DWORD ret;
	int i;

	for (i = 0; i < count; i++) {
		struct frame *frame = &frames[*next];
		ret = wait_frame(pin, frame, 10000);
		CHECK(!ret, "%s: picture %d: %lu", name, i, ret);
		if (ret) return;
		number = check_picture(frame, size);
		CHECK(number >= 0, "%s: picture %d is wrong: %lu bytes, numbers %ld and %ld", name, i, frame->header.header.DataUsed,
		      *(LONG *)frame->data, (LONG)frame->header.info.PictureNumber);
		CHECK(ordered ? number > last : number != last, "%s: picture %d: %ld after %ld", name, i, number, last);
		last = number;
		ret = queue_frame(pin, frame);
		CHECK(ret == ERROR_IO_PENDING, "%s: %lu", name, ret);
		*next = (*next + 1) % FRAMES;
	}
}

static void test_stream(HANDLE filter, int format, int mode, const char *mode_name)
{
	struct test_stats before = get_stats(filter), stats;
	struct frame frames[FRAMES];
	int i, next = 0, pending;
	char name[40];
	DWORD ret, size;
	HANDLE pin;

	sprintf(name, "%s, %s", formats[format].name, mode_name);
	set_mode(filter, mode);
	ret = create_pin(filter, formats[format].type, formats[format].width, formats[format].height, &pin);
	CHECK(!ret, "%s: %lu", name, ret);
	if (ret) return;
	size = formats[format].width * formats[format].height * (format == 0 ? 24 : format == 1 ? 16 : 12) / 8;
	for (i = 0; i < FRAMES; i++) init_frame(&frames[i], size);

	/* not in this state */
	ret = queue_frame(pin, &frames[0]);
	if (ret == ERROR_IO_PENDING) ret = wait_frame(pin, &frames[0], 5000);
	CHECK(ret == ERROR_BAD_COMMAND, "%s: %lu", name, ret);

	ret = set_state(pin, KSSTATE_ACQUIRE);
	CHECK(!ret, "%s: %lu", name, ret);
	ret = set_state(pin, KSSTATE_PAUSE);
	CHECK(!ret, "%s: %lu", name, ret);
	CHECK(get_state(pin) == KSSTATE_PAUSE);
	for (i = 0; i < FRAMES; i++) {
		ret = queue_frame(pin, &frames[i]);
		CHECK(ret == ERROR_IO_PENDING, "%s: %lu", name, ret);
	}
	CHECK(wait_frame(pin, &frames[0], 100) == WAIT_TIMEOUT);

	ret = set_state(pin, KSSTATE_RUN);
	CHECK(!ret, "%s: %lu", name, ret);
	take_pictures(pin, frames, &next, size, 20, TRUE, name);
	CHECK(frames[next].header.info.ExtendedHeaderSize == sizeof(KS_FRAME_INFO));

	/* nothing arrives during a pause */
	ret = set_state(pin, KSSTATE_PAUSE);
	CHECK(!ret, "%s: %lu", name, ret);
	for (i = 0; i < FRAMES; i++)
		if (frames[next].pending && !wait_frame(pin, &frames[next], 0)) {
			CHECK(queue_frame(pin, &frames[next]) == ERROR_IO_PENDING);
			next = (next + 1) % FRAMES;
		}
	CHECK(wait_frame(pin, &frames[next], 200) == WAIT_TIMEOUT, "%s", name);
	ret = set_state(pin, KSSTATE_RUN);
	CHECK(!ret, "%s: %lu", name, ret);
	/* the timeouts of those that were waiting expire in any order */
	take_pictures(pin, frames, &next, size, 10, mode != MODE_TIMEOUT, name);

	/* on a slow machine, all of them may have a picture by now */
	ret = set_state(pin, KSSTATE_PAUSE);
	CHECK(!ret, "%s: %lu", name, ret);
	for (i = 0; i < FRAMES; i++)
		if (!frames[i].pending || !wait_frame(pin, &frames[i], 0)) CHECK(queue_frame(pin, &frames[i]) == ERROR_IO_PENDING);

	/* all the requests end with it */
	ret = set_state(pin, KSSTATE_STOP);
	CHECK(!ret, "%s: %lu", name, ret);
	CHECK(get_state(pin) == KSSTATE_STOP);
	for (i = pending = 0; i < FRAMES; i++) {
		if (!frames[i].pending) continue;
		ret = wait_frame(pin, &frames[i], 5000);
		CHECK(ret == ERROR_OPERATION_ABORTED || !ret, "%s: %lu", name, ret);
		if (ret || !frames[i].header.header.DataUsed) pending++;
	}
	CHECK(pending, "%s", name);
	stats = get_stats(filter);
	CHECK(stats.clones == 0, "%s: %ld", name, stats.clones);
	CHECK(stats.starts == before.starts + 2 && stats.stops == before.stops + 1, "%s: %ld %ld", name,
	      stats.starts - before.starts, stats.stops - before.stops);

	/* once more, directly */
	ret = set_state(pin, KSSTATE_RUN);
	CHECK(!ret, "%s: %lu", name, ret);
	CHECK(get_state(pin) == KSSTATE_RUN);
	for (i = 0; i < FRAMES; i++) CHECK(queue_frame(pin, &frames[i]) == ERROR_IO_PENDING);
	next = 0;
	take_pictures(pin, frames, &next, size, 5, TRUE, name);
	/* and closed while it runs; the requests don't outlive it */
	CancelIo(pin);
	CloseHandle(pin);
	for (i = 0; i < FRAMES; i++) if (frames[i].pending) CHECK(!WaitForSingleObject(frames[i].ovl.hEvent, 5000), "%s", name);
	stats = get_stats(filter);
	for (i = 0; i < 100 && stats.pins; i++) {
		Sleep(20);
		stats = get_stats(filter);
	}
	CHECK(!stats.pins && !stats.clones && stats.starts == before.starts + 3 && stats.stops == before.stops + 2,
	      "%s: %ld %ld %ld %ld", name, stats.pins, stats.clones, stats.starts - before.starts, stats.stops - before.stops);
	for (i = 0; i < FRAMES; i++) free_frame(&frames[i]);
}

static void test_streams(void)
{
	HANDLE filter = open_filter(&category_capture);

	test_stream(filter, 0, MODE_TIMEOUT, "timeouts");
	test_stream(filter, 1, MODE_TIMEOUT, "timeouts");
	test_stream(filter, 2, MODE_TIMEOUT, "timeouts");
	test_stream(filter, 0, MODE_LOCKED, "locked clones");
	test_stream(filter, 1, MODE_LEADING, "leading edge");
	CloseHandle(filter);
}

static void test_cancel(void)
{
	HANDLE filter = open_filter(&category_capture), pin;
	struct test_stats before = get_stats(filter), stats;
	struct frame frames[FRAMES];
	DWORD ret, size = 320 * 240 * 3;
	int i;

	/* clones that the driver never finishes */
	set_mode(filter, MODE_NEVER);
	ret = create_pin(filter, &rgb24, 320, 240, &pin);
	CHECK(!ret, "%lu", ret);
	for (i = 0; i < FRAMES; i++) init_frame(&frames[i], size);
	CHECK(!set_state(pin, KSSTATE_RUN));
	for (i = 0; i < FRAMES; i++) CHECK(queue_frame(pin, &frames[i]) == ERROR_IO_PENDING);
	CHECK(wait_frame(pin, &frames[0], 100) == WAIT_TIMEOUT);
	stats = get_stats(filter);
	CHECK(stats.clones == FRAMES, "%ld", stats.clones);
	CHECK(CancelIoEx(pin, &frames[1].ovl), "%lu", GetLastError());
	ret = wait_frame(pin, &frames[1], 5000);
	CHECK(ret == ERROR_OPERATION_ABORTED, "%lu", ret);
	stats = get_stats(filter);
	CHECK(stats.clones == FRAMES - 1 && stats.cancelled == before.cancelled + 1, "%ld %ld", stats.clones,
	      stats.cancelled - before.cancelled);
	CHECK(wait_frame(pin, &frames[0], 0) == WAIT_TIMEOUT && wait_frame(pin, &frames[2], 0) == WAIT_TIMEOUT);
	CHECK(CancelIo(pin), "%lu", GetLastError());
	for (i = 0; i < FRAMES; i++) {
		if (i == 1) continue;
		ret = wait_frame(pin, &frames[i], 5000);
		CHECK(ret == ERROR_OPERATION_ABORTED, "%lu", ret);
	}
	stats = get_stats(filter);
	CHECK(!stats.clones && stats.cancelled == before.cancelled + FRAMES, "%ld %ld", stats.clones,
	      stats.cancelled - before.cancelled);
	CloseHandle(pin);

	/* the queue, when the driver isn't interested yet */
	set_mode(filter, MODE_TIMEOUT);
	ret = create_pin(filter, &rgb24, 320, 240, &pin);
	CHECK(!ret, "%lu", ret);
	CHECK(!set_state(pin, KSSTATE_PAUSE));
	for (i = 0; i < FRAMES; i++) CHECK(queue_frame(pin, &frames[i]) == ERROR_IO_PENDING);
	CHECK(CancelIoEx(pin, &frames[0].ovl), "%lu", GetLastError());
	CHECK(CancelIoEx(pin, &frames[2].ovl), "%lu", GetLastError());
	for (i = 0; i < 4; i += 2) {
		ret = wait_frame(pin, &frames[i], 5000);
		CHECK(ret == ERROR_OPERATION_ABORTED, "%lu", ret);
	}
	CHECK(!set_state(pin, KSSTATE_RUN));
	for (i = 1; i < 4; i += 2) {
		ret = wait_frame(pin, &frames[i], 5000);
		CHECK(!ret && check_picture(&frames[i], size) >= 0, "%lu", ret);
	}
	CloseHandle(pin);
	for (i = 0; i < FRAMES; i++) free_frame(&frames[i]);
	CloseHandle(filter);
}

static void test_formats(void)
{
	HANDLE filter = open_filter(&category_capture), pin;
	KS_DATAFORMAT_VIDEOINFOHEADER video, current;
	KSALLOCATOR_FRAMING framing;
	struct frame frame;
	DWORD ret;

	set_mode(filter, MODE_TIMEOUT);
	ret = create_pin(filter, &rgb24, 320, 240, &pin);
	CHECK(!ret, "%lu", ret);

	init_video(&video, &yuy2, 160, 128);
	ret = set(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_PROPOSEDATAFORMAT, &video, sizeof(video));
	CHECK(!ret, "%lu", ret);
	ret = get(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_DATAFORMAT, &current, sizeof(current));
	CHECK(!ret && IsEqualGUID(&current.DataFormat.SubFormat, &rgb24), "%lu", ret);
	ret = set(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_DATAFORMAT, &video, sizeof(video));
	CHECK(!ret, "%lu", ret);
	ret = get(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_DATAFORMAT, &current, sizeof(current));
	CHECK(!ret && !memcmp(&video, &current, sizeof(video)), "%lu", ret);
	ret = get(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_ALLOCATORFRAMING, &framing, sizeof(framing));
	CHECK(!ret && framing.FrameSize == 160 * 128 * 2, "%lu %lu", ret, framing.FrameSize);
	init_video(&current, &rgb32, 160, 128);
	ret = set(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_PROPOSEDATAFORMAT, &current, sizeof(current));
	CHECK(ret == ERROR_NO_MATCH, "%lu", ret);
	init_video(&current, &yuy2, 161, 128);
	ret = set(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_DATAFORMAT, &current, sizeof(current));
	CHECK(ret == ERROR_NO_MATCH, "%lu", ret);
	ret = get(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_DATAFORMAT, &current, sizeof(current));
	CHECK(!ret && !memcmp(&video, &current, sizeof(video)), "%lu", ret);

	init_frame(&frame, 160 * 128 * 2);
	CHECK(!set_state(pin, KSSTATE_RUN));
	CHECK(queue_frame(pin, &frame) == ERROR_IO_PENDING);
	ret = wait_frame(pin, &frame, 5000);
	CHECK(!ret && check_picture(&frame, 160 * 128 * 2) >= 0, "%lu", ret);
	/* the driver doesn't want to while it runs, but afterwards */
	init_video(&current, &nv12, 320, 240);
	ret = set(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_DATAFORMAT, &current, sizeof(current));
	CHECK(ret == ERROR_BAD_COMMAND, "%lu", ret);
	CHECK(queue_frame(pin, &frame) == ERROR_IO_PENDING);
	ret = wait_frame(pin, &frame, 5000);
	CHECK(!ret && check_picture(&frame, 160 * 128 * 2) >= 0, "%lu", ret);
	CHECK(!set_state(pin, KSSTATE_STOP));
	ret = set(pin, &KSPROPSETID_Connection, KSPROPERTY_CONNECTION_DATAFORMAT, &current, sizeof(current));
	CHECK(!ret, "%lu", ret);
	free_frame(&frame);
	init_frame(&frame, 320 * 240 * 3 / 2);
	CHECK(!set_state(pin, KSSTATE_RUN));
	CHECK(queue_frame(pin, &frame) == ERROR_IO_PENDING);
	ret = wait_frame(pin, &frame, 5000);
	CHECK(!ret && check_picture(&frame, 320 * 240 * 3 / 2) >= 0, "%lu", ret);

	/* a buffer that is too small */
	free_frame(&frame);
	init_frame(&frame, 5000);
	CHECK(queue_frame(pin, &frame) == ERROR_IO_PENDING);
	ret = wait_frame(pin, &frame, 5000);
	CHECK(ret == ERROR_INSUFFICIENT_BUFFER, "%lu", ret);
	free_frame(&frame);
	CloseHandle(pin);
	CloseHandle(filter);
}

/* events and the clock of the pin */
static void test_events(void)
{
	HANDLE filter = open_filter(&category_capture), pin, clock = NULL, event;
	KSCLOCK_CREATE create = { 0 };
	KSEVENT request = { { { test_set, TEST_STOPPED, KSEVENT_TYPE_ENABLE } } };
	KSEVENTDATA data;
	struct frame frame;
	LONGLONG time, time2;
	DWORD ret;

	set_mode(filter, MODE_TIMEOUT);
	ret = create_pin(filter, &rgb24, 64, 32, &pin);
	CHECK(!ret, "%lu", ret);
	event = CreateEventA(NULL, FALSE, FALSE, NULL);
	memset(&data, 0, sizeof(data));
	data.NotificationType = KSEVENTF_EVENT_HANDLE;
	data.EventHandle.Event = event;
	ret = ks_ioctl(pin, IOCTL_KS_ENABLE_EVENT, &request, sizeof(request), &data, sizeof(data), NULL);
	CHECK(!ret, "%lu", ret);
	request.Id = 100;
	ret = ks_ioctl(pin, IOCTL_KS_ENABLE_EVENT, &request, sizeof(request), &data, sizeof(data), NULL);
	CHECK(ret == ERROR_NOT_FOUND, "%lu", ret);
	CHECK(!set_state(pin, KSSTATE_RUN));
	CHECK(WaitForSingleObject(event, 50) == WAIT_TIMEOUT);
	CHECK(!set_state(pin, KSSTATE_STOP));
	CHECK(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
	CHECK(!set_state(pin, KSSTATE_RUN));
	CHECK(!set_state(pin, KSSTATE_STOP));
	CHECK(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
	ret = ks_ioctl(pin, IOCTL_KS_DISABLE_EVENT, &data, sizeof(data), NULL, 0, NULL);
	CHECK(!ret, "%lu", ret);
	CHECK(!set_state(pin, KSSTATE_RUN));
	CHECK(!set_state(pin, KSSTATE_STOP));
	CHECK(WaitForSingleObject(event, 50) == WAIT_TIMEOUT);

	/* its own clock */
	ret = KsCreateClock(pin, &create, &clock);
	CHECK(!ret && clock, "%lu", ret);
	ret = set(pin, &KSPROPSETID_Stream, KSPROPERTY_STREAM_MASTERCLOCK, &clock, sizeof(clock));
	CHECK(!ret, "%lu", ret);
	ret = get(clock, &KSPROPSETID_Clock, KSPROPERTY_CLOCK_TIME, &time, sizeof(time));
	CHECK(!ret && !time, "%lu %ld", ret, (LONG)time);
	CHECK(!set_state(pin, KSSTATE_RUN));
	Sleep(50);
	ret = get(clock, &KSPROPSETID_Clock, KSPROPERTY_CLOCK_TIME, &time, sizeof(time));
	CHECK(!ret && time >= 300000 && time < 600000000, "%lu %ld", ret, (LONG)time);
	init_frame(&frame, 64 * 32 * 3);
	CHECK(queue_frame(pin, &frame) == ERROR_IO_PENDING);
	ret = wait_frame(pin, &frame, 5000);
	get(clock, &KSPROPSETID_Clock, KSPROPERTY_CLOCK_TIME, &time2, sizeof(time2));
	CHECK(!ret && (frame.header.header.OptionsFlags & KSSTREAM_HEADER_OPTIONSF_TIMEVALID) &&
	      frame.header.header.PresentationTime.Time >= time && frame.header.header.PresentationTime.Time <= time2 &&
	      frame.header.header.Duration == FRAME_TIME,
	      "%lu %#lx %ld", ret, frame.header.header.OptionsFlags, (LONG)frame.header.header.PresentationTime.Time);
	free_frame(&frame);
	CloseHandle(clock);
	CloseHandle(pin);
	CloseHandle(event);
	CloseHandle(filter);
}

/***********************************************************************
 * the filter that inverts
 */

static DWORD start_transfer(HANDLE pin, struct frame *frame, BOOL write, ULONG size, ULONG flags)
{
	DWORD ret;

	memset(&frame->header, 0, sizeof(frame->header));
	frame->header.header.Size = sizeof(frame->header.header);
	frame->header.header.PresentationTime.Numerator = frame->header.header.PresentationTime.Denominator = 1;
	frame->header.header.FrameExtent = size;
	frame->header.header.DataUsed = write ? size : 0;
	frame->header.header.OptionsFlags = flags;
	frame->header.header.Data = frame->data;
	ResetEvent(frame->ovl.hEvent);
	ret = DeviceIoControl(pin, write ? IOCTL_KS_WRITE_STREAM : IOCTL_KS_READ_STREAM, NULL, 0, &frame->header,
			      sizeof(frame->header.header), NULL, &frame->ovl) ? ERROR_IO_PENDING : GetLastError();
	frame->pending = ret == ERROR_IO_PENDING;
	return ret;
}

static void test_invert(void)
{
	HANDLE filter = open_filter(&invert_category), pins[2], event;
	struct {
		KSPIN_CONNECT connect;
		KSDATAFORMAT format;
	} request;
	KSEVENT eos = { { { KSEVENTSETID_Connection, KSEVENT_CONNECTION_ENDOFSTREAM, KSEVENT_TYPE_ENABLE } } };
	KSEVENTDATA data;
	struct frame in[2], out[3];
	DWORD ret;
	int i, k, wrong = 0;

	for (i = 0; i < 2; i++) {
		init_connect(&request.connect, i);
		memset(&request.format, 0, sizeof(request.format));
		request.format.FormatSize = sizeof(request.format);
		request.format.MajorFormat = KSDATAFORMAT_TYPE_STREAM;
		request.format.SubFormat = bytes_type;
		request.format.Specifier = KSDATAFORMAT_SPECIFIER_NONE;
		pins[i] = NULL;
		ret = KsCreatePin(filter, &request.connect, i ? GENERIC_READ : GENERIC_WRITE, &pins[i]);
		CHECK(!ret, "%d: %lu", i, ret);
		if (ret) return;
	}
	event = CreateEventA(NULL, FALSE, FALSE, NULL);
	memset(&data, 0, sizeof(data));
	data.NotificationType = KSEVENTF_EVENT_HANDLE;
	data.EventHandle.Event = event;
	ret = ks_ioctl(pins[0], IOCTL_KS_ENABLE_EVENT, &eos, sizeof(eos), &data, sizeof(data), NULL);
	CHECK(!ret, "%lu", ret);
	for (i = 0; i < 2; i++) CHECK(!set_state(pins[i], KSSTATE_RUN));

	/* two buffers go in, and come out in pieces of another size */
	for (i = 0; i < 2; i++) {
		init_frame(&in[i], 10000);
		for (k = 0; k < 10000; k++) in[i].data[k] = k * 3 + i;
	}
	for (i = 0; i < 3; i++) init_frame(&out[i], 8000);
	CHECK(start_transfer(pins[0], &in[0], TRUE, 10000, 0) == ERROR_IO_PENDING);
	CHECK(wait_frame(pins[0], &in[0], 50) == WAIT_TIMEOUT);
	CHECK(start_transfer(pins[1], &out[0], FALSE, 8000, 0) == ERROR_IO_PENDING);
	ret = wait_frame(pins[1], &out[0], 5000);
	CHECK(!ret && out[0].header.header.DataUsed == 8000, "%lu %lu", ret, out[0].header.header.DataUsed);
	CHECK(wait_frame(pins[0], &in[0], 50) == WAIT_TIMEOUT);
	CHECK(start_transfer(pins[1], &out[1], FALSE, 8000, 0) == ERROR_IO_PENDING);
	ret = wait_frame(pins[0], &in[0], 5000);
	CHECK(!ret, "%lu", ret);
	CHECK(start_transfer(pins[1], &out[2], FALSE, 8000, 0) == ERROR_IO_PENDING);
	CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
	CHECK(start_transfer(pins[0], &in[1], TRUE, 10000, KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) == ERROR_IO_PENDING);
	ret = wait_frame(pins[0], &in[1], 5000);
	CHECK(!ret, "%lu", ret);
	for (i = 1; i < 3; i++) {
		ret = wait_frame(pins[1], &out[i], 5000);
		CHECK(!ret, "%d: %lu", i, ret);
	}
	CHECK(out[1].header.header.DataUsed == 8000 && out[2].header.header.DataUsed == 4000, "%lu %lu",
	      out[1].header.header.DataUsed, out[2].header.header.DataUsed);
	CHECK(out[2].header.header.OptionsFlags & KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM, "%#lx", out[2].header.header.OptionsFlags);
	for (i = 0; i < 20000; i++)
		if (out[i / 8000].data[i % 8000] != (BYTE)~in[i / 10000].data[i % 10000]) wrong++;
	CHECK(!wrong, "%d", wrong);
	CHECK(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);

	/* one of the pins goes while the other one waits */
	CHECK(start_transfer(pins[1], &out[0], FALSE, 8000, 0) == ERROR_IO_PENDING);
	CloseHandle(pins[0]);
	CHECK(wait_frame(pins[1], &out[0], 50) == WAIT_TIMEOUT);
	CHECK(!set_state(pins[1], KSSTATE_STOP));
	ret = wait_frame(pins[1], &out[0], 5000);
	CHECK(ret == ERROR_OPERATION_ABORTED, "%lu", ret);
	CloseHandle(pins[1]);
	for (i = 0; i < 2; i++) free_frame(&in[i]);
	for (i = 0; i < 3; i++) free_frame(&out[i]);
	CloseHandle(event);
	CloseHandle(filter);
}

/***********************************************************************
 * accidents
 */

static HANDLE start_program(const char *arguments, BOOL other)
{
	STARTUPINFOA startup = { sizeof(startup) };
	PROCESS_INFORMATION process;
	char command[MAX_PATH + 50];

	GetModuleFileNameA(NULL, command, MAX_PATH);
	sprintf(strrchr(command, '\\') + 1, "ks%d.exe %s", other ? 32 : (int)sizeof(void *) * 8, arguments);
	if (!CreateProcessA(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &process)) {
		CHECK(0, "%s", command);
		return NULL;
	}
	CloseHandle(process.hThread);
	return process.hProcess;
}

/* a program that streams until somebody ends it */
static void stream_forever(int mode)
{
	HANDLE filter = open_filter(&category_capture), pin, event;
	struct frame frames[FRAMES];
	int i, next;

	set_mode(filter, mode);
	create_pin(filter, &rgb24, 320, 240, &pin);
	set_state(pin, KSSTATE_RUN);
	for (i = 0; i < FRAMES; i++) {
		init_frame(&frames[i], 320 * 240 * 3);
		queue_frame(pin, &frames[i]);
	}
	event = OpenEventA(EVENT_MODIFY_STATE, FALSE, "lsw test camera runs");
	for (i = next = 0; ; i++) {
		if (i == (mode == MODE_NEVER ? 0 : 10)) SetEvent(event);
		if (wait_frame(pin, &frames[next], 60000)) break;
		queue_frame(pin, &frames[next]);
		next = (next + 1) % FRAMES;
	}
}

/* the program is stopped in the middle of it */
static void kill_streams(const char *command)
{
	static const int modes[] = { MODE_TIMEOUT, MODE_NEVER, MODE_LOCKED, MODE_LEADING };
	HANDLE filter = open_filter(&category_capture), event, process, pin;
	struct test_stats stats;
	char arguments[20];
	unsigned int i;
	DWORD ret;
	int k;

	event = CreateEventA(NULL, FALSE, FALSE, "lsw test camera runs");
	for (i = 0; i < ARRAYSIZE(modes); i++) {
		sprintf(arguments, "%s %d", command, modes[i]);
		process = start_program(arguments, FALSE);
		CHECK(!WaitForSingleObject(event, 120000), "mode %d", modes[i]);
		stats = get_stats(filter);
		CHECK(stats.filters == 2 && stats.pins == 1, "mode %d: %ld %ld", modes[i], stats.filters, stats.pins);
		TerminateProcess(process, 1);
		WaitForSingleObject(process, 5000);
		CloseHandle(process);
		for (k = 0; k < 250 && (stats.filters != 1 || stats.pins || stats.clones); k++) {
			Sleep(20);
			stats = get_stats(filter);
		}
		CHECK(stats.filters == 1 && !stats.pins && !stats.clones, "mode %d: %ld %ld %ld", modes[i], stats.filters, stats.pins,
		      stats.clones);
		/* and the camera is free for others */
		ret = create_pin(filter, &rgb24, 320, 240, &pin);
		CHECK(!ret, "mode %d: %lu", modes[i], ret);
		CloseHandle(pin);
	}
	CloseHandle(event);
	CloseHandle(filter);
}

static void test_kill(void)
{
	kill_streams("stream");
}

/* the device goes while programs use it */
static void test_removal(void)
{
	static const int modes[] = { MODE_TIMEOUT, MODE_NEVER, MODE_LOCKED, MODE_LEADING };
	HANDLE filter, pin;
	struct frame frames[FRAMES];
	struct test_stats stats;
	unsigned int m;
	int i, next, ended;
	DWORD ret;
	LONG value;

	for (m = 0; m < ARRAYSIZE(modes); m++) {
		filter = open_filter(&category_capture);
		set_mode(filter, modes[m]);
		ret = create_pin(filter, &rgb24, 320, 240, &pin);
		CHECK(!ret, "%lu", ret);
		for (i = 0; i < FRAMES; i++) init_frame(&frames[i], 320 * 240 * 3);
		CHECK(!set_state(pin, KSSTATE_RUN));
		for (i = 0; i < FRAMES; i++) CHECK(queue_frame(pin, &frames[i]) == ERROR_IO_PENDING);
		next = 0;
		if (modes[m] != MODE_NEVER) take_pictures(pin, frames, &next, 320 * 240 * 3, 5, TRUE, "before the removal");

		CHECK(SetupDiCallClassInstaller(DIF_REMOVE, device_set, &device));
		SetupDiDestroyDeviceInfoList(device_set);
		for (i = ended = 0; i < FRAMES; i++) {
			if (!frames[i].pending) continue;
			ret = wait_frame(pin, &frames[i], 5000);
			CHECK(ret != WAIT_TIMEOUT, "mode %d: request %d", modes[m], i);
			if (ret) ended++;
		}
		/* in the other modes there may be pictures for all of them before the driver hears of it */
		CHECK(modes[m] != MODE_NEVER || ended == FRAMES, "%d", ended);
		/* nothing works any more */
		ret = queue_frame(pin, &frames[0]);
		if (ret == ERROR_IO_PENDING) ret = wait_frame(pin, &frames[0], 5000);
		CHECK(ret && ret != WAIT_TIMEOUT, "mode %d: %lu", modes[m], ret);
		ret = set_state(pin, KSSTATE_RUN);
		CHECK(ret, "mode %d", modes[m]);
		ret = get(filter, &KSPROPSETID_Pin, KSPROPERTY_PIN_CTYPES, &value, sizeof(value));
		CHECK(ret, "mode %d", modes[m]);
		CloseHandle(pin);
		CloseHandle(filter);
		for (i = 0; i < FRAMES; i++) free_frame(&frames[i]);

		/* and it comes back */
		add_device();
		filter = open_filter(&category_capture);
		stats = get_stats(filter);
		CHECK(stats.filters == 1 && !stats.pins && !stats.clones, "mode %d: %ld %ld %ld", modes[m], stats.filters, stats.pins,
		      stats.clones);
		CloseHandle(filter);
	}
}

/***********************************************************************
 * DirectShow, the way in which most programs get at a camera
 */

/* counts the pictures and looks at them */
struct viewer {
	ISampleGrabberCB ISampleGrabberCB_iface;
	LONG count, bad;
	LONG size;		/* that they have to have */
	LONG last;		/* number of the last one */
	double time;		/* and its time */
};

static HRESULT WINAPI viewer_QueryInterface(ISampleGrabberCB *iface, REFIID iid, void **out)
{
	*out = NULL;
	if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_ISampleGrabberCB)) return E_NOINTERFACE;
	*out = iface;
	return S_OK;
}

static ULONG WINAPI viewer_AddRef(ISampleGrabberCB *iface)
{
	(void)iface;
	return 2;
}

static ULONG WINAPI viewer_Release(ISampleGrabberCB *iface)
{
	(void)iface;
	return 1;
}

static HRESULT WINAPI viewer_SampleCB(ISampleGrabberCB *iface, double time, IMediaSample *sample)
{
	(void)iface; (void)time; (void)sample;
	return E_NOTIMPL;
}

static HRESULT WINAPI viewer_BufferCB(ISampleGrabberCB *iface, double time, BYTE *data, LONG size)
{
	struct viewer *viewer = (struct viewer *)iface;
	LONG number = *(LONG *)data, i;

	for (i = 4; i < size; i++) if (data[i] != PICTURE_BYTE(number, i)) break;
	if (i != size || size != viewer->size || number <= viewer->last || time <= viewer->time) {
		InterlockedIncrement(&viewer->bad);
		printf("     picture %ld after %ld, %f after %f, %ld bytes of %ld, wrong at %ld\n", number, viewer->last, time, viewer->time,
		       size, viewer->size, i);
	}
	viewer->last = number;
	viewer->time = time;
	InterlockedIncrement(&viewer->count);
	return S_OK;
}

static ISampleGrabberCBVtbl viewer_vtbl = {
	viewer_QueryInterface, viewer_AddRef, viewer_Release, viewer_SampleCB, viewer_BufferCB
};

static void viewer_reset(struct viewer *viewer, LONG size)
{
	viewer->ISampleGrabberCB_iface.lpVtbl = &viewer_vtbl;
	viewer->count = viewer->bad = 0;
	viewer->size = size;
	viewer->last = -1;
	viewer->time = -1;
}

/* TRUE if there are as many more */
static BOOL viewer_wait(struct viewer *viewer, LONG count)
{
	LONG end = viewer->count + count;
	int i;

	for (i = 0; i < 1000 && viewer->count < end; i++) Sleep(10);
	return viewer->count >= end;
}

static BOOL read_string(IPropertyBag *bag, const WCHAR *name, char *buffer, int size)
{
	VARIANT var;
	HRESULT hr;

	VariantInit(&var);
	*buffer = 0;
	hr = IPropertyBag_Read(bag, name, &var, NULL);
	if (hr != S_OK || V_VT(&var) != VT_BSTR) return FALSE;
	WideCharToMultiByte(CP_ACP, 0, V_BSTR(&var), -1, buffer, size, NULL, NULL);
	VariantClear(&var);
	return TRUE;
}

/* the test camera in the list of cameras */
static IMoniker *find_camera(int *count)
{
	ICreateDevEnum *devices;
	IEnumMoniker *list = NULL;
	IMoniker *moniker, *ret = NULL;
	IPropertyBag *bag;
	char name[200];
	HRESULT hr;

	*count = 0;
	hr = CoCreateInstance(&CLSID_SystemDeviceEnum, NULL, CLSCTX_INPROC_SERVER, &IID_ICreateDevEnum, (void **)&devices);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr) return NULL;
	hr = ICreateDevEnum_CreateClassEnumerator(devices, &CLSID_VideoInputDeviceCategory, &list, 0);
	while (hr == S_OK && IEnumMoniker_Next(list, 1, &moniker, NULL) == S_OK) {
		hr = IMoniker_BindToStorage(moniker, NULL, NULL, &IID_IPropertyBag, (void **)&bag);
		CHECK(hr == S_OK, "%#lx", hr);
		if (read_string(bag, L"FriendlyName", name, sizeof(name)) && !strcmp(name, DEVICE_NAME) && !(*count)++) {
			ret = moniker;
			IMoniker_AddRef(ret);
		}
		IPropertyBag_Release(bag);
		IMoniker_Release(moniker);
	}
	if (list) IEnumMoniker_Release(list);
	ICreateDevEnum_Release(devices);
	return ret;
}

static IBaseFilter *open_camera(void)
{
	IBaseFilter *filter = NULL;
	IMoniker *moniker;
	HRESULT hr;
	int count;

	moniker = find_camera(&count);
	CHECK(moniker != NULL && count == 1, "%d", count);
	if (!moniker) return NULL;
	hr = IMoniker_BindToObject(moniker, NULL, NULL, &IID_IBaseFilter, (void **)&filter);
	CHECK(hr == S_OK, "%#lx", hr);
	IMoniker_Release(moniker);
	return filter;
}

/* a graph that shows the pictures of the camera to a viewer */
struct graph {
	IGraphBuilder *graph;
	ICaptureGraphBuilder2 *builder;
	IMediaControl *control;
	IMediaEvent *events;
	IBaseFilter *camera, *grabber, *renderer;
	IAMStreamConfig *config;
	struct viewer viewer;
};

static BOOL create_graph(struct graph *graph)
{
	ISampleGrabber *grabber;
	HRESULT hr;

	memset(graph, 0, sizeof(*graph));
	viewer_reset(&graph->viewer, 0);
	if (!(graph->camera = open_camera())) return FALSE;
	CoCreateInstance(&CLSID_FilterGraph, NULL, CLSCTX_INPROC_SERVER, &IID_IGraphBuilder, (void **)&graph->graph);
	CoCreateInstance(&CLSID_CaptureGraphBuilder2, NULL, CLSCTX_INPROC_SERVER, &IID_ICaptureGraphBuilder2, (void **)&graph->builder);
	CoCreateInstance(&CLSID_SampleGrabber, NULL, CLSCTX_INPROC_SERVER, &IID_IBaseFilter, (void **)&graph->grabber);
	CoCreateInstance(&CLSID_NullRenderer, NULL, CLSCTX_INPROC_SERVER, &IID_IBaseFilter, (void **)&graph->renderer);
	CHECK(graph->graph && graph->builder && graph->grabber && graph->renderer);
	if (!graph->graph || !graph->builder || !graph->grabber || !graph->renderer) return FALSE;
	IGraphBuilder_QueryInterface(graph->graph, &IID_IMediaControl, (void **)&graph->control);
	IGraphBuilder_QueryInterface(graph->graph, &IID_IMediaEvent, (void **)&graph->events);
	CHECK(ICaptureGraphBuilder2_SetFiltergraph(graph->builder, graph->graph) == S_OK);
	CHECK(IGraphBuilder_AddFilter(graph->graph, graph->camera, L"camera") == S_OK);
	CHECK(IGraphBuilder_AddFilter(graph->graph, graph->grabber, L"grabber") == S_OK);
	CHECK(IGraphBuilder_AddFilter(graph->graph, graph->renderer, L"renderer") == S_OK);
	IBaseFilter_QueryInterface(graph->grabber, &IID_ISampleGrabber, (void **)&grabber);
	CHECK(ISampleGrabber_SetCallback(grabber, &graph->viewer.ISampleGrabberCB_iface, 1) == S_OK);
	ISampleGrabber_Release(grabber);
	/* finds the pin by its category */
	hr = ICaptureGraphBuilder2_FindInterface(graph->builder, &PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, graph->camera,
						 &IID_IAMStreamConfig, (void **)&graph->config);
	CHECK(hr == S_OK, "%#lx", hr);
	return hr == S_OK;
}

static void free_graph(struct graph *graph)
{
	IUnknown *objects[] = {
		(IUnknown *)graph->config, (IUnknown *)graph->events, (IUnknown *)graph->control, (IUnknown *)graph->builder,
		(IUnknown *)graph->graph, (IUnknown *)graph->grabber, (IUnknown *)graph->renderer,
	};
	unsigned int i;
	ULONG ref;

	for (i = 0; i < ARRAYSIZE(objects); i++) if (objects[i]) IUnknown_Release(objects[i]);
	if (!graph->camera) return;
	ref = IBaseFilter_Release(graph->camera);
	CHECK(!ref, "%lu", ref);
}

/* the format of the camera with another type and size */
static HRESULT set_format(struct graph *graph, const GUID *type, int width, int height)
{
	struct request request;
	AM_MEDIA_TYPE mt = { 0 };

	init_video(&request.video, type, width, height);
	mt.majortype = MEDIATYPE_Video;
	mt.subtype = *type;
	mt.formattype = FORMAT_VideoInfo;
	mt.bFixedSizeSamples = TRUE;
	mt.lSampleSize = request.video.DataFormat.SampleSize;
	mt.pbFormat = (BYTE *)&request.video.VideoInfoHeader;
	mt.cbFormat = sizeof(request.video.VideoInfoHeader);
	return IAMStreamConfig_SetFormat(graph->config, &mt);
}

static void free_type(AM_MEDIA_TYPE *mt)
{
	CoTaskMemFree(mt->pbFormat);
	CoTaskMemFree(mt);
}

static HRESULT render(struct graph *graph)
{
	return ICaptureGraphBuilder2_RenderStream(graph->builder, &PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, (IUnknown *)graph->camera,
						  graph->grabber, graph->renderer);
}

/* the camera and its pin before anything runs */
static void test_show_filter(void)
{
	static const GUID *const types[] = { &rgb24, &yuy2, &nv12 };
	VIDEO_STREAM_CONFIG_CAPS caps;
	char path[1000], wanted[1000];
	AM_MEDIA_TYPE *mt, **mts = &mt;
	IAMVideoProcAmp *amp;
	IAMCameraControl *lens;
	IAMVideoControl *control;
	VIDEOINFOHEADER *header;
	LONGLONG *rates;
	SIZE sizes;
	IEnumMediaTypes *list;
	IPropertyBag *bag;
	IMoniker *moniker, *parsed;
	IBindCtx *context;
	IKsPropertySet *properties;
	IBaseFilter *filter;
	struct graph graph;
	int count, size, i;
	LONG min, max, step, def, flags, value;
	DWORD returned, support;
	PIN_INFO info;
	WCHAR *name;
	IPin *pin;
	ULONG eaten;
	GUID guid;
	HRESULT hr;

	/* one camera, although its interface is in several categories */
	moniker = find_camera(&count);
	CHECK(moniker != NULL && count == 1, "%d", count);
	if (!moniker) return;
	hr = IMoniker_BindToStorage(moniker, NULL, NULL, &IID_IPropertyBag, (void **)&bag);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(find_interface(&category_capture, wanted));
	CHECK(read_string(bag, L"DevicePath", path, sizeof(path)) && !stricmp(path, wanted), "%s, %s", path, wanted);
	IPropertyBag_Release(bag);
	/* programs save its name and open it again */
	hr = IMoniker_GetDisplayName(moniker, NULL, NULL, &name);
	CHECK(hr == S_OK && !wcsncmp(name, L"@device:pnp:\\\\?\\root#", 21), "%#lx %ls", hr, name);
	CreateBindCtx(0, &context);
	hr = MkParseDisplayName(context, name, &eaten, &parsed);
	CHECK(hr == S_OK && eaten == wcslen(name), "%#lx %lu", hr, eaten);
	CHECK(IMoniker_IsEqual(parsed, moniker) == S_OK);
	filter = NULL;
	hr = IMoniker_BindToObject(parsed, context, NULL, &IID_IBaseFilter, (void **)&filter);
	CHECK(hr == S_OK && filter, "%#lx", hr);
	if (filter) CHECK(!IBaseFilter_Release(filter));
	IMoniker_Release(parsed);
	IBindCtx_Release(context);
	CoTaskMemFree(name);
	IMoniker_Release(moniker);

	if (!create_graph(&graph)) return;
	hr = ICaptureGraphBuilder2_FindPin(graph.builder, (IUnknown *)graph.camera, PINDIR_OUTPUT, &PIN_CATEGORY_CAPTURE, NULL, TRUE, 0, &pin);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IPin_QueryPinInfo(pin, &info);
	CHECK(hr == S_OK && info.pFilter == graph.camera && info.dir == PINDIR_OUTPUT && *info.achName, "%#lx %d", hr, info.dir);
	IBaseFilter_Release(info.pFilter);
	IPin_QueryInterface(pin, &IID_IKsPropertySet, (void **)&properties);
	hr = IKsPropertySet_Get(properties, &AMPROPSETID_Pin, AMPROPERTY_PIN_CATEGORY, NULL, 0, &guid, sizeof(guid), &returned);
	CHECK(hr == S_OK && returned == sizeof(guid) && IsEqualGUID(&guid, &PIN_CATEGORY_CAPTURE), "%#lx %lu", hr, returned);
	hr = IKsPropertySet_QuerySupported(properties, &AMPROPSETID_Pin, AMPROPERTY_PIN_CATEGORY, &support);
	CHECK(hr == S_OK && support == KSPROPERTY_SUPPORT_GET, "%#lx %#lx", hr, support);
	IKsPropertySet_Release(properties);
	hr = IPin_EnumMediaTypes(pin, &list);
	CHECK(hr == S_OK, "%#lx", hr);
	for (i = 0; IEnumMediaTypes_Next(list, 1, mts, NULL) == S_OK; i++) {
		CHECK(i < 3 && IsEqualGUID(&mt->subtype, types[i]) && IsEqualGUID(&mt->formattype, &FORMAT_VideoInfo), "%d", i);
		CHECK(IPin_QueryAccept(pin, mt) == S_OK, "%d", i);
		free_type(mt);
	}
	CHECK(i == 3, "%d", i);
	IEnumMediaTypes_Release(list);

	/* what the camera can do */
	hr = IAMStreamConfig_GetNumberOfCapabilities(graph.config, &count, &size);
	CHECK(hr == S_OK && count == 3 && size == sizeof(caps), "%#lx %d %d", hr, count, size);
	for (i = 0; i < count; i++) {
		hr = IAMStreamConfig_GetStreamCaps(graph.config, i, &mt, (BYTE *)&caps);
		CHECK(hr == S_OK && IsEqualGUID(&mt->majortype, &MEDIATYPE_Video) && IsEqualGUID(&mt->subtype, types[i]), "%d: %#lx", i, hr);
		CHECK(caps.MinOutputSize.cx == MIN_WIDTH && caps.MaxOutputSize.cx == MAX_WIDTH && caps.OutputGranularityX == STEP &&
		      caps.MinOutputSize.cy == MIN_HEIGHT && caps.MaxOutputSize.cy == MAX_HEIGHT && caps.OutputGranularityY == STEP,
		      "%ld..%ld", caps.MinOutputSize.cx, caps.MaxOutputSize.cx);
		CHECK(IsEqualGUID(&caps.guid, &FORMAT_VideoInfo));
		CHECK(caps.MinFrameInterval == FRAME_TIME, "%lld", caps.MinFrameInterval);
		free_type(mt);
	}
	CHECK(IAMStreamConfig_GetStreamCaps(graph.config, count, &mt, (BYTE *)&caps) == S_FALSE);
	/* the format is the first one until the program chooses */
	hr = IAMStreamConfig_GetFormat(graph.config, &mt);
	CHECK(hr == S_OK && IsEqualGUID(&mt->subtype, &rgb24), "%#lx", hr);
	free_type(mt);
	hr = set_format(&graph, &yuy2, 176, 144);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAMStreamConfig_GetFormat(graph.config, &mt);
	CHECK(hr == S_OK && IsEqualGUID(&mt->subtype, &yuy2) && ((VIDEOINFOHEADER *)mt->pbFormat)->bmiHeader.biWidth == 176, "%#lx", hr);
	CHECK(IPin_QueryAccept(pin, mt) == S_OK);
	((VIDEOINFOHEADER *)mt->pbFormat)->bmiHeader.biWidth = 192;
	CHECK(IPin_QueryAccept(pin, mt) == S_FALSE);
	free_type(mt);
	CHECK(set_format(&graph, &rgb32, 176, 144) == E_FAIL);
	CHECK(set_format(&graph, &rgb24, 177, 144) == E_FAIL);
	CHECK(set_format(&graph, &rgb24, MAX_WIDTH + STEP, 144) == E_FAIL);
	hr = IAMStreamConfig_SetFormat(graph.config, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	/* a program may leave to the camera what a picture of that size looks like */
	hr = IAMStreamConfig_GetStreamCaps(graph.config, 2, &mt, (BYTE *)&caps);
	CHECK(hr == S_OK, "%#lx", hr);
	header = (VIDEOINFOHEADER *)mt->pbFormat;
	header->bmiHeader.biWidth = 160;
	header->bmiHeader.biHeight = 128;
	header->bmiHeader.biBitCount = 0;
	header->bmiHeader.biCompression = 0;
	header->bmiHeader.biSizeImage = mt->lSampleSize = 5;
	CHECK(IPin_QueryAccept(pin, mt) == S_OK);
	hr = IAMStreamConfig_SetFormat(graph.config, mt);
	CHECK(hr == S_OK, "%#lx", hr);
	free_type(mt);
	hr = IAMStreamConfig_GetFormat(graph.config, &mt);
	CHECK(hr == S_OK, "%#lx", hr);
	header = (VIDEOINFOHEADER *)mt->pbFormat;
	CHECK(IsEqualGUID(&mt->subtype, &nv12) && header->bmiHeader.biWidth == 160 && header->bmiHeader.biHeight == 128 &&
	      header->bmiHeader.biBitCount == 12 && header->bmiHeader.biCompression == MAKEFOURCC('N', 'V', '1', '2') &&
	      header->bmiHeader.biSizeImage == 160 * 128 * 3 / 2 && mt->lSampleSize == 160 * 128 * 3 / 2, "%ldx%ld, %u bits, %#lx, %lu bytes",
	      header->bmiHeader.biWidth, header->bmiHeader.biHeight, header->bmiHeader.biBitCount, header->bmiHeader.biCompression,
	      header->bmiHeader.biSizeImage);
	free_type(mt);
	hr = IAMStreamConfig_SetFormat(graph.config, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	/* the driver doesn't tell its frame rates, its ranges do */
	hr = IBaseFilter_QueryInterface(graph.camera, &IID_IAMVideoControl, (void **)&control);
	CHECK(hr == S_OK, "%#lx", hr);
	sizes.cx = MIN_WIDTH;
	sizes.cy = MIN_HEIGHT;
	hr = IAMVideoControl_GetFrameRateList(control, pin, 0, sizes, &value, &rates);
	CHECK(hr == S_OK && value >= 1 && rates[0] == FRAME_TIME, "%#lx %ld", hr, value);
	if (hr == S_OK) CoTaskMemFree(rates);
	CHECK(FAILED(IAMVideoControl_GetFrameRateList(control, pin, 3, sizes, &value, &rates)));
	CHECK(FAILED(IAMVideoControl_GetCaps(control, pin, &value)));
	IAMVideoControl_Release(control);
	IPin_Release(pin);

	/* its knobs */
	hr = IBaseFilter_QueryInterface(graph.camera, &IID_IAMVideoProcAmp, (void **)&amp);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IAMVideoProcAmp_GetRange(amp, VideoProcAmp_Brightness, &min, &max, &step, &def, &flags);
	CHECK(hr == S_OK && min == MIN_BRIGHTNESS && max == MAX_BRIGHTNESS && step == BRIGHTNESS_STEP && def == BRIGHTNESS &&
	      flags == (VideoProcAmp_Flags_Auto | VideoProcAmp_Flags_Manual), "%#lx %ld %ld %ld %ld %#lx", hr, min, max, step, def, flags);
	CHECK(IAMVideoProcAmp_Set(amp, VideoProcAmp_Brightness, -10, VideoProcAmp_Flags_Manual) == S_OK);
	hr = IAMVideoProcAmp_Get(amp, VideoProcAmp_Brightness, &value, &flags);
	CHECK(hr == S_OK && value == -10 && flags == VideoProcAmp_Flags_Manual, "%#lx %ld %#lx", hr, value, flags);
	CHECK(FAILED(IAMVideoProcAmp_Set(amp, VideoProcAmp_Brightness, MAX_BRIGHTNESS + 1, VideoProcAmp_Flags_Manual)));
	CHECK(IAMVideoProcAmp_Set(amp, VideoProcAmp_Brightness, BRIGHTNESS, VideoProcAmp_Flags_Auto) == S_OK);
	CHECK(FAILED(IAMVideoProcAmp_Get(amp, VideoProcAmp_Contrast, &value, &flags)));
	IAMVideoProcAmp_Release(amp);
	CHECK(IBaseFilter_QueryInterface(graph.camera, &IID_IAMCameraControl, (void **)&lens) == E_NOINTERFACE);
	/* and what belongs to nobody but the driver */
	hr = IBaseFilter_QueryInterface(graph.camera, &IID_IKsPropertySet, (void **)&properties);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IKsPropertySet_Get(properties, &test_set, TEST_MODE, NULL, 0, &value, sizeof(value), &returned);
	CHECK(hr == S_OK && returned == sizeof(value), "%#lx %lu", hr, returned);
	hr = IKsPropertySet_QuerySupported(properties, &test_set, TEST_MODE, &support);
	CHECK(hr == S_OK && support == (KSPROPERTY_SUPPORT_GET | KSPROPERTY_SUPPORT_SET), "%#lx %#lx", hr, support);
	IKsPropertySet_Release(properties);
	free_graph(&graph);
}

static void test_show_streams(void)
{
	static const int modes[] = { MODE_TIMEOUT, MODE_LOCKED, MODE_LEADING };
	HANDLE filter = open_filter(&category_capture);
	struct graph graph;
	struct test_stats stats;
	unsigned int f, m;
	OAFilterState state;
	HRESULT hr;
	LONG count;
	double time;

	for (m = 0; m < ARRAYSIZE(modes); m++)
	for (f = 0; f < ARRAYSIZE(formats); f++) {
		const char *name = formats[f].name;
		LONG size = formats[f].width * formats[f].height * formats[f].bits / 8;

		set_mode(filter, modes[m]);
		if (!create_graph(&graph)) break;
		hr = set_format(&graph, formats[f].type, formats[f].width, formats[f].height);
		CHECK(hr == S_OK, "%s: %#lx", name, hr);
		hr = render(&graph);
		CHECK(hr == S_OK, "%s: %#lx", name, hr);
		viewer_reset(&graph.viewer, size);

		hr = IMediaControl_Run(graph.control);
		CHECK(SUCCEEDED(hr), "%s: %#lx", name, hr);
		CHECK(viewer_wait(&graph.viewer, 20), "%s: %ld pictures", name, graph.viewer.count);
		CHECK(!graph.viewer.bad, "%s: %ld bad pictures of %ld", name, graph.viewer.bad, graph.viewer.count);
		hr = IMediaControl_GetState(graph.control, 1000, &state);
		CHECK(hr == S_OK && state == State_Running, "%s: %#lx %ld", name, hr, state);
		CHECK(set_format(&graph, &rgb24, 64, 64) == VFW_E_NOT_STOPPED, "%s", name);

		/* no pictures while it pauses */
		time = graph.viewer.time;
		hr = IMediaControl_Pause(graph.control);
		CHECK(SUCCEEDED(hr), "%s: %#lx", name, hr);
		hr = IMediaControl_GetState(graph.control, 1000, &state);
		CHECK(hr == VFW_S_CANT_CUE && state == State_Paused, "%s: %#lx %ld", name, hr, state);
		Sleep(100);
		count = graph.viewer.count;
		Sleep(200);
		CHECK(graph.viewer.count - count <= 1, "%s: %ld", name, graph.viewer.count - count);
		hr = IMediaControl_Run(graph.control);
		CHECK(SUCCEEDED(hr), "%s: %#lx", name, hr);
		CHECK(viewer_wait(&graph.viewer, 20), "%s: %ld pictures", name, graph.viewer.count);
		CHECK(graph.viewer.time > time, "%s: %f %f", name, graph.viewer.time, time);
		CHECK(!graph.viewer.bad, "%s: %ld bad pictures of %ld", name, graph.viewer.bad, graph.viewer.count);

		hr = IMediaControl_Stop(graph.control);
		CHECK(hr == S_OK, "%s: %#lx", name, hr);
		count = graph.viewer.count;
		Sleep(50);
		CHECK(graph.viewer.count == count, "%s: %ld %ld", name, graph.viewer.count, count);
		stats = get_stats(filter);
		CHECK(stats.pins == 1 && !stats.clones, "%s: %ld %ld", name, stats.pins, stats.clones);

		/* and once more from the beginning */
		viewer_reset(&graph.viewer, size);
		hr = IMediaControl_Run(graph.control);
		CHECK(SUCCEEDED(hr), "%s: %#lx", name, hr);
		CHECK(viewer_wait(&graph.viewer, 10), "%s: %ld pictures", name, graph.viewer.count);
		CHECK(!graph.viewer.bad, "%s: %ld bad pictures of %ld", name, graph.viewer.bad, graph.viewer.count);
		IMediaControl_Stop(graph.control);
		free_graph(&graph);
		stats = get_stats(filter);
		CHECK(stats.filters == 1 && !stats.pins && !stats.clones, "%s: %ld %ld %ld", name, stats.filters, stats.pins, stats.clones);
	}
	CloseHandle(filter);
}

/* another format while the filters are connected */
static void test_show_formats(void)
{
	HANDLE filter = open_filter(&category_capture);
	struct graph graph;
	unsigned int f, i;
	HRESULT hr;

	set_mode(filter, MODE_LOCKED);
	if (create_graph(&graph)) {
		hr = render(&graph);
		CHECK(hr == S_OK, "%#lx", hr);
		for (i = 0; i < 2; i++)
		for (f = 0; f < ARRAYSIZE(formats); f++) {
			hr = set_format(&graph, formats[f].type, formats[f].width, formats[f].height);
			CHECK(hr == S_OK, "%s: %#lx", formats[f].name, hr);
			viewer_reset(&graph.viewer, formats[f].width * formats[f].height * formats[f].bits / 8);
			hr = IMediaControl_Run(graph.control);
			CHECK(SUCCEEDED(hr), "%s: %#lx", formats[f].name, hr);
			CHECK(viewer_wait(&graph.viewer, 10), "%s: %ld pictures", formats[f].name, graph.viewer.count);
			CHECK(!graph.viewer.bad, "%s: %ld bad pictures of %ld", formats[f].name, graph.viewer.bad, graph.viewer.count);
			CHECK(IMediaControl_Stop(graph.control) == S_OK);
		}
	}
	free_graph(&graph);
	CloseHandle(filter);
}

/* the device goes while a graph runs */
static void show_forever(int mode)
{
	HANDLE filter = open_filter(&category_capture), event;
	struct graph graph;

	set_mode(filter, mode);
	CloseHandle(filter);
	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	if (!create_graph(&graph) || set_format(&graph, &rgb24, 320, 240) != S_OK || render(&graph) != S_OK) return;
	viewer_reset(&graph.viewer, 320 * 240 * 3);
	IMediaControl_Run(graph.control);
	if (mode == MODE_NEVER) Sleep(100);
	else if (!viewer_wait(&graph.viewer, 10)) return;
	event = OpenEventA(EVENT_MODIFY_STATE, FALSE, "lsw test camera runs");
	SetEvent(event);
	Sleep(60000);
}

static void test_show_kill(void)
{
	kill_streams("show");
}

static void test_show_removal(void)
{
	static const int modes[] = { MODE_TIMEOUT, MODE_NEVER, MODE_LOCKED, MODE_LEADING };
	struct test_stats stats;
	struct graph graph;
	unsigned int m;
	HANDLE filter;
	HRESULT hr;

	for (m = 0; m < ARRAYSIZE(modes); m++) {
		long code = 0;
		LONG_PTR param1, param2;

		filter = open_filter(&category_capture);
		set_mode(filter, modes[m]);
		CloseHandle(filter);
		if (!create_graph(&graph)) return;
		hr = set_format(&graph, &rgb24, 320, 240);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = render(&graph);
		CHECK(hr == S_OK, "%#lx", hr);
		viewer_reset(&graph.viewer, 320 * 240 * 3);
		hr = IMediaControl_Run(graph.control);
		CHECK(SUCCEEDED(hr), "%#lx", hr);
		if (modes[m] != MODE_NEVER) CHECK(viewer_wait(&graph.viewer, 5), "mode %d", modes[m]);
		else Sleep(100);

		CHECK(SetupDiCallClassInstaller(DIF_REMOVE, device_set, &device));
		SetupDiDestroyDeviceInfoList(device_set);
		while ((hr = IMediaEvent_GetEvent(graph.events, &code, &param1, &param2, 5000)) == S_OK) {
			IMediaEvent_FreeEventParams(graph.events, code, param1, param2);
			if (code == EC_DEVICE_LOST) break;
		}
		CHECK(hr == S_OK && code == EC_DEVICE_LOST && !param2, "mode %d: %#lx %#lx", modes[m], hr, code);
		hr = IMediaControl_Stop(graph.control);
		CHECK(hr == S_OK, "mode %d: %#lx", modes[m], hr);
		CHECK(!graph.viewer.bad, "mode %d: %ld bad pictures of %ld", modes[m], graph.viewer.bad, graph.viewer.count);
		hr = IMediaControl_Run(graph.control);
		CHECK(FAILED(hr), "mode %d: %#lx", modes[m], hr);
		IMediaControl_Stop(graph.control);

		/* it comes back although the program still has the graph */
		add_device();
		filter = open_filter(&category_capture);
		stats = get_stats(filter);
		CHECK(stats.filters == 1 && !stats.pins && !stats.clones, "mode %d: %ld %ld %ld", modes[m], stats.filters, stats.pins,
		      stats.clones);
		CloseHandle(filter);
		free_graph(&graph);
	}
}

/***********************************************************************/

static void run_tests(void)
{
	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	RUN(test_filter);
	RUN(test_connect);
	RUN(test_streams);
	RUN(test_cancel);
	RUN(test_formats);
	RUN(test_events);
	RUN(test_invert);
	RUN(test_kill);
	RUN(test_show_filter);
	RUN(test_show_streams);
	RUN(test_show_formats);
	RUN(test_show_kill);
}

/* the same with the 32-bit program */
static void test_32bit(void)
{
	HANDLE process = start_program("test", TRUE);
	DWORD code = ~0u;

	WaitForSingleObject(process, INFINITE);
	GetExitCodeProcess(process, &code);
	CHECK(!code, "%lu", code);
	CloseHandle(process);
}

int main(int argc, char **argv)
{
	BOOL only_test = argc > 1 && !strcmp(argv[1], "test");

	if (argc > 2 && !strcmp(argv[1], "stream")) {
		stream_forever(atoi(argv[2]));
		return 1;
	}
	if (argc > 2 && !strcmp(argv[1], "show")) {
		show_forever(atoi(argv[2]));
		return 1;
	}
	if (!only_test) install(argc > 1 ? atoi(argv[1]) : 64);
	run_tests();
	if (!only_test) {
		RUN(test_32bit);
		RUN(test_removal);
		RUN(test_show_removal);
		RUN(remove_device);
	}
	return finish("ks");
}
