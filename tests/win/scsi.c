// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * SCSI adapters of older drivers (scsiport.sys): installs one that has its
 * disks and discs in memory (testscsi.c), once with a device of the PnP manager
 * and once as a mere service, as in Windows NT, and checks what programs see of
 * it, and how the driver gets its requests.
 *
 * All that this writes to are disks whose vendor is "LSW", see find_device().
 */
#include "wintest.h"
#include <initguid.h>
#include <winioctl.h>
#include <ntddscsi.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <winsvc.h>
#include "isoimage.h"
#include "testscsi.h"

#define DRIVER      "lswscsi"
#define HARDWARE_ID "ROOT\\LSWSCSIADAPTER"
#define DEVICE_NAME "LSW Test SCSI Adapter"
#define ARGUMENT    "a string for the driver"

DEFINE_GUID(adapter_class, 0x4d36e97b, 0xe325, 0x11ce, 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18);

static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=SCSIAdapter\n"
	"ClassGuid={4d36e97b-e325-11ce-bfc1-08002be10318}\n"
	"Provider=%Provider%\n"
	"DriverVer=12/30/2026,1.0.0.0\n"
	"[Manufacturer]\n"
	"%Provider%=Models,NTamd64\n"
	"[Models]\n"
	"%DeviceName%=Install," HARDWARE_ID "\n"
	"[Models.NTamd64]\n"
	"%DeviceName%=Install," HARDWARE_ID "\n"
	"[DestinationDirs]\n"
	"DefaultDestDir=12\n"
	"[Install]\n"
	"CopyFiles=Files\n"
	"[Files]\n"
	DRIVER ".sys\n"
	"[Install.Services]\n"
	"AddService=" DRIVER ",2,Service\n"
	"[Service]\n"
	"ServiceType=1\n"
	"StartType=3\n"
	"ErrorControl=1\n"
	"ServiceBinary=%12%\\" DRIVER ".sys\n"
	"LoadOrderGroup=SCSI Miniport\n"
	"AddReg=ServiceReg\n"
	"[ServiceReg]\n"
	"HKR,Parameters\\PnpInterface,\"0\",0x00010001,1\n"
	"HKR,Parameters\\Device,DriverParameter,,\"" ARGUMENT "\"\n"
	"[SourceDisksNames]\n"
	"1=%DeviceName%\n"
	"[SourceDisksFiles]\n"
	DRIVER ".sys=1\n"
	"[Strings]\n"
	"Provider=\"LSW\"\n"
	"DeviceName=\"" DEVICE_NAME "\"\n";

/***********************************************************************
 * the adapter
 */

static HDEVINFO device_set;
static SP_DEVINFO_DATA device = { sizeof(device) };
static char inf_path[MAX_PATH], driver_path[MAX_PATH];
static HANDLE adapter = INVALID_HANDLE_VALUE;

static BOOL ioctl(HANDLE file, DWORD code, const void *in, DWORD in_size, void *out, DWORD size, DWORD *done)
{
	OVERLAPPED ovl = { 0 };
	DWORD ret_size = 0;
	BOOL ret;

	ovl.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	ret = DeviceIoControl(file, code, (void *)in, in_size, out, size, &ret_size, &ovl);
	if (!ret && GetLastError() == ERROR_IO_PENDING)
		ret = GetOverlappedResult(file, &ovl, &ret_size, TRUE);
	CloseHandle(ovl.hEvent);
	if (done)
		*done = ret_size;
	return ret;
}

static ULONG command(HANDLE file, ULONG code, struct testscsi_command *cmd)
{
	DWORD size = 0;

	memset(&cmd->header, 0, sizeof(cmd->header));
	cmd->header.HeaderLength = sizeof(cmd->header);
	cmd->header.Length = sizeof(*cmd) - sizeof(cmd->header);
	cmd->header.Timeout = 10;
	cmd->header.ControlCode = code;
	memcpy(cmd->header.Signature, TESTSCSI_SIGNATURE, 8);
	if (!ioctl(file, IOCTL_SCSI_MINIPORT, cmd, sizeof(*cmd), cmd, sizeof(*cmd), &size) || size != sizeof(*cmd))
		return ~0u;
	return cmd->header.ReturnCode;
}

static struct testscsi_command cmd;	/* it is large */

/* what has happened since the last call; some of it never should */
static void get_counts(void)
{
	memset(&cmd, 0, sizeof(cmd));
	CHECK(!command(adapter, TESTSCSI_COUNTS, &cmd));
	CHECK(!cmd.u.counts.not_wanted, "%lu", cmd.u.counts.not_wanted);
	CHECK(!cmd.u.counts.not_locked, "%lu", cmd.u.counts.not_locked);
	CHECK(!cmd.u.counts.bad_srbs, "%lu", cmd.u.counts.bad_srbs);
	CHECK(!cmd.u.counts.others, "%lu", cmd.u.counts.others);
	CHECK(!cmd.u.counts.report_luns, "%lu", cmd.u.counts.report_luns);
}

static void plug(HANDLE file, ULONG target, ULONG lun, ULONG sectors, ULONG sector_size, ULONG cdrom)
{
	memset(&cmd, 0, sizeof(cmd));
	cmd.target = target;
	cmd.lun = lun;
	cmd.u.plug.sectors = sectors;
	cmd.u.plug.sector_size = sector_size;
	cmd.u.plug.cdrom = cdrom;
	CHECK(!command(file, TESTSCSI_PLUG, &cmd), "%lu", cmd.header.ReturnCode);
}

static void unplug(HANDLE file, ULONG target, ULONG lun)
{
	memset(&cmd, 0, sizeof(cmd));
	cmd.target = target;
	cmd.lun = lun;
	CHECK(!command(file, TESTSCSI_UNPLUG, &cmd));
}

static void put_data(ULONG target, const BYTE *data, ULONG size)
{
	ULONG pos;

	for (pos = 0; pos < size; pos += cmd.u.put.size) {
		memset(&cmd, 0, sizeof(cmd));
		cmd.target = target;
		cmd.u.put.offset = pos;
		cmd.u.put.size = min(size - pos, TESTSCSI_DATA);
		memcpy(cmd.u.put.data, data + pos, cmd.u.put.size);
		CHECK(!command(adapter, TESTSCSI_PUT, &cmd));
		if (!cmd.u.put.size)
			break;
	}
}

static void set_error(ULONG target, ULONG opcode, ULONG count, ULONG kind)
{
	memset(&cmd, 0, sizeof(cmd));
	cmd.target = target;
	cmd.u.error.opcode = opcode;
	cmd.u.error.count = count;
	cmd.u.error.kind = kind;
	CHECK(!command(adapter, TESTSCSI_ERROR, &cmd));
}

static void set_mode(ULONG mode, ULONG several)
{
	memset(&cmd, 0, sizeof(cmd));
	cmd.u.mode.mode = mode;
	cmd.u.mode.several = several;
	CHECK(!command(adapter, TESTSCSI_MODE, &cmd));
}

/* our adapter among \\.\Scsi0:, \\.\Scsi1:... */
static HANDLE open_port(ULONG *port)
{
	char name[32];
	HANDLE file;

	for (; *port < 32; ++*port) {
		sprintf(name, "\\\\.\\Scsi%lu:", *port);
		file = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
				   FILE_FLAG_OVERLAPPED, NULL);
		if (file == INVALID_HANDLE_VALUE)
			continue;
		memset(&cmd, 0, sizeof(cmd));
		if (!command(file, TESTSCSI_COUNTS, &cmd))
			return file;
		CloseHandle(file);
	}
	return INVALID_HANDLE_VALUE;
}

/***********************************************************************
 * installation, like in stor.c
 */

/* those of an earlier test, and the ones that the driver has found itself */
static int remove_devices(void)
{
	HDEVINFO set = SetupDiGetClassDevsA(NULL, "ROOT", NULL, DIGCF_ALLCLASSES);
	SP_DEVINFO_DATA data = { sizeof(data) };
	char id[MAX_PATH];
	int count = 0;
	DWORD i;

	for (i = 0; SetupDiEnumDeviceInfo(set, i, &data); i++) {
		if (!SetupDiGetDeviceInstanceIdA(set, &data, id, sizeof(id), NULL))
			continue;
		if (strnicmp(id, "ROOT\\LSWTESTSCSI\\", 17) && strnicmp(id, "ROOT\\" DRIVER "\\", 6 + strlen(DRIVER)))
			continue;
		if (SetupDiCallClassInstaller(DIF_REMOVE, set, &data))
			count++;
	}
	SetupDiDestroyDeviceInfoList(set);
	return count;
}

static void copy_driver(void)
{
	char src[MAX_PATH], dir[MAX_PATH], *p;

	GetModuleFileNameA(NULL, src, sizeof(src));
	p = strrchr(src, '\\') + 1;
	sprintf(p, "testscsi%d.sys", (int)sizeof(void *) * 8);
	GetTempPathA(sizeof(dir), dir);
	strcat(dir, DRIVER);
	CreateDirectoryA(dir, NULL);
	sprintf(driver_path, "%s\\" DRIVER ".sys", dir);
	sprintf(inf_path, "%s\\" DRIVER ".inf", dir);
	CHECK(CopyFileA(src, driver_path, FALSE), "%s", src);
}

static void install(void)
{
	char name[200] = "\\\\?\\GLOBALROOT";
	BOOL reboot = 2;
	FILE *file;

	if (!(file = fopen(inf_path, "w")))
		return;
	fputs(inf, file);
	fclose(file);

	device_set = SetupDiCreateDeviceInfoList(&adapter_class, NULL);
	CHECK(SetupDiCreateDeviceInfoA(device_set, "LswTestScsi", &adapter_class, NULL, NULL, DICD_GENERATE_ID, &device));
	CHECK(SetupDiSetDeviceRegistryPropertyA(device_set, &device, SPDRP_HARDWAREID, (BYTE *)HARDWARE_ID "\0",
						sizeof(HARDWARE_ID "\0")));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, device_set, &device));
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, HARDWARE_ID, inf_path, INSTALLFLAG_FORCE, &reboot));
	CHECK(!reboot);

	CHECK(SetupDiGetDeviceRegistryPropertyA(device_set, &device, SPDRP_PHYSICAL_DEVICE_OBJECT_NAME, NULL,
						(BYTE *)name + strlen(name), sizeof(name) - strlen(name), NULL));
	adapter = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
			      FILE_FLAG_OVERLAPPED, NULL);
	CHECK(adapter != INVALID_HANDLE_VALUE, "%s", name);
	if (adapter == INVALID_HANDLE_VALUE)
		return;
	get_counts();
	CHECK(cmd.u.counts.find_adapter == 1 && cmd.u.counts.initialize == 1 && cmd.u.counts.adapters == 1, "%lu %lu %lu",
	      cmd.u.counts.find_adapter, cmd.u.counts.initialize, cmd.u.counts.adapters);
	CHECK(!cmd.u.counts.legacy);
	CHECK(!strcmp(cmd.u.counts.argument, ARGUMENT), "%s", cmd.u.counts.argument);
}

static void stop_service(void)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	SC_HANDLE service = OpenServiceA(manager, DRIVER, SERVICE_ALL_ACCESS);
	SERVICE_STATUS status = { 0 };
	int i;

	CHECK(service != NULL);
	ControlService(service, SERVICE_CONTROL_STOP, &status);
	for (i = 0; i < 200 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_STOPPED; i++)
		Sleep(50);
	CHECK(status.dwCurrentState == SERVICE_STOPPED, "%lu", status.dwCurrentState);
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
}

static void remove_adapter(void)
{
	CloseHandle(adapter);
	adapter = INVALID_HANDLE_VALUE;
	CHECK(SetupDiCallClassInstaller(DIF_REMOVE, device_set, &device));
	SetupDiDestroyDeviceInfoList(device_set);
}

static void uninstall(void)
{
	char name[MAX_PATH], *p = NULL;

	stop_service();
	if (!SetupCopyOEMInfA(inf_path, NULL, SPOST_NONE, SP_COPY_NOOVERWRITE, name, sizeof(name), NULL, &p) && p)
		SetupUninstallOEMInfA(p, SUOI_FORCEDELETE, NULL);
}

/***********************************************************************
 * finding disks
 */

struct found {
	HANDLE file;
	DWORD number;
	SCSI_ADDRESS address;
};

/* the disk or drive at an address of our adapter; no other has this vendor */
static BOOL find_device(const GUID *class, ULONG target, ULONG lun, struct found *found)
{
	char buffer[400], data[1024], path[300];
	SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail = (void *)buffer;
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	STORAGE_DEVICE_DESCRIPTOR *desc = (void *)data;
	STORAGE_PROPERTY_QUERY query = { StorageDeviceProperty };
	STORAGE_DEVICE_NUMBER number;
	HDEVINFO set;
	BOOL ret = FALSE;
	int i;

	set = SetupDiGetClassDevsA(class, NULL, NULL, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
	for (i = 0; !ret && SetupDiEnumDeviceInterfaces(set, NULL, class, i, &iface); i++) {
		detail->cbSize = sizeof(*detail);
		if (!SetupDiGetDeviceInterfaceDetailA(set, &iface, detail, sizeof(buffer), NULL, NULL))
			continue;
		/* only ask until it is known to be ours */
		found->file = CreateFileA(detail->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
					  FILE_FLAG_OVERLAPPED, NULL);
		if (found->file == INVALID_HANDLE_VALUE)
			continue;
		memset(data, 0, sizeof(data));
		if (ioctl(found->file, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), data, sizeof(data), NULL) &&
		    desc->VendorIdOffset && !strncmp(data + desc->VendorIdOffset, "LSW", 3) &&
		    !strncmp(data + desc->ProductIdOffset, "Old test ", 9) &&
		    ioctl(found->file, IOCTL_SCSI_GET_ADDRESS, NULL, 0, &found->address, sizeof(found->address), NULL) &&
		    found->address.TargetId == target && found->address.Lun == lun &&
		    ioctl(found->file, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &number, sizeof(number), NULL)) {
			found->number = number.DeviceNumber;
			strcpy(path, detail->DevicePath);
			ret = TRUE;
		}
		CloseHandle(found->file);
	}
	SetupDiDestroyDeviceInfoList(set);
	if (!ret)
		return FALSE;
	found->file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
				  OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, NULL);
	return found->file != INVALID_HANDLE_VALUE;
}

static BOOL wait_for_device(const GUID *class, ULONG target, ULONG lun, struct found *found)
{
	int i;

	for (i = 0; i < 100; i++) {
		if (find_device(class, target, lun, found))
			return TRUE;
		Sleep(50);
	}
	CHECK(0, "no device at %lu:%lu", target, lun);
	return FALSE;
}

static void wait_for_removal(const GUID *class, ULONG target, ULONG lun)
{
	struct found found;
	int i;

	for (i = 0; i < 100; i++) {
		if (!find_device(class, target, lun, &found))
			return;
		CloseHandle(found.file);
		Sleep(50);
	}
	CHECK(0, "device at %lu:%lu is still there", target, lun);
}

static BOOL transfer(HANDLE file, ULONGLONG pos, void *data, DWORD size, BOOL write)
{
	OVERLAPPED ovl = { 0 };
	DWORD done = 0;
	BOOL ret;

	ovl.Offset = pos;
	ovl.OffsetHigh = pos >> 32;
	ovl.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	ret = write ? WriteFile(file, data, size, NULL, &ovl) : ReadFile(file, data, size, NULL, &ovl);
	if (ret || GetLastError() == ERROR_IO_PENDING)
		ret = GetOverlappedResult(file, &ovl, &done, TRUE);
	CloseHandle(ovl.hEvent);
	return ret && done == size;
}

/***********************************************************************
 * tests
 */

static void test_adapter(void)
{
	char data[256];
	STORAGE_ADAPTER_DESCRIPTOR *desc = (void *)data;
	STORAGE_PROPERTY_QUERY query = { StorageAdapterProperty };
	IO_SCSI_CAPABILITIES caps;
	ULONG port = 0;
	HANDLE file;

	memset(&cmd, 0, sizeof(cmd));
	CHECK(!command(adapter, TESTSCSI_FUNCTIONS, &cmd), "testscsi.c:%lu", cmd.header.ReturnCode);
	Sleep(200);
	get_counts();	/* it has checked the functions that ScsiPort calls later */
	memset(&cmd, 0, sizeof(cmd));
	CHECK(command(adapter, 1000, &cmd) == ~0u);

	CHECK(ioctl(adapter, IOCTL_SCSI_GET_CAPABILITIES, NULL, 0, &caps, sizeof(caps), NULL));
	CHECK(caps.MaximumTransferLength == 128 * 1024 && caps.MaximumPhysicalPages == 33 && caps.TaggedQueuing, "%lu %lu",
	      caps.MaximumTransferLength, caps.MaximumPhysicalPages);
	CHECK(ioctl(adapter, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), data, sizeof(data), NULL));
	CHECK(desc->MaximumTransferLength == 128 * 1024 && (BYTE)desc->BusType == BusTypeScsi, "%lu %u",
	      desc->MaximumTransferLength, desc->BusType);

	file = open_port(&port);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(!strcmp(cmd.u.counts.argument, ARGUMENT));
	CloseHandle(file);
	port++;
	CHECK(open_port(&port) == INVALID_HANDLE_VALUE);
}

/* the answers of all units to INQUIRY, which programs for CD writers and scanners ask the adapter for */
static void test_inquiry(void)
{
	static const struct { BYTE target, lun, type; } expected[] = { { 0, 0, 0 }, { 0, 1, 0 }, { 2, 0, 5 } };
	char buffer[4096];
	SCSI_ADAPTER_BUS_INFO *info = (void *)buffer;
	SCSI_INQUIRY_DATA *data;
	struct found disk, drive;
	ULONG offset, i;

	plug(adapter, 0, 1, 2048, 512, 0);
	plug(adapter, 2, 0, ISO_SECTORS, 2048, 1);
	plug(adapter, 0, 0, 16384, 512, 0);
	if (!wait_for_device(&GUID_DEVINTERFACE_DISK, 0, 0, &disk) || !wait_for_device(&GUID_DEVINTERFACE_CDROM, 2, 0, &drive))
		return;
	CHECK(disk.address.PortNumber == drive.address.PortNumber);
	CloseHandle(disk.file);
	CloseHandle(drive.file);
	CHECK(ioctl(adapter, IOCTL_SCSI_GET_INQUIRY_DATA, NULL, 0, buffer, sizeof(buffer), NULL));
	CHECK(info->NumberOfBuses == 1 && info->BusData[0].NumberOfLogicalUnits == 3 && info->BusData[0].InitiatorBusId == 7,
	      "%u %u %u", info->NumberOfBuses, info->BusData[0].NumberOfLogicalUnits, info->BusData[0].InitiatorBusId);
	for (i = 0, offset = info->BusData[0].InquiryDataOffset; offset && i < 3; i++, offset = data->NextInquiryDataOffset) {
		int k;

		data = (SCSI_INQUIRY_DATA *)(buffer + offset);
		for (k = 0; k < 3 && (expected[k].target != data->TargetId || expected[k].lun != data->Lun); k++)
			;
		CHECK(k < 3, "%u:%u", data->TargetId, data->Lun);
		if (k == 3)
			continue;
		CHECK(data->InquiryData[0] == expected[k].type && data->DeviceClaimed && data->InquiryDataLength == 36, "%u: %u %u %lu",
		      k, data->InquiryData[0], data->DeviceClaimed, data->InquiryDataLength);
		CHECK(!memcmp(data->InquiryData + 8, "LSW     Old test ", 17), "%.28s", data->InquiryData + 8);
	}
	CHECK(i == 3 && !offset, "%lu", i);
	unplug(adapter, 0, 1);
	unplug(adapter, 2, 0);
	wait_for_removal(&GUID_DEVINTERFACE_DISK, 0, 1);
	wait_for_removal(&GUID_DEVINTERFACE_CDROM, 2, 0);
	get_counts();
}

enum { TEST_SIZE = 1 << 20, PARALLEL = 16 };

static void test_order(HANDLE file, const BYTE *data, BYTE *copy, ULONG mode, ULONG several)
{
	OVERLAPPED ovl[PARALLEL] = { { 0 } };
	DWORD i, done;

	set_mode(mode, several);
	Sleep(50);
	get_counts();
	memset(copy, 0, TEST_SIZE);
	for (i = 0; i < PARALLEL; i++) {
		ovl[i].hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		ovl[i].Offset = TEST_SIZE + i * 65536;
		CHECK(ReadFile(file, copy + i * 65536, 65536, NULL, &ovl[i]) || GetLastError() == ERROR_IO_PENDING);
	}
	for (i = 0; i < PARALLEL; i++) {
		CHECK(GetOverlappedResult(file, &ovl[i], &done, TRUE) && done == 65536, "%lu", done);
		CloseHandle(ovl[i].hEvent);
	}
	CHECK(!memcmp(data, copy, TEST_SIZE));
	get_counts();
	CHECK(cmd.u.counts.start_io >= PARALLEL && cmd.u.counts.tagged >= PARALLEL, "%lu %lu", cmd.u.counts.start_io, cmd.u.counts.tagged);
	if (mode == TESTSCSI_AT_ONCE || !several)
		CHECK(cmd.u.counts.at_once == 1, "mode %lu: %lu", mode, cmd.u.counts.at_once);
	else if (mode == TESTSCSI_TIMER)
		CHECK(cmd.u.counts.at_once > 1, "mode %lu: %lu", mode, cmd.u.counts.at_once);
	CHECK((mode == TESTSCSI_TIMER) == (cmd.u.counts.timer != 0), "mode %lu: %lu", mode, cmd.u.counts.timer);
}

static void test_errors(struct found *disk, const BYTE *data, BYTE *copy)
{
	struct { SCSI_PASS_THROUGH pass; ULONG align; BYTE sense[24]; BYTE data[64]; } pass;
	DWORD start;

	/* busy for a while */
	set_error(0, 0x28, 2, TESTSCSI_ERROR_BUSY);
	CHECK(transfer(disk->file, TEST_SIZE, copy, 512, FALSE) && !memcmp(data, copy, 512));
	get_counts();
	CHECK(!cmd.u.counts.senses, "%lu", cmd.u.counts.senses);

	/* the driver doesn't know what is wrong, only the unit does */
	set_error(0, 0x28, 100, TESTSCSI_ERROR_MEDIUM);
	CHECK(!transfer(disk->file, TEST_SIZE, copy, 512, FALSE) && GetLastError() == ERROR_CRC, "%lu", GetLastError());
	get_counts();
	CHECK(cmd.u.counts.senses, "%lu", cmd.u.counts.senses);
	set_error(0, 0, 0, 0);
	CHECK(transfer(disk->file, TEST_SIZE, copy, 512, FALSE));
	get_counts();
	CHECK(!cmd.u.counts.senses, "%lu", cmd.u.counts.senses);

	/* the same for commands of programs */
	memset(&pass, 0, sizeof(pass));
	pass.pass.Length = sizeof(pass.pass);
	pass.pass.CdbLength = 6;
	pass.pass.SenseInfoLength = 18;
	pass.pass.SenseInfoOffset = (BYTE *)pass.sense - (BYTE *)&pass;
	pass.pass.DataIn = SCSI_IOCTL_DATA_IN;
	pass.pass.DataTransferLength = 36;
	pass.pass.DataBufferOffset = (BYTE *)pass.data - (BYTE *)&pass;
	pass.pass.TimeOutValue = 10;
	pass.pass.Cdb[0] = 0x12;
	pass.pass.Cdb[4] = 36;
	CHECK(ioctl(disk->file, IOCTL_SCSI_PASS_THROUGH, &pass, sizeof(pass), &pass, sizeof(pass), NULL));
	CHECK(!pass.pass.ScsiStatus && !memcmp(pass.data + 8, "LSW", 3), "%u", pass.pass.ScsiStatus);
	pass.pass.SenseInfoLength = 18;
	pass.pass.Cdb[0] = 0xe0;
	CHECK(ioctl(disk->file, IOCTL_SCSI_PASS_THROUGH, &pass, sizeof(pass), &pass, sizeof(pass), NULL));
	CHECK(pass.pass.ScsiStatus == 2 && pass.pass.SenseInfoLength == 18 && pass.sense[0] == 0x70 && pass.sense[2] == 5 &&
	      pass.sense[12] == 0x20, "%u %u %x %x %x", pass.pass.ScsiStatus, pass.pass.SenseInfoLength, pass.sense[0], pass.sense[2],
	      pass.sense[12]);
	get_counts();
	CHECK(cmd.u.counts.senses == 1, "%lu", cmd.u.counts.senses);

	/* the driver never completes it: then the bus gets a reset, after the time that the program has given */
	start = GetTickCount();
	set_error(0, 0x1b, 1, TESTSCSI_ERROR_LOST);
	pass.pass.DataIn = SCSI_IOCTL_DATA_UNSPECIFIED;
	pass.pass.DataTransferLength = 0;
	pass.pass.TimeOutValue = 1;
	pass.pass.Cdb[0] = 0x1b;
	CHECK(!ioctl(disk->file, IOCTL_SCSI_PASS_THROUGH, &pass, sizeof(pass), &pass, sizeof(pass), NULL));
	start = GetTickCount() - start;
	CHECK(start > 800 && start < 8000, "%lu ms", start);
	get_counts();
	CHECK(cmd.u.counts.bus_resets == 1, "%lu", cmd.u.counts.bus_resets);
	CHECK(transfer(disk->file, TEST_SIZE, copy, 512, FALSE) && !memcmp(data, copy, 512));
}

static void test_disk(void)
{
	BYTE *data = VirtualAlloc(NULL, TEST_SIZE, MEM_COMMIT, PAGE_READWRITE);
	BYTE *copy = VirtualAlloc(NULL, TEST_SIZE, MEM_COMMIT, PAGE_READWRITE);
	struct found disk;
	ULONG i;

	if (!find_device(&GUID_DEVINTERFACE_DISK, 0, 0, &disk)) {
		plug(adapter, 0, 0, 16384, 512, 0);
		if (!wait_for_device(&GUID_DEVINTERFACE_DISK, 0, 0, &disk))
			return;
	}
	for (i = 0; i < TEST_SIZE / 4; i++)
		((DWORD *)data)[i] = i * 0x01000193 + 7;
	get_counts();
	CHECK(transfer(disk.file, TEST_SIZE, data, TEST_SIZE, TRUE));
	CHECK(transfer(disk.file, TEST_SIZE, copy, TEST_SIZE, FALSE) && !memcmp(data, copy, TEST_SIZE));
	get_counts();
	CHECK(cmd.u.counts.largest == 128 * 1024, "%lu", cmd.u.counts.largest);
	for (i = 0; i < 6; i++)
		test_order(disk.file, data, copy, i / 2, i & 1);
	set_mode(TESTSCSI_TIMER, TRUE);
	test_errors(&disk, data, copy);
	CloseHandle(disk.file);
	unplug(adapter, 0, 0);
	wait_for_removal(&GUID_DEVINTERFACE_DISK, 0, 0);
	VirtualFree(data, 0, MEM_RELEASE);
	VirtualFree(copy, 0, MEM_RELEASE);
}

static char find_drive_letter(DWORD number)
{
	STORAGE_DEVICE_NUMBER data;
	char name[] = "\\\\.\\?:";
	HANDLE file;
	BOOL ret;
	int i;

	for (i = 0; i < 26; i++) {
		if (!(GetLogicalDrives() & (1 << i)) || GetDriveTypeA((char[]){ 'A' + i, ':', '\\', 0 }) != DRIVE_CDROM)
			continue;
		name[4] = 'A' + i;
		file = CreateFileA(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
		if (file == INVALID_HANDLE_VALUE)
			continue;
		ret = ioctl(file, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &data, sizeof(data), NULL) &&
		      data.DeviceType == FILE_DEVICE_CD_ROM && data.DeviceNumber == number;
		CloseHandle(file);
		if (ret)
			return 'A' + i;
	}
	return 0;
}

static void test_cdrom(void)
{
	BYTE *image = create_iso(), *sector = VirtualAlloc(NULL, 4096, MEM_COMMIT, PAGE_READWRITE);
	char path[] = "?:\\" ISO_FILE, text[64] = { 0 }, letter = 0;
	struct found drive;
	HANDLE file;
	DWORD size;
	int i;

	/* the data has to be there when the file system comes */
	plug(adapter, 2, 0, ISO_SECTORS, 2048, 1);
	put_data(2, image, ISO_SECTORS * 2048);
	if (!wait_for_device(&GUID_DEVINTERFACE_CDROM, 2, 0, &drive))
		return;
	CHECK(transfer(drive.file, 16 * 2048, sector, 2048, FALSE) && !memcmp(sector, image + 16 * 2048, 2048));
	for (i = 0; i < 100 && !(letter = find_drive_letter(drive.number)); i++)
		Sleep(50);
	CHECK(letter != 0, "no letter for the CD drive");
	if (letter) {
		path[0] = letter;
		file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		CHECK(file != INVALID_HANDLE_VALUE, "%s: %lu", path, GetLastError());
		CHECK(ReadFile(file, text, sizeof(text) - 1, &size, NULL) && !strcmp(text, ISO_TEXT), "%s", text);
		CloseHandle(file);
	}
	CloseHandle(drive.file);
	unplug(adapter, 2, 0);
	wait_for_removal(&GUID_DEVINTERFACE_CDROM, 2, 0);
	get_counts();
	VirtualFree(sector, 0, MEM_RELEASE);
	free(image);
}

/* the adapter is removed while a disk has something to do */
static void test_removal(void)
{
	SCSI_PASS_THROUGH pass = { sizeof(pass) };
	OVERLAPPED ovl = { 0 };
	struct found disk;
	ULONG port = 0;
	DWORD done;

	plug(adapter, 1, 0, 16384, 512, 0);
	if (!wait_for_device(&GUID_DEVINTERFACE_DISK, 1, 0, &disk))
		return;
	set_error(1, 0x1b, 1, TESTSCSI_ERROR_LOST);
	pass.CdbLength = 6;
	pass.DataIn = SCSI_IOCTL_DATA_UNSPECIFIED;
	pass.TimeOutValue = 60;
	pass.Cdb[0] = 0x1b;
	ovl.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	CHECK(!DeviceIoControl(disk.file, IOCTL_SCSI_PASS_THROUGH, &pass, sizeof(pass), &pass, sizeof(pass), NULL, &ovl) &&
	      GetLastError() == ERROR_IO_PENDING);
	remove_adapter();
	CHECK(!WaitForSingleObject(ovl.hEvent, 5000));
	CHECK(!GetOverlappedResult(disk.file, &ovl, &done, TRUE));
	CloseHandle(ovl.hEvent);
	CloseHandle(disk.file);
	uninstall();
	wait_for_removal(&GUID_DEVINTERFACE_DISK, 1, 0);
	CHECK(open_port(&port) == INVALID_HANDLE_VALUE);
}

/* a driver from the time before PnP looks for its adapters itself when it is started */
static void test_legacy(void)
{
	static const char argument[] = "two adapters";
	SC_HANDLE manager, service;
	HANDLE files[2];
	struct found disk;
	ULONG port = 0, ports[2], i;
	BYTE sector[512];
	HKEY key;

	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	service = CreateServiceA(manager, DRIVER, DEVICE_NAME, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START,
				 SERVICE_ERROR_NORMAL, driver_path, "SCSI Miniport", NULL, NULL, NULL, NULL);
	CHECK(service != NULL, "%lu", GetLastError());
	CHECK(!RegCreateKeyA(HKEY_LOCAL_MACHINE, "System\\CurrentControlSet\\Services\\" DRIVER "\\Parameters\\Device", &key));
	RegSetValueExA(key, "DriverParameter", 0, REG_SZ, (BYTE *)argument, sizeof(argument));
	RegCloseKey(key);
	CHECK(StartServiceA(service, 0, NULL), "%lu", GetLastError());
	CloseServiceHandle(service);
	CloseServiceHandle(manager);

	for (i = 0; i < 2; i++, port++) {
		files[i] = open_port(&port);
		CHECK(files[i] != INVALID_HANDLE_VALUE, "%lu", i);
		ports[i] = port;
		CHECK(cmd.u.counts.legacy && cmd.u.counts.adapters == 2 && !strcmp(cmd.u.counts.argument, argument), "%lu %lu %s",
		      cmd.u.counts.legacy, cmd.u.counts.adapters, cmd.u.counts.argument);
	}
	CHECK(open_port(&port) == INVALID_HANDLE_VALUE);
	plug(files[1], 1, 0, 16384, 512, 0);
	if (wait_for_device(&GUID_DEVINTERFACE_DISK, 1, 0, &disk)) {
		CHECK(disk.address.PortNumber == ports[1], "%u %lu", disk.address.PortNumber, ports[1]);
		for (i = 0; i < sizeof(sector); i++)
			sector[i] = i;
		CHECK(transfer(disk.file, 512, sector, 512, TRUE));
		memset(sector, 0, sizeof(sector));
		CHECK(transfer(disk.file, 512, sector, 512, FALSE) && sector[77] == 77);
		CloseHandle(disk.file);
	}
	CloseHandle(files[0]);
	CloseHandle(files[1]);
	/* the driver has devices of the PnP manager now, and can't be stopped before they are gone */
	i = remove_devices();
	CHECK(i == 2, "%lu", i);
	wait_for_removal(&GUID_DEVINTERFACE_DISK, 1, 0);
	stop_service();
	port = 0;
	CHECK(open_port(&port) == INVALID_HANDLE_VALUE);
}

int main(void)
{
	remove_devices();
	copy_driver();
	install();
	if (adapter == INVALID_HANDLE_VALUE)
		return finish("scsi");
	RUN(test_adapter);
	RUN(test_inquiry);
	RUN(test_disk);
	RUN(test_cdrom);
	if (test_wanted("test_removal"))
		RUN(test_removal);
	else {
		remove_adapter();
		uninstall();
	}
	RUN(test_legacy);
	return finish("scsi");
}
