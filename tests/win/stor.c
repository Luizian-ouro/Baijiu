// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Storage adapters of drivers: installs one that has its disks in memory
 * (teststor.c), and checks what programs see of the adapter, the disks, their
 * partitions, and the file systems on them.
 *
 * All that this writes to, formats or partitions are disks whose vendor is
 * "LSW", see find_disk() and check_letter().
 */
#include "wintest.h"
#include <initguid.h>
#include <winioctl.h>
#include <ntddscsi.h>
#include <ntddcdrm.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <winsvc.h>
#include <dbt.h>
#include "isoimage.h"
#include "teststor.h"

#define DRIVER      "lswstor"
#define HARDWARE_ID "ROOT\\LSWSTOR"
#define DEVICE_NAME "LSW Test Storage Adapter"

DEFINE_GUID(adapter_class, 0x4d36e97b, 0xe325, 0x11ce, 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18);
DEFINE_GUID(basic_data, 0xebd0a0a2, 0xb9e5, 0x4433, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7);
DEFINE_GUID(linux_data, 0x0fc63daf, 0x8483, 0x4772, 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4);
DEFINE_GUID(disk_guid, 0x11223344, 0x5566, 0x7788, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x01);

#define IOCTL_PROCESS_SERVICE_IRP CTL_CODE(IOCTL_SCSI_BASE, 0x040e, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=SCSIAdapter\n"
	"ClassGuid={4d36e97b-e325-11ce-bfc1-08002be10318}\n"
	"Provider=%Provider%\n"
	"DriverVer=12/29/2026,1.0.0.0\n"
	"[Manufacturer]\n"
	"%Provider%=Models,NTamd64\n"
	"[Models.NTamd64]\n"
	"%DeviceName%=Install," HARDWARE_ID "\n"
	"[DestinationDirs]\n"
	"DefaultDestDir=12\n"
	"[Install.NT]\n"
	"CopyFiles=Files\n"
	"[Files]\n"
	DRIVER ".sys\n"
	"[Install.NT.Services]\n"
	"AddService=" DRIVER ",2,Service\n"
	"[Service]\n"
	"ServiceType=1\n"
	"StartType=3\n"
	"ErrorControl=1\n"
	"ServiceBinary=%12%\\" DRIVER ".sys\n"
	"LoadOrderGroup=SCSI Miniport\n"
	"AddReg=ServiceReg\n"
	"[ServiceReg]\n"
	"HKR,Parameters,BusType,0x00010001,0x0000000e\n"
	"[SourceDisksNames]\n"
	"1=%DeviceName%\n"
	"[SourceDisksFiles]\n"
	DRIVER ".sys=1\n"
	"[Strings]\n"
	"Provider=\"LSW\"\n"
	"DeviceName=\"" DEVICE_NAME "\"\n";

/***********************************************************************
 * installation, like in ks.c
 */

static HDEVINFO device_set;
static SP_DEVINFO_DATA device = { sizeof(device) };
static char inf_path[MAX_PATH];
static HANDLE adapter;

static void remove_old_devices(void)
{
	HDEVINFO set = SetupDiGetClassDevsA(&adapter_class, NULL, NULL, 0);
	SP_DEVINFO_DATA data = { sizeof(data) };
	char id[200];
	DWORD i;

	for (i = 0; SetupDiEnumDeviceInfo(set, i, &data); i++) {
		if (!SetupDiGetDeviceRegistryPropertyA(set, &data, SPDRP_HARDWAREID, NULL, (BYTE *)id, sizeof(id), NULL) ||
		    stricmp(id, HARDWARE_ID))
			continue;
		printf("removing a device that an earlier test has left\n");
		SetupDiCallClassInstaller(DIF_REMOVE, set, &data);
	}
	SetupDiDestroyDeviceInfoList(set);
}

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

static BOOL extended;

static ULONG command(struct teststor_command *cmd)
{
	DWORD size = 0;

	if (!ioctl(adapter, IOCTL_PROCESS_SERVICE_IRP, cmd, sizeof(*cmd), cmd, sizeof(*cmd), &size) || size != sizeof(*cmd))
		return ~0u;
	return cmd->result;
}

static struct teststor_command counts(void)
{
	struct teststor_command cmd = { TESTSTOR_COUNTS };

	CHECK(!command(&cmd));
	CHECK(!cmd.u.counts.no_extension, "%lu", cmd.u.counts.no_extension);
	return cmd;
}

static void plug(ULONG target, ULONG lun, ULONG sectors, ULONG sector_size, ULONG flags)
{
	struct teststor_command cmd = { TESTSTOR_PLUG, target, lun };

	cmd.u.plug.sectors = sectors;
	cmd.u.plug.sector_size = sector_size;
	cmd.u.plug.cdrom = !!(flags & 1);
	cmd.u.plug.removable = !!(flags & 2);
	cmd.u.plug.read_only = !!(flags & 4);
	cmd.u.plug.vpd = !!(flags & 8);
	CHECK(!command(&cmd), "%lu", cmd.result);
}

static void unplug(ULONG target, ULONG lun)
{
	struct teststor_command cmd = { TESTSTOR_UNPLUG, target, lun };

	CHECK(!command(&cmd), "%lu", cmd.result);
}

static void set_error(ULONG target, ULONG opcode, ULONG after, ULONG count, ULONG kind)
{
	struct teststor_command cmd = { TESTSTOR_ERROR, target };

	cmd.u.error.opcode = opcode;
	cmd.u.error.after = after;
	cmd.u.error.count = count;
	cmd.u.error.kind = kind;
	CHECK(!command(&cmd));
}

static void set_delay(ULONG delay)
{
	struct teststor_command cmd = { TESTSTOR_DELAY };

	cmd.u.delay.delay = delay;
	CHECK(!command(&cmd));
}

static void set_pause(ULONG delay)
{
	struct teststor_command cmd = { TESTSTOR_PAUSE };

	cmd.u.delay.delay = delay;
	CHECK(!command(&cmd));
}

static void install(void)
{
	char dir[MAX_PATH], path[MAX_PATH + 20], src[MAX_PATH], *p;
	char name[200] = "\\\\?\\GLOBALROOT";
	struct teststor_command cmd;
	BOOL reboot = 2, wow64 = FALSE;
	FILE *file;

	remove_old_devices();

	IsWow64Process(GetCurrentProcess(), &wow64);
	GetModuleFileNameA(NULL, src, sizeof(src));
	p = strrchr(src, '\\') + 1;
	sprintf(p, "teststor%s%d.sys", extended ? "x" : "", (int)sizeof(void *) * 8);
	GetTempPathA(sizeof(dir), dir);
	strcat(dir, DRIVER);
	CreateDirectoryA(dir, NULL);
	sprintf(path, "%s\\" DRIVER ".sys", dir);
	CHECK(CopyFileA(src, path, FALSE), "%s", src);
	sprintf(inf_path, "%s\\" DRIVER ".inf", dir);
	if (!(file = fopen(inf_path, "w")))
		return;
	fputs(inf, file);
	fclose(file);

	device_set = SetupDiCreateDeviceInfoList(&adapter_class, NULL);
	CHECK(SetupDiCreateDeviceInfoA(device_set, "LswTestStorage", &adapter_class, NULL, NULL, DICD_GENERATE_ID, &device));
	CHECK(SetupDiSetDeviceRegistryPropertyA(device_set, &device, SPDRP_HARDWAREID, (BYTE *)HARDWARE_ID "\0",
						sizeof(HARDWARE_ID "\0")));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, device_set, &device));
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, HARDWARE_ID, inf_path, INSTALLFLAG_FORCE, &reboot));
	CHECK(!reboot);

	/* how programs find the adapter that their driver has */
	CHECK(SetupDiGetDeviceRegistryPropertyA(device_set, &device, SPDRP_PHYSICAL_DEVICE_OBJECT_NAME, NULL,
						(BYTE *)name + strlen(name), sizeof(name) - strlen(name), NULL));
	adapter = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
			      FILE_FLAG_OVERLAPPED, NULL);
	CHECK(adapter != INVALID_HANDLE_VALUE, "%s", name);
	if (adapter == INVALID_HANDLE_VALUE)
		return;
	cmd = counts();
	CHECK(cmd.u.counts.find_adapter == 1 && cmd.u.counts.initialize == 1 && cmd.u.counts.passive == 1, "%lu %lu %lu",
	      cmd.u.counts.find_adapter, cmd.u.counts.initialize, cmd.u.counts.passive);
}

static void uninstall(void)
{
	SC_HANDLE manager, service;
	SERVICE_STATUS status = { 0 };
	char name[MAX_PATH], *p = NULL;
	int i;

	CloseHandle(adapter);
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
 * finding disks
 */

struct found {
	HANDLE file;
	DWORD number;
	DWORD instance;
	char path[300];
};

/* the disk or drive at an address of our adapter; nothing else has this vendor */
static BOOL find_device(const GUID *class, ULONG target, ULONG lun, struct found *found)
{
	char buffer[400], data[1024];
	SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail = (void *)buffer;
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	STORAGE_DEVICE_DESCRIPTOR *desc = (void *)data;
	STORAGE_PROPERTY_QUERY query = { StorageDeviceProperty };
	SP_DEVINFO_DATA info = { sizeof(info) };
	STORAGE_DEVICE_NUMBER number;
	SCSI_ADDRESS address;
	HDEVINFO set;
	BOOL ret = FALSE;
	int i;

	set = SetupDiGetClassDevsA(class, NULL, NULL, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
	for (i = 0; !ret && SetupDiEnumDeviceInterfaces(set, NULL, class, i, &iface); i++) {
		detail->cbSize = sizeof(*detail);
		if (!SetupDiGetDeviceInterfaceDetailA(set, &iface, detail, sizeof(buffer), NULL, &info))
			continue;
		/* only ask until it is known to be ours */
		found->file = CreateFileA(detail->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
					  FILE_FLAG_OVERLAPPED, NULL);
		if (found->file == INVALID_HANDLE_VALUE)
			continue;
		memset(data, 0, sizeof(data));
		if (ioctl(found->file, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), data, sizeof(data), NULL) &&
		    desc->VendorIdOffset && !strncmp(data + desc->VendorIdOffset, "LSW", 3) &&
		    ioctl(found->file, IOCTL_SCSI_GET_ADDRESS, NULL, 0, &address, sizeof(address), NULL) &&
		    address.TargetId == target && address.Lun == lun &&
		    ioctl(found->file, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &number, sizeof(number), NULL)) {
			found->number = number.DeviceNumber;
			found->instance = info.DevInst;
			strcpy(found->path, detail->DevicePath);
			ret = TRUE;
		}
		CloseHandle(found->file);
	}
	SetupDiDestroyDeviceInfoList(set);
	if (!ret)
		return FALSE;
	found->file = CreateFileA(found->path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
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

static BOOL wait_for_removal(const GUID *class, ULONG target, ULONG lun)
{
	struct found found;
	int i;

	for (i = 0; i < 100; i++) {
		if (!find_device(class, target, lun, &found))
			return TRUE;
		CloseHandle(found.file);
		Sleep(50);
	}
	CHECK(0, "device at %lu:%lu is still there", target, lun);
	return FALSE;
}

/* TRUE if a drive is a partition of this disk */
static BOOL check_letter(char letter, DWORD disk, DWORD partition)
{
	char name[] = "\\\\.\\?:";
	STORAGE_DEVICE_NUMBER number;
	HANDLE file;
	BOOL ret;

	name[4] = letter;
	file = CreateFileA(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
	if (file == INVALID_HANDLE_VALUE)
		return FALSE;
	ret = ioctl(file, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &number, sizeof(number), NULL) &&
	      number.DeviceNumber == disk && number.PartitionNumber == partition;
	CloseHandle(file);
	return ret;
}

static char find_letter(DWORD disk, DWORD partition)
{
	DWORD drives = GetLogicalDrives();
	int i;

	for (i = 0; i < 26; i++)
		if ((drives & (1 << i)) && GetDriveTypeA((char[]){ 'A' + i, ':', '\\', 0 }) != DRIVE_REMOTE &&
		    check_letter('A' + i, disk, partition))
			return 'A' + i;
	return 0;
}

static char wait_for_letter(DWORD disk, DWORD partition)
{
	char letter;
	int i;

	for (i = 0; i < 100; i++) {
		if ((letter = find_letter(disk, partition)))
			return letter;
		Sleep(50);
	}
	CHECK(0, "no letter for partition %lu of disk %lu", partition, disk);
	return 0;
}

static BOOL wait_letter_gone(char letter)
{
	int i;

	for (i = 0; i < 100; i++) {
		if (!(GetLogicalDrives() & (1 << (letter - 'A'))))
			return TRUE;
		Sleep(50);
	}
	CHECK(0, "%c: is still there", letter);
	return FALSE;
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
	struct teststor_command cmd = { TESTSTOR_FUNCTIONS }, waiting = { TESTSTOR_WAIT };
	struct { SRB_IO_CONTROL control; BYTE data[32]; } control;
	IO_SCSI_CAPABILITIES caps;
	char data[256];
	STORAGE_ADAPTER_DESCRIPTOR *desc = (void *)data;
	STORAGE_PROPERTY_QUERY query = { StorageAdapterProperty };
	OVERLAPPED ovl = { 0 };
	DWORD size, i;
	HANDLE file;
	BOOL ret;

	CHECK(!command(&cmd), "teststor.c:%lu", cmd.result);

	/* requests that programs leave there */
	ovl.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	ret = DeviceIoControl(adapter, IOCTL_PROCESS_SERVICE_IRP, &waiting, sizeof(waiting), &waiting, sizeof(waiting), NULL, &ovl);
	CHECK(!ret && GetLastError() == ERROR_IO_PENDING);
	CHECK(WaitForSingleObject(ovl.hEvent, 100) == WAIT_TIMEOUT);
	cmd.code = TESTSTOR_WAKE;
	CHECK(!command(&cmd));
	CHECK(GetOverlappedResult(adapter, &ovl, &size, TRUE) && size == sizeof(waiting) && waiting.result == 77, "%lu %lu", size,
	      waiting.result);
	CloseHandle(ovl.hEvent);
	CHECK(command(&cmd) == 1);
	cmd.target = 1000;
	CHECK(command(&cmd) == ~0u && GetLastError() == ERROR_INVALID_PARAMETER);

	memset(&control, 0, sizeof(control));
	control.control.HeaderLength = sizeof(control.control);
	memcpy(control.control.Signature, TESTSTOR_SIGNATURE, 8);
	control.control.Timeout = 10;
	control.control.ControlCode = TESTSTOR_ADD_ONE;
	control.control.Length = sizeof(control.data);
	for (i = 0; i < sizeof(control.data); i++)
		control.data[i] = i;
	size = 0;
	CHECK(ioctl(adapter, IOCTL_SCSI_MINIPORT, &control, sizeof(control), &control, sizeof(control), &size));
	CHECK(size == sizeof(control), "%lu", size);
	CHECK(control.control.ReturnCode == sizeof(control.data), "%lu", control.control.ReturnCode);
	for (i = 0; i < sizeof(control.data) && control.data[i] == i + 1; i++)
		;
	CHECK(i == sizeof(control.data), "%lu", i);
	control.control.ControlCode++;
	CHECK(!ioctl(adapter, IOCTL_SCSI_MINIPORT, &control, sizeof(control), &control, sizeof(control), &size));

	CHECK(ioctl(adapter, IOCTL_SCSI_GET_CAPABILITIES, NULL, 0, &caps, sizeof(caps), NULL));
	CHECK(caps.MaximumTransferLength == 256 * 1024 && caps.TaggedQueuing, "%lu", caps.MaximumTransferLength);
	CHECK(ioctl(adapter, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), data, sizeof(data), NULL));
	CHECK(desc->MaximumTransferLength == 256 * 1024 && desc->AlignmentMask == 3, "%lu %lu", desc->MaximumTransferLength,
	      desc->AlignmentMask);
	CHECK((BYTE)desc->BusType == 0xe, "%u", desc->BusType);

	/* the older name for it: \\.\ScsiN: */
	for (i = 0; i < 16; i++) {
		sprintf(data, "\\\\.\\Scsi%lu:", i);
		file = CreateFileA(data, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
		if (file == INVALID_HANDLE_VALUE)
			continue;
		control.control.ControlCode = TESTSTOR_ADD_ONE;
		ret = DeviceIoControl(file, IOCTL_SCSI_MINIPORT, &control, sizeof(control), &control, sizeof(control), &size, NULL);
		CloseHandle(file);
		if (ret)
			break;
	}
	CHECK(i < 16);
}

static BOOL has_id(const char *list, const char *id)
{
	for (; *list; list += strlen(list) + 1)
		if (!stricmp(list, id))
			return TRUE;
	return FALSE;
}

static void test_names(struct found *disk)
{
	SP_DEVINFO_DATA info = { sizeof(info) };
	char text[512], parent[200], own[200], expect[64];
	DEVINST inst;
	HDEVINFO set;
	ULONG size;
	HANDLE file;

	CHECK(!CM_Get_Device_IDA(disk->instance, text, sizeof(text), 0));
	CHECK(!strnicmp(text, "SCSI\\DISK&VEN_LSW&PROD_TEST_DISK\\", 33), "%s", text);
	set = SetupDiCreateDeviceInfoList(NULL, NULL);
	CHECK(SetupDiOpenDeviceInfoA(set, text, NULL, 0, &info));
	memset(text, 0, sizeof(text));
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &info, SPDRP_HARDWAREID, NULL, (BYTE *)text, sizeof(text), NULL));
	CHECK(!strcmp(text, "SCSI\\DiskLSW_____Test_disk_______1.0_"), "%s", text);
	CHECK(has_id(text, "SCSI\\DiskLSW_____Test_disk_______"));
	CHECK(has_id(text, "SCSI\\DiskLSW_____"));
	CHECK(has_id(text, "GenDisk"));
	memset(text, 0, sizeof(text));
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &info, SPDRP_COMPATIBLEIDS, NULL, (BYTE *)text, sizeof(text), NULL));
	CHECK(has_id(text, "SCSI\\Disk"), "%s", text);
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &info, SPDRP_FRIENDLYNAME, NULL, (BYTE *)text, sizeof(text), NULL));
	CHECK(!strcmp(text, "LSW Test disk SCSI Disk Device") || !strcmp(text, "LSW Test disk"), "%s", text);
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &info, SPDRP_CLASS, NULL, (BYTE *)text, sizeof(text), NULL));
	CHECK(!strcmp(text, "DiskDrive"), "%s", text);
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &info, SPDRP_SERVICE, NULL, (BYTE *)text, sizeof(text), NULL));
	CHECK(!stricmp(text, "disk"), "%s", text);
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &info, SPDRP_LOCATION_INFORMATION, NULL, (BYTE *)text, sizeof(text), NULL));
	CHECK(!strcmp(text, "Bus Number 0, Target Id 0, LUN 0"), "%s", text);
	size = 0;
	SetupDiDestroyDeviceInfoList(set);

	CHECK(!CM_Get_Parent(&inst, disk->instance, 0));
	CHECK(!CM_Get_Device_IDA(inst, parent, sizeof(parent), 0));
	CHECK(SetupDiGetDeviceInstanceIdA(device_set, &device, own, sizeof(own), &size));
	CHECK(!stricmp(parent, own), "%s, not %s", parent, own);

	sprintf(expect, "\\\\.\\PhysicalDrive%lu", disk->number);
	file = CreateFileA(expect, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
	CHECK(file != INVALID_HANDLE_VALUE, "%s", expect);
	CloseHandle(file);
}

static void test_disk_info(struct found *disk, ULONG sectors, BOOL vpd)
{
	union {
		DWORD values[4];
		char data[1024];
		STORAGE_DEVICE_DESCRIPTOR device;
		STORAGE_ADAPTER_DESCRIPTOR adapter;
		DEVICE_SEEK_PENALTY_DESCRIPTOR seek;
		DEVICE_TRIM_DESCRIPTOR trim;
		STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR alignment;
		STORAGE_DEVICE_ID_DESCRIPTOR id;
		SCSI_ADAPTER_BUS_INFO bus;
	} u;
	STORAGE_PROPERTY_QUERY query = { StorageDeviceProperty };
	GET_LENGTH_INFORMATION length;
	STORAGE_READ_CAPACITY capacity;
	DISK_GEOMETRY_EX *geometry = (void *)u.data;
	SCSI_ADDRESS address;
	STORAGE_DEVICE_NUMBER number;
	DWORD size = 0;
	int i;

	CHECK(ioctl(disk->file, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &length, sizeof(length), NULL));
	CHECK(length.Length.QuadPart == sectors * 512ull, "%lld", length.Length.QuadPart);
	CHECK(ioctl(disk->file, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, &u, sizeof(u), &size));
	CHECK(geometry->Geometry.BytesPerSector == 512 && geometry->Geometry.MediaType == FixedMedia, "%lu %u",
	      geometry->Geometry.BytesPerSector, geometry->Geometry.MediaType);
	CHECK(geometry->DiskSize.QuadPart == sectors * 512ull, "%lld", geometry->DiskSize.QuadPart);
	CHECK(geometry->Geometry.Cylinders.QuadPart * geometry->Geometry.TracksPerCylinder * geometry->Geometry.SectorsPerTrack <= sectors);
	CHECK(ioctl(disk->file, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &number, sizeof(number), NULL));
	CHECK(number.DeviceType == FILE_DEVICE_DISK && !number.PartitionNumber, "%lu %lu", number.DeviceType, number.PartitionNumber);
	CHECK(ioctl(disk->file, IOCTL_SCSI_GET_ADDRESS, NULL, 0, &address, sizeof(address), NULL));
	CHECK(address.Length == sizeof(address) && !address.PathId, "%lu %u", address.Length, address.PathId);

	memset(&u, 0, sizeof(u));
	CHECK(ioctl(disk->file, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &u, sizeof(u), &size));
	CHECK(u.device.Size <= size && !u.device.DeviceType && !u.device.RemovableMedia && u.device.CommandQueueing, "%lu %lu",
	      u.device.Size, size);
	CHECK(u.device.BusType == 0xe, "%u", u.device.BusType);
	CHECK(!strncmp(u.data + u.device.VendorIdOffset, "LSW", 3), "%s", u.data + u.device.VendorIdOffset);
	CHECK(!strncmp(u.data + u.device.ProductIdOffset, "Test disk", 9), "%s", u.data + u.device.ProductIdOffset);
	CHECK(!strncmp(u.data + u.device.ProductRevisionOffset, "1.0", 3), "%s", u.data + u.device.ProductRevisionOffset);
	if (vpd) {
		const char *serial = u.device.SerialNumberOffset ? u.data + u.device.SerialNumberOffset : "";

		CHECK(!strcmp(serial, "LSW-0010"), "%s", serial);
	} else {
		CHECK(!u.device.SerialNumberOffset || u.device.SerialNumberOffset == ~0u, "%lx", u.device.SerialNumberOffset);
	}
	/* only the size */
	CHECK(ioctl(disk->file, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &u, sizeof(STORAGE_DESCRIPTOR_HEADER), &size));
	CHECK(size == sizeof(STORAGE_DESCRIPTOR_HEADER) && u.device.Size > sizeof(STORAGE_DEVICE_DESCRIPTOR), "%lu %lu", size,
	      u.device.Size);
	query.PropertyId = StorageAdapterProperty;
	CHECK(ioctl(disk->file, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &u, sizeof(u), &size));
	CHECK(u.adapter.MaximumTransferLength == 256 * 1024, "%lu", u.adapter.MaximumTransferLength);

	query.PropertyId = StorageDeviceTrimProperty;
	CHECK(ioctl(disk->file, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &u, sizeof(u), &size));
	CHECK(size >= sizeof(u.trim) && !u.trim.TrimEnabled == !vpd, "%lu %u", size, u.trim.TrimEnabled);
	query.PropertyId = StorageAccessAlignmentProperty;
	CHECK(ioctl(disk->file, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &u, sizeof(u), &size));
	CHECK(u.alignment.BytesPerLogicalSector == 512 && u.alignment.BytesPerPhysicalSector == (vpd ? 4096 : 512), "%lu %lu",
	      u.alignment.BytesPerLogicalSector, u.alignment.BytesPerPhysicalSector);
	query.PropertyId = 48;	/* StorageDeviceIoCapabilityProperty: version, size, how many requests at once */
	CHECK(ioctl(disk->file, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &u, sizeof(u), &size));
	CHECK(size == 16 && u.values[1] == 16 && u.values[2] && u.values[3] >= u.values[2], "%lu %lu %lu", size, u.values[2],
	      u.values[3]);
	query.PropertyId = StorageDeviceIdProperty;
	memset(&u, 0, sizeof(u));
	if (vpd) {
		CHECK(ioctl(disk->file, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &u, sizeof(u), &size));
		CHECK(u.id.NumberOfIdentifiers == 1 && ((STORAGE_IDENTIFIER *)u.id.Identifiers)->IdentifierSize == 8 &&
		      ((STORAGE_IDENTIFIER *)u.id.Identifiers)->Identifier[0] == 0x30, "%lu", u.id.NumberOfIdentifiers);
	}
	/* does it have one, and one that doesn't exist */
	query.QueryType = PropertyExistsQuery;
	query.PropertyId = StorageDeviceProperty;
	CHECK(ioctl(disk->file, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), NULL, 0, &size));
	query.PropertyId = 9999;
	CHECK(!ioctl(disk->file, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), NULL, 0, &size));

	capacity.Version = sizeof(capacity);
	CHECK(ioctl(disk->file, IOCTL_STORAGE_READ_CAPACITY, NULL, 0, &capacity, sizeof(capacity), NULL));
	CHECK(capacity.DiskLength.QuadPart == sectors * 512ull && capacity.BlockLength == 512, "%lld %lu",
	      capacity.DiskLength.QuadPart, capacity.BlockLength);

	/* everything that an adapter has */
	memset(&u, 0, sizeof(u));
	CHECK(ioctl(adapter, IOCTL_SCSI_GET_INQUIRY_DATA, NULL, 0, &u, sizeof(u), &size));
	CHECK(u.bus.NumberOfBuses == 1 && u.bus.BusData[0].NumberOfLogicalUnits >= 1, "%u %u", u.bus.NumberOfBuses,
	      u.bus.BusData[0].NumberOfLogicalUnits);
	for (i = u.bus.BusData[0].InquiryDataOffset; i && i < sizeof(u) - 100;) {
		SCSI_INQUIRY_DATA *inquiry = (void *)(u.data + i);

		CHECK(!inquiry->PathId && inquiry->InquiryDataLength >= 36 && !memcmp(inquiry->InquiryData + 8, "LSW     ", 8));
		if (inquiry->TargetId == address.TargetId && inquiry->Lun == address.Lun) {
			CHECK(inquiry->DeviceClaimed);
			break;
		}
		i = inquiry->NextInquiryDataOffset;
	}
	CHECK(i, "not in the list");
}

static void test_pass_through(struct found *disk, ULONG target)
{
	struct { SCSI_PASS_THROUGH pass; UCHAR sense[32]; UCHAR data[512]; } buffered;
	struct { SCSI_PASS_THROUGH_DIRECT pass; UCHAR sense[32]; } direct;
	UCHAR *data = VirtualAlloc(NULL, 65536, MEM_COMMIT, PAGE_READWRITE);
	struct teststor_command cmd;
	DWORD size, time;

	memset(&buffered, 0, sizeof(buffered));
	buffered.pass.Length = sizeof(buffered.pass);
	buffered.pass.CdbLength = 6;
	buffered.pass.SenseInfoLength = sizeof(buffered.sense);
	buffered.pass.SenseInfoOffset = (char *)buffered.sense - (char *)&buffered;
	buffered.pass.DataIn = SCSI_IOCTL_DATA_IN;
	buffered.pass.DataTransferLength = 255;
	buffered.pass.DataBufferOffset = (char *)buffered.data - (char *)&buffered;
	buffered.pass.TimeOutValue = 5;
	buffered.pass.Cdb[0] = 0x12;
	buffered.pass.Cdb[4] = 255;
	CHECK(ioctl(disk->file, IOCTL_SCSI_PASS_THROUGH, &buffered, sizeof(buffered), &buffered, sizeof(buffered), &size));
	CHECK(!buffered.pass.ScsiStatus && buffered.pass.DataTransferLength == 36, "%u %lu", buffered.pass.ScsiStatus,
	      buffered.pass.DataTransferLength);
	CHECK(!memcmp(buffered.data + 8, "LSW     Test disk       1.0 ", 28));
	CHECK(size == buffered.pass.DataBufferOffset + 36, "%lu", size);

	/* the request works, the command doesn't */
	buffered.pass.Cdb[0] = 0xee;
	buffered.pass.DataTransferLength = 512;
	buffered.pass.SenseInfoLength = sizeof(buffered.sense);
	CHECK(ioctl(disk->file, IOCTL_SCSI_PASS_THROUGH, &buffered, sizeof(buffered), &buffered, sizeof(buffered), &size));
	CHECK(buffered.pass.ScsiStatus == 2 && !buffered.pass.DataTransferLength, "%u %lu", buffered.pass.ScsiStatus,
	      buffered.pass.DataTransferLength);
	CHECK((buffered.sense[0] & 0x7f) == 0x70 && (buffered.sense[2] & 0xf) == 5 && buffered.sense[12] == 0x20, "%x %x %x",
	      buffered.sense[0], buffered.sense[2], buffered.sense[12]);
	buffered.pass.Length = 10;
	CHECK(!ioctl(disk->file, IOCTL_SCSI_PASS_THROUGH, &buffered, sizeof(buffered), &buffered, sizeof(buffered), &size));

	memset(data, 0x5a, 65536);
	memset(&direct, 0, sizeof(direct));
	direct.pass.Length = sizeof(direct.pass);
	direct.pass.CdbLength = 10;
	direct.pass.SenseInfoLength = sizeof(direct.sense);
	direct.pass.SenseInfoOffset = (char *)direct.sense - (char *)&direct;
	direct.pass.DataIn = SCSI_IOCTL_DATA_OUT;
	direct.pass.DataTransferLength = 65536;
	direct.pass.DataBuffer = data;
	direct.pass.TimeOutValue = 5;
	direct.pass.Cdb[0] = 0x2a;
	direct.pass.Cdb[4] = 1;		/* sector 256 */
	direct.pass.Cdb[8] = 128;
	CHECK(ioctl(disk->file, IOCTL_SCSI_PASS_THROUGH_DIRECT, &direct, sizeof(direct), &direct, sizeof(direct), &size));
	CHECK(!direct.pass.ScsiStatus && direct.pass.DataTransferLength == 65536, "%u %lu", direct.pass.ScsiStatus,
	      direct.pass.DataTransferLength);
	memset(data, 0, 65536);
	CHECK(transfer(disk->file, 256 * 512, data, 65536, FALSE));
	CHECK(data[0] == 0x5a && data[65535] == 0x5a && !memcmp(data, data + 1, 65535));
	memset(data, 0, 65536);
	CHECK(transfer(disk->file, 256 * 512, data, 65536, TRUE));

	/* the driver has lost it, and gets the bus reset after the time that the program has given */
	counts();
	set_error(target, 0x28, 0, 1, TESTSTOR_ERROR_LOST);
	direct.pass.DataIn = SCSI_IOCTL_DATA_IN;
	direct.pass.DataTransferLength = 512;
	direct.pass.TimeOutValue = 1;
	direct.pass.Cdb[0] = 0x28;
	direct.pass.Cdb[8] = 1;
	time = GetTickCount();
	CHECK(!ioctl(disk->file, IOCTL_SCSI_PASS_THROUGH_DIRECT, &direct, sizeof(direct), &direct, sizeof(direct), &size));
	time = GetTickCount() - time;
	CHECK(time > 800 && time < 8000, "%lu", time);
	cmd = counts();
	CHECK(cmd.u.counts.bus_resets == 1, "%lu", cmd.u.counts.bus_resets);
	CHECK(transfer(disk->file, 0, data, 512, FALSE));
	VirtualFree(data, 0, MEM_RELEASE);
}

static void test_transfers(struct found *disk, ULONG target, ULONG sectors)
{
	enum { SIZE = 2 << 20, PARALLEL = 8 };
	BYTE *data = VirtualAlloc(NULL, SIZE, MEM_COMMIT, PAGE_READWRITE);
	BYTE *copy = VirtualAlloc(NULL, SIZE, MEM_COMMIT, PAGE_READWRITE);
	OVERLAPPED ovl[PARALLEL] = { { 0 } };
	struct teststor_command cmd;
	DWORD i, done, time;

	for (i = 0; i < SIZE / 4; i++)
		((DWORD *)data)[i] = i * 0x01000193 + 7;
	counts();
	/* more than the adapter can do at once */
	CHECK(transfer(disk->file, 1 << 20, data, SIZE, TRUE));
	CHECK(transfer(disk->file, 1 << 20, copy, SIZE, FALSE));
	CHECK(!memcmp(data, copy, SIZE));
	cmd = counts();
	CHECK(cmd.u.counts.largest == 256 * 1024 && cmd.u.counts.start_io == 16, "%lu %lu", cmd.u.counts.largest, cmd.u.counts.start_io);
	/* only whole sectors that exist */
	CHECK(!transfer(disk->file, 0, copy, 100, FALSE) && GetLastError() == ERROR_INVALID_PARAMETER);
	CHECK(!transfer(disk->file, 100, copy, 512, FALSE) && GetLastError() == ERROR_INVALID_PARAMETER);
	CHECK(!transfer(disk->file, sectors * 512ull, copy, 512, FALSE));
	CHECK(transfer(disk->file, (sectors - 1) * 512ull, copy, 512, FALSE));

	/* several at the same time, that end in another order */
	set_delay(20);
	memset(copy, 0, SIZE);
	for (i = 0; i < PARALLEL; i++) {
		ovl[i].hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		ovl[i].Offset = (1 << 20) + i * 65536;
		CHECK(!ReadFile(disk->file, copy + i * 65536, 65536, NULL, &ovl[i]) && GetLastError() == ERROR_IO_PENDING);
	}
	for (i = 0; i < PARALLEL; i++) {
		CHECK(GetOverlappedResult(disk->file, &ovl[i], &done, TRUE) && done == 65536, "%lu", done);
		CloseHandle(ovl[i].hEvent);
	}
	CHECK(!memcmp(data, copy, PARALLEL * 65536));
	cmd = counts();
	CHECK(cmd.u.counts.at_once > 1, "%lu", cmd.u.counts.at_once);
	set_delay(0);

	/* what waits goes on when the adapter wants it, not some time later */
	for (i = time = 0; i < PARALLEL; i++) {
		set_pause(60000);
		ovl[i].hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		CHECK(!ReadFile(disk->file, copy, 65536, NULL, &ovl[i]) && GetLastError() == ERROR_IO_PENDING);
		CHECK(WaitForSingleObject(ovl[i].hEvent, 50) == WAIT_TIMEOUT);
		done = GetTickCount();
		set_pause(0);
		CHECK(!WaitForSingleObject(ovl[i].hEvent, 5000));
		time += GetTickCount() - done;
		CloseHandle(ovl[i].hEvent);
	}
	CHECK(time < PARALLEL * 200, "%lu ms", time);

	/* a disk without a cache doesn't have to do anything */
	CHECK(FlushFileBuffers(disk->file));
	cmd = counts();
	CHECK(!cmd.u.counts.flushes, "%lu", cmd.u.counts.flushes);

	/* errors that go away */
	set_error(target, 0x28, 0, 2, TESTSTOR_ERROR_BUSY);
	CHECK(transfer(disk->file, 1 << 20, copy, 512, FALSE) && !memcmp(data, copy, 512));
	set_error(target, 0x28, 0, 1, TESTSTOR_ERROR_ATTENTION);
	CHECK(transfer(disk->file, 1 << 20, copy, 512, FALSE) && !memcmp(data, copy, 512));
	set_error(target, 0x28, 0, 1, TESTSTOR_ERROR_ABORTED);
	CHECK(transfer(disk->file, 1 << 20, copy, 512, FALSE) && !memcmp(data, copy, 512));
	/* one that doesn't, in the middle */
	set_error(target, 0x28, 2, 100, TESTSTOR_ERROR_MEDIUM);
	CHECK(!transfer(disk->file, 1 << 20, copy, SIZE, FALSE) && GetLastError() == ERROR_CRC);
	set_error(target, 0x28, 0, 0, 0);
	CHECK(transfer(disk->file, 1 << 20, copy, 512, FALSE));

	memset(data, 0, SIZE);
	CHECK(transfer(disk->file, 1 << 20, data, SIZE, TRUE));
	VirtualFree(data, 0, MEM_RELEASE);
	VirtualFree(copy, 0, MEM_RELEASE);
}

/* only the sectors of whole descriptors are zero afterwards */
static void test_trim(struct found *disk)
{
	struct { DEVICE_MANAGE_DATA_SET_ATTRIBUTES attr; DEVICE_DATA_SET_RANGE range[2]; } trim;
	BYTE *data = VirtualAlloc(NULL, 65536, MEM_COMMIT, PAGE_READWRITE);
	struct teststor_command cmd;

	memset(data, 0xcc, 65536);
	CHECK(transfer(disk->file, 0x100000, data, 65536, TRUE));
	counts();
	memset(&trim, 0, sizeof(trim));
	trim.attr.Size = sizeof(trim.attr);
	trim.attr.Action = DeviceDsmAction_Trim;
	trim.attr.DataSetRangesOffset = (char *)trim.range - (char *)&trim;
	trim.attr.DataSetRangesLength = sizeof(trim.range);
	trim.range[0].StartingOffset = 0x100000;
	trim.range[0].LengthInBytes = 4096;
	trim.range[1].StartingOffset = 0x102000;
	trim.range[1].LengthInBytes = 8192;
	CHECK(ioctl(disk->file, IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES, &trim, sizeof(trim), NULL, 0, NULL));
	cmd = counts();
	CHECK(cmd.u.counts.unmapped == 24, "%lu", cmd.u.counts.unmapped);
	CHECK(transfer(disk->file, 0x100000, data, 65536, FALSE));
	CHECK(!data[0] && !data[4095] && data[4096] == 0xcc && data[8191] == 0xcc && !data[8192] && !data[16383] && data[16384] == 0xcc);
	memset(data, 0, 65536);
	CHECK(transfer(disk->file, 0x100000, data, 65536, TRUE));
	VirtualFree(data, 0, MEM_RELEASE);
}

union layout {
	DRIVE_LAYOUT_INFORMATION_EX info;
	BYTE data[sizeof(DRIVE_LAYOUT_INFORMATION_EX) + 15 * sizeof(PARTITION_INFORMATION_EX)];
};

static int format_drive(char letter, const char *fs, const char *label)
{
	char command[MAX_PATH + 100], system[MAX_PATH];
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	DWORD code = ~0u;
	HANDLE null = CreateFileA("NUL", GENERIC_WRITE, 0, &(SECURITY_ATTRIBUTES){ sizeof(SECURITY_ATTRIBUTES), NULL, TRUE },
				  OPEN_EXISTING, 0, NULL);

	GetSystemDirectoryA(system, sizeof(system));
	sprintf(command, "%s\\format.com %c: /fs:%s /v:%s /q /y", system, letter, fs, label);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdOutput = si.hStdError = null;
	if (CreateProcessA(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
		WaitForSingleObject(pi.hProcess, INFINITE);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	}
	CloseHandle(null);
	return code;
}

static BOOL write_file(char letter, const char *name, const char *text)
{
	char path[MAX_PATH];
	DWORD done;
	HANDLE file;
	BOOL ret;

	sprintf(path, "%c:\\%s", letter, name);
	file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	if (file == INVALID_HANDLE_VALUE)
		return FALSE;
	ret = WriteFile(file, text, strlen(text), &done, NULL);
	return CloseHandle(file) && ret;
}

static BOOL check_file(char letter, const char *name, const char *text)
{
	char path[MAX_PATH], data[200] = "";
	DWORD done = 0;
	HANDLE file;

	sprintf(path, "%c:\\%s", letter, name);
	file = CreateFileA(path, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
	if (file == INVALID_HANDLE_VALUE)
		return FALSE;
	ReadFile(file, data, sizeof(data) - 1, &done, NULL);
	CloseHandle(file);
	return !strcmp(data, text);
}

static HANDLE open_volume(char letter)
{
	return CreateFileA((char[]){ '\\', '\\', '.', '\\', letter, ':', 0 }, GENERIC_READ | GENERIC_WRITE,
			   FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
}

/* one that has everything after the first megabyte */
static void create_partition(struct found *disk, ULONG sectors, DWORD signature)
{
	CREATE_DISK create = { PARTITION_STYLE_MBR };
	union layout layout = {{ PARTITION_STYLE_MBR, 4 }};
	PARTITION_INFORMATION_EX *part = layout.info.PartitionEntry;

	create.Mbr.Signature = layout.info.Mbr.Signature = signature;
	part->StartingOffset.QuadPart = 1 << 20;
	part->PartitionLength.QuadPart = sectors * 512ull - (1 << 20);
	part->Mbr.PartitionType = PARTITION_IFS;
	part->RewritePartition = TRUE;
	CHECK(ioctl(disk->file, IOCTL_DISK_CREATE_DISK, &create, sizeof(create), NULL, 0, NULL));
	CHECK(ioctl(disk->file, IOCTL_DISK_SET_DRIVE_LAYOUT_EX, &layout, sizeof(layout), NULL, 0, NULL));
}

static void test_mbr(struct found *disk, ULONG sectors)
{
	CREATE_DISK create = { PARTITION_STYLE_MBR };
	union layout layout, copy;
	PARTITION_INFORMATION_EX *part = layout.info.PartitionEntry;
	VOLUME_DISK_EXTENTS extents;
	PARTITION_INFORMATION_EX info;
	char volume[100], letters[2], path[MAX_PATH], fs[32], label[32];
	STORAGE_DEVICE_NUMBER number;
	GET_LENGTH_INFORMATION length;
	DWORD size, i;
	BYTE sector[512];
	HANDLE file;

	memset(&copy, 0, sizeof(copy));
	CHECK(ioctl(disk->file, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, &copy, sizeof(copy), &size));
	CHECK(copy.info.PartitionStyle == PARTITION_STYLE_RAW && !copy.info.PartitionCount, "%lu %lu", copy.info.PartitionStyle,
	      copy.info.PartitionCount);

	create.Mbr.Signature = 0x5753a001;
	CHECK(ioctl(disk->file, IOCTL_DISK_CREATE_DISK, &create, sizeof(create), NULL, 0, NULL));
	memset(&layout, 0, sizeof(layout));
	layout.info.PartitionStyle = PARTITION_STYLE_MBR;
	layout.info.PartitionCount = 4;
	layout.info.Mbr.Signature = create.Mbr.Signature;
	for (i = 0; i < 4; i++)
		part[i].RewritePartition = TRUE;
	part[0].StartingOffset.QuadPart = 1 << 20;
	part[0].PartitionLength.QuadPart = 16 << 20;
	part[0].Mbr.PartitionType = PARTITION_FAT_16;
	part[0].Mbr.BootIndicator = TRUE;
	part[1].StartingOffset.QuadPart = 20 << 20;
	part[1].PartitionLength.QuadPart = 24 << 20;
	part[1].Mbr.PartitionType = PARTITION_IFS;
	/* one of Linux has no letter */
	part[2].StartingOffset.QuadPart = 44 << 20;
	part[2].PartitionLength.QuadPart = 1 << 20;
	part[2].Mbr.PartitionType = 0x83;
	CHECK(ioctl(disk->file, IOCTL_DISK_SET_DRIVE_LAYOUT_EX, &layout, sizeof(layout), NULL, 0, NULL));
	CHECK(ioctl(disk->file, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, NULL));

	/* what others would find */
	CHECK(transfer(disk->file, 0, sector, 512, FALSE));
	CHECK(sector[510] == 0x55 && sector[511] == 0xaa && *(DWORD *)(sector + 440) == create.Mbr.Signature);
	CHECK(sector[446] == 0x80 && sector[450] == PARTITION_FAT_16 && *(DWORD *)(sector + 454) == 2048 &&
	      *(DWORD *)(sector + 458) == 32768);
	CHECK(!sector[462] && sector[466] == PARTITION_IFS && *(DWORD *)(sector + 470) == 40960);

	memset(&copy, 0, sizeof(copy));
	CHECK(ioctl(disk->file, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, &copy, sizeof(copy), &size));
	CHECK(copy.info.PartitionStyle == PARTITION_STYLE_MBR && copy.info.PartitionCount == 4 &&
	      copy.info.Mbr.Signature == create.Mbr.Signature, "%lu %lu %lx", copy.info.PartitionStyle, copy.info.PartitionCount,
	      copy.info.Mbr.Signature);
	for (i = 0; i < 3; i++) {
		CHECK(copy.info.PartitionEntry[i].PartitionNumber == i + 1 &&
		      copy.info.PartitionEntry[i].StartingOffset.QuadPart == part[i].StartingOffset.QuadPart &&
		      copy.info.PartitionEntry[i].PartitionLength.QuadPart == part[i].PartitionLength.QuadPart &&
		      copy.info.PartitionEntry[i].Mbr.PartitionType == part[i].Mbr.PartitionType, "%lu: %lu", i,
		      copy.info.PartitionEntry[i].PartitionNumber);
	}
	CHECK(copy.info.PartitionEntry[0].Mbr.RecognizedPartition && !copy.info.PartitionEntry[2].Mbr.RecognizedPartition);
	CHECK(copy.info.PartitionEntry[0].Mbr.HiddenSectors == 2048, "%lu", copy.info.PartitionEntry[0].Mbr.HiddenSectors);
	/* a buffer without room for all */
	CHECK(!ioctl(disk->file, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, &copy, sizeof(copy.info), &size) &&
	      GetLastError() == ERROR_INSUFFICIENT_BUFFER);

	for (i = 0; i < 2; i++) {
		if (!(letters[i] = wait_for_letter(disk->number, i + 1)))
			return;
		sprintf(path, "%c:\\", letters[i]);
		CHECK(GetDriveTypeA(path) == DRIVE_FIXED, "%u", GetDriveTypeA(path));
		CHECK(!GetVolumeInformationA(path, NULL, 0, NULL, NULL, NULL, NULL, 0) && GetLastError() == ERROR_UNRECOGNIZED_VOLUME);
	}
	CHECK(!find_letter(disk->number, 3));

	sprintf(path, "\\\\.\\Harddisk%luPartition3", disk->number);
	file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
	CHECK(file != INVALID_HANDLE_VALUE, "%s", path);
	CHECK(ioctl(file, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &length, sizeof(length), NULL));
	CHECK(length.Length.QuadPart == 1 << 20, "%lld", length.Length.QuadPart);
	CloseHandle(file);

	file = open_volume(letters[1]);
	CHECK(file != INVALID_HANDLE_VALUE);
	memset(&extents, 0, sizeof(extents));
	CHECK(ioctl(file, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &extents, sizeof(extents), &size));
	CHECK(extents.NumberOfDiskExtents == 1 && extents.Extents[0].DiskNumber == disk->number &&
	      extents.Extents[0].StartingOffset.QuadPart == 20 << 20 && extents.Extents[0].ExtentLength.QuadPart == 24 << 20,
	      "%lu %lu %lld", extents.NumberOfDiskExtents, extents.Extents[0].DiskNumber, extents.Extents[0].StartingOffset.QuadPart);
	CHECK(ioctl(file, IOCTL_DISK_GET_PARTITION_INFO_EX, NULL, 0, &info, sizeof(info), &size));
	CHECK(info.PartitionStyle == PARTITION_STYLE_MBR && info.PartitionNumber == 2 && info.StartingOffset.QuadPart == 20 << 20 &&
	      info.Mbr.PartitionType == PARTITION_IFS, "%u %lu %lld %u", info.PartitionStyle, info.PartitionNumber,
	      info.StartingOffset.QuadPart, info.Mbr.PartitionType);
	CHECK(ioctl(file, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &number, sizeof(number), NULL));
	CHECK(number.DeviceNumber == disk->number && number.PartitionNumber == 2);
	CloseHandle(file);

	CHECK(!format_drive(letters[0], "FAT", "FIRST"));
	CHECK(!format_drive(letters[1], "NTFS", "Second"));
	for (i = 0; i < 2; i++) {
		sprintf(path, "%c:\\", letters[i]);
		CHECK(GetVolumeInformationA(path, label, sizeof(label), NULL, NULL, NULL, fs, sizeof(fs)));
		CHECK(!strcmp(fs, i ? "NTFS" : "FAT") && !strcmp(label, i ? "Second" : "FIRST"), "%s %s", fs, label);
		CHECK(GetVolumeNameForVolumeMountPointA(path, volume, sizeof(volume)));
		CHECK(!strncmp(volume, "\\\\?\\Volume{", 11), "%s", volume);
		CHECK(write_file(letters[i], "file.txt", i ? "on the second one" : "on the first one"));
		file = open_volume(letters[i]);
		CHECK(FlushFileBuffers(file));
		CloseHandle(file);
	}
	/* the boot sector is where it belongs */
	CHECK(transfer(disk->file, 20 << 20, sector, 512, FALSE) && !memcmp(sector + 3, "NTFS    ", 8));

	/* it disappears, and comes back, at another place too */
	CloseHandle(disk->file);
	unplug(0, 0);
	CHECK(wait_letter_gone(letters[0]) && wait_letter_gone(letters[1]));
	CHECK(wait_for_removal(&GUID_DEVINTERFACE_DISK, 0, 0));
	plug(0, 0, sectors, 512, 0);
	if (!wait_for_device(&GUID_DEVINTERFACE_DISK, 0, 0, disk))
		return;
	for (i = 0; i < 2; i++) {
		char letter = wait_for_letter(disk->number, i + 1);

		CHECK(letter == letters[i], "%c, not %c", letter, letters[i]);
		if (letter)
			CHECK(check_file(letter, "file.txt", i ? "on the second one" : "on the first one"));
	}

	/* changes while a partition is in use don't touch the others */
	sprintf(path, "%c:\\file.txt", letters[1]);
	file = CreateFileA(path, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	memset(&part[0], 0, sizeof(part[0]));
	part[0].RewritePartition = TRUE;
	CHECK(ioctl(disk->file, IOCTL_DISK_SET_DRIVE_LAYOUT_EX, &layout, sizeof(layout), NULL, 0, NULL));
	CHECK(wait_letter_gone(letters[0]));
	CHECK(ReadFile(file, path, 6, &size, NULL) && size == 6 && !memcmp(path, "on the", 6));
	CloseHandle(file);
	CHECK(check_file(letters[1], "file.txt", "on the second one"));
	CHECK(ioctl(disk->file, IOCTL_DISK_DELETE_DRIVE_LAYOUT, NULL, 0, NULL, 0, NULL));
	CHECK(wait_letter_gone(letters[1]));
}

static void test_gpt(struct found *disk, ULONG sectors)
{
	CREATE_DISK create = { PARTITION_STYLE_GPT };
	union layout layout, copy;
	PARTITION_INFORMATION_EX *part = layout.info.PartitionEntry;
	BYTE sector[512];
	DWORD size, i;
	HANDLE file;
	char letter;

	create.Gpt.DiskId = disk_guid;
	create.Gpt.MaxPartitionCount = 128;
	CHECK(ioctl(disk->file, IOCTL_DISK_CREATE_DISK, &create, sizeof(create), NULL, 0, NULL));
	memset(&layout, 0, sizeof(layout));
	layout.info.PartitionStyle = PARTITION_STYLE_GPT;
	layout.info.PartitionCount = 3;
	layout.info.Gpt.DiskId = disk_guid;
	layout.info.Gpt.StartingUsableOffset.QuadPart = 34 * 512;
	layout.info.Gpt.UsableLength.QuadPart = (sectors - 67) * 512ull;
	layout.info.Gpt.MaxPartitionCount = 128;
	for (i = 0; i < 3; i++) {
		part[i].PartitionStyle = PARTITION_STYLE_GPT;
		part[i].StartingOffset.QuadPart = (1 + 20 * i) << 20;
		part[i].PartitionLength.QuadPart = 20 << 20;
		part[i].RewritePartition = TRUE;
		part[i].Gpt.PartitionType = basic_data;
		part[i].Gpt.PartitionId = disk_guid;
		part[i].Gpt.PartitionId.Data1 = i + 1;
		swprintf(part[i].Gpt.Name, 36, L"Partition %lu", i + 1);
	}
	part[1].Gpt.Attributes = 0x8000000000000000ull;	/* no letter */
	part[2].Gpt.PartitionType = linux_data;
	CHECK(ioctl(disk->file, IOCTL_DISK_SET_DRIVE_LAYOUT_EX, &layout, sizeof(layout), NULL, 0, NULL));

	memset(&copy, 0, sizeof(copy));
	CHECK(ioctl(disk->file, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, &copy, sizeof(copy), &size));
	CHECK(copy.info.PartitionStyle == PARTITION_STYLE_GPT && copy.info.PartitionCount == 3 &&
	      IsEqualGUID(&copy.info.Gpt.DiskId, &disk_guid) && copy.info.Gpt.MaxPartitionCount == 128, "%lu %lu",
	      copy.info.PartitionStyle, copy.info.PartitionCount);
	CHECK(copy.info.Gpt.StartingUsableOffset.QuadPart == 34 * 512 &&
	      copy.info.Gpt.UsableLength.QuadPart == (sectors - 67) * 512ull, "%lld %lld", copy.info.Gpt.StartingUsableOffset.QuadPart,
	      copy.info.Gpt.UsableLength.QuadPart);
	for (i = 0; i < 3; i++) {
		CHECK(copy.info.PartitionEntry[i].PartitionNumber == i + 1 &&
		      copy.info.PartitionEntry[i].StartingOffset.QuadPart == part[i].StartingOffset.QuadPart &&
		      !memcmp(&copy.info.PartitionEntry[i].Gpt, &part[i].Gpt, sizeof(part[i].Gpt)), "%lu", i);
	}
	CHECK(transfer(disk->file, 512, sector, 512, FALSE) && !memcmp(sector, "EFI PART", 8));
	CHECK(transfer(disk->file, (sectors - 1) * 512ull, sector, 512, FALSE) && !memcmp(sector, "EFI PART", 8));
	CHECK(transfer(disk->file, 0, sector, 512, FALSE) && sector[450] == 0xee && sector[510] == 0x55);

	letter = wait_for_letter(disk->number, 1);
	CHECK(!find_letter(disk->number, 2) && !find_letter(disk->number, 3));
	if (!letter)
		return;
	CHECK(!format_drive(letter, "exFAT", "third"));
	CHECK(write_file(letter, "x.txt", "exFAT"));

	/* a program that images disks: takes the volume for itself, and then writes the whole disk */
	file = open_volume(letter);
	CHECK(ioctl(file, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, NULL));
	CHECK(ioctl(file, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, NULL));
	CloseHandle(file);
	CHECK(check_file(letter, "x.txt", "exFAT"));

	/* a damaged first table: the second one is still there */
	memset(sector, 0, sizeof(sector));
	CHECK(transfer(disk->file, 512, sector, 512, TRUE));
	CHECK(ioctl(disk->file, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, NULL));
	memset(&copy, 0, sizeof(copy));
	CHECK(ioctl(disk->file, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, &copy, sizeof(copy), &size));
	CHECK(copy.info.PartitionStyle == PARTITION_STYLE_GPT && copy.info.PartitionCount == 3, "%lu %lu", copy.info.PartitionStyle,
	      copy.info.PartitionCount);
	CHECK(check_file(letter, "x.txt", "exFAT"));

	CHECK(ioctl(disk->file, IOCTL_DISK_DELETE_DRIVE_LAYOUT, NULL, 0, NULL, 0, NULL));
	CHECK(wait_letter_gone(letter));
}

static void test_disk(void)
{
	const ULONG sectors = 64 * 2048;
	struct teststor_command cmd;
	struct found disk;

	counts();
	plug(0, 0, sectors, 512, 0);
	if (!wait_for_device(&GUID_DEVINTERFACE_DISK, 0, 0, &disk))
		return;
	cmd = counts();
	CHECK(cmd.u.counts.units_started == 1, "%lu", cmd.u.counts.units_started);
	test_names(&disk);
	test_disk_info(&disk, sectors, FALSE);
	test_transfers(&disk, 0, sectors);
	test_pass_through(&disk, 0);
	test_mbr(&disk, sectors);
	test_gpt(&disk, sectors);
	CloseHandle(disk.file);
	unplug(0, 0);
	CHECK(wait_for_removal(&GUID_DEVINTERFACE_DISK, 0, 0));
	cmd = counts();
	CHECK(cmd.u.counts.units_removed >= 1, "%lu", cmd.u.counts.units_removed);
}

/* a disk that can do more, a second unit of the same target, without a partition table */
static void test_more_disks(void)
{
	const ULONG sectors = 16 * 2048;
	struct teststor_command cmd, medium = { TESTSTOR_MEDIUM, 1, 1 };
	struct found disk, second;
	char letter, letter2;
	HANDLE file;
	BYTE sector[4096];

	plug(1, 0, sectors, 512, 8);
	plug(1, 1, sectors / 8, 4096, 2);
	if (!wait_for_device(&GUID_DEVINTERFACE_DISK, 1, 0, &disk) || !wait_for_device(&GUID_DEVINTERFACE_DISK, 1, 1, &second))
		return;
	CHECK(disk.number != second.number);
	test_disk_info(&disk, sectors, TRUE);
	test_trim(&disk);
	CHECK(FlushFileBuffers(disk.file));
	cmd = counts();
	CHECK(cmd.u.counts.flushes == 1, "%lu", cmd.u.counts.flushes);

	/* something with a file system instead of partitions, as on a USB stick */
	letter2 = wait_for_letter(second.number, 1);
	if (letter2) {
		char root[] = { letter2, ':', '\\', 0 };
		DWORD per_cluster, per_sector, free, total;

		CHECK(GetDriveTypeA(root) == DRIVE_REMOVABLE, "%u", GetDriveTypeA(root));
		CHECK(!format_drive(letter2, "FAT", "BIG"));
		CHECK(GetDiskFreeSpaceA(root, &per_cluster, &per_sector, &free, &total) && per_sector == 4096, "%lu", per_sector);
		CHECK(write_file(letter2, "big.txt", "sectors of 4096 bytes"));
		CHECK(check_file(letter2, "big.txt", "sectors of 4096 bytes"));
		CHECK(!transfer(second.file, 0, sector, 512, FALSE) && transfer(second.file, 0, sector, 4096, FALSE));
		CHECK(sector[510] == 0x55 && sector[0] == 0xeb, "%x %x", sector[510], sector[0]);

		/* out of the drive for a while */
		CHECK(!command(&medium));
		CHECK(!check_file(letter2, "big.txt", "sectors of 4096 bytes") && GetLastError() == ERROR_NOT_READY);
		medium.u.medium.present = 1;
		CHECK(!command(&medium));
		CHECK(check_file(letter2, "big.txt", "sectors of 4096 bytes"));
	}
	letter = find_letter(disk.number, 1);

	/* gone while a program has files open there: it gets errors, and nothing hangs */
	if (letter2) {
		char path[] = "?:\\big.txt";
		DWORD done;

		path[0] = letter2;
		file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, NULL);
		CHECK(file != INVALID_HANDLE_VALUE);
		unplug(1, 1);
		CHECK(wait_letter_gone(letter2));
		CHECK(!transfer(second.file, 0, sector, 4096, FALSE));
		CHECK(!ReadFile(file, VirtualAlloc(NULL, 4096, MEM_COMMIT, PAGE_READWRITE), 4096, &done, NULL));
		CloseHandle(file);
	}
	CloseHandle(second.file);
	CloseHandle(disk.file);
	unplug(1, 0);
	CHECK(wait_for_removal(&GUID_DEVINTERFACE_DISK, 1, 0) && wait_for_removal(&GUID_DEVINTERFACE_DISK, 1, 1));
	if (letter)
		CHECK(wait_letter_gone(letter));
}

static void test_read_only(void)
{
	const ULONG sectors = 16 * 2048;
	struct found disk;
	char letter;
	BYTE sector[512];

	/* written to first */
	plug(1, 0, sectors, 512, 0);
	if (!wait_for_device(&GUID_DEVINTERFACE_DISK, 1, 0, &disk))
		return;
	create_partition(&disk, sectors, 0x5753a002);
	if ((letter = wait_for_letter(disk.number, 1))) {
		CHECK(!format_drive(letter, "NTFS", "ro"));
		CHECK(write_file(letter, "ro.txt", "can't be changed"));
		CHECK(FlushFileBuffers(disk.file));
	}
	/* like a program that wants the disk back: nothing may be lost */
	{
		HANDLE file = open_volume(letter);

		CHECK(ioctl(file, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, NULL));
		CHECK(ioctl(file, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, NULL));
		CloseHandle(disk.file);
		unplug(1, 0);
		CHECK(wait_letter_gone(letter));
		CloseHandle(file);
	}
	CHECK(wait_for_removal(&GUID_DEVINTERFACE_DISK, 1, 0));
	plug(1, 0, sectors, 512, 4);
	if (!wait_for_device(&GUID_DEVINTERFACE_DISK, 1, 0, &disk))
		return;
	letter = wait_for_letter(disk.number, 1);
	CHECK(!ioctl(disk.file, IOCTL_DISK_IS_WRITABLE, NULL, 0, NULL, 0, NULL) && GetLastError() == ERROR_WRITE_PROTECT);
	CHECK(transfer(disk.file, 0, sector, 512, FALSE));
	CHECK(!transfer(disk.file, 0, sector, 512, TRUE) && GetLastError() == ERROR_WRITE_PROTECT);
	if (letter) {
		CHECK(check_file(letter, "ro.txt", "can't be changed"));
		CHECK(!write_file(letter, "new.txt", "") && GetLastError() == ERROR_WRITE_PROTECT);
	}
	CloseHandle(disk.file);
	unplug(1, 0);
	CHECK(wait_for_removal(&GUID_DEVINTERFACE_DISK, 1, 0));
}

static void test_cdrom(void)
{
	BYTE *image = create_iso(), *sector = VirtualAlloc(NULL, 4096, MEM_COMMIT, PAGE_READWRITE);
	struct teststor_command cmd = { TESTSTOR_MEDIUM, 2 };
	CDROM_TOC toc;
	struct found drive;
	STORAGE_DEVICE_NUMBER number;
	GET_LENGTH_INFORMATION length;
	DISK_GEOMETRY geometry;
	char root[] = "?:\\", label[32], fs[32], path[] = "\\\\.\\CdRom999";
	DWORD size = 0;
	HANDLE file;
	char letter;

	/* as a disk, so that there is something on it */
	plug(2, 0, ISO_SECTORS, 2048, 0);
	if (!wait_for_device(&GUID_DEVINTERFACE_DISK, 2, 0, &drive))
		return;
	CHECK(transfer(drive.file, 0, image, ISO_SECTORS * 2048, TRUE));
	CloseHandle(drive.file);
	unplug(2, 0);
	CHECK(wait_for_removal(&GUID_DEVINTERFACE_DISK, 2, 0));

	plug(2, 0, ISO_SECTORS, 2048, 1);
	if (!wait_for_device(&GUID_DEVINTERFACE_CDROM, 2, 0, &drive))
		return;
	CHECK(ioctl(drive.file, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &number, sizeof(number), NULL));
	CHECK(number.DeviceType == FILE_DEVICE_CD_ROM && number.PartitionNumber == ~0u, "%lu %lx", number.DeviceType,
	      number.PartitionNumber);
	sprintf(path, "\\\\.\\CdRom%lu", drive.number);
	file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE, "%s", path);
	CloseHandle(file);
	CHECK(ioctl(drive.file, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &length, sizeof(length), NULL));
	CHECK(length.Length.QuadPart == ISO_SECTORS * 2048, "%lld", length.Length.QuadPart);
	CHECK(ioctl(drive.file, IOCTL_CDROM_GET_DRIVE_GEOMETRY, NULL, 0, &geometry, sizeof(geometry), NULL));
	CHECK(geometry.BytesPerSector == 2048 && geometry.MediaType == RemovableMedia, "%lu %u", geometry.BytesPerSector,
	      geometry.MediaType);
	memset(&toc, 0, sizeof(toc));
	CHECK(ioctl(drive.file, IOCTL_CDROM_READ_TOC, NULL, 0, &toc, sizeof(toc), &size));
	CHECK(size == 20 && toc.FirstTrack == 1 && toc.LastTrack == 1 && toc.TrackData[0].Address[2] == 2 &&
	      toc.TrackData[1].TrackNumber == 0xaa && toc.TrackData[1].Address[2] == 7 && toc.TrackData[1].Address[3] == 25,
	      "%lu %u:%u", size, toc.TrackData[1].Address[2], toc.TrackData[1].Address[3]);
	CHECK(transfer(drive.file, 16 * 2048, sector, 2048, FALSE) && !memcmp(sector, image + 16 * 2048, 2048));
	CHECK(!transfer(drive.file, 16 * 2048, sector, 2048, TRUE));

	for (size = 0; size < 100 && !(letter = find_letter(drive.number, ~0u)); size++)
		Sleep(50);
	CHECK(letter != 0, "no letter for the CD drive");
	if (letter) {
		root[0] = letter;
		CHECK(GetDriveTypeA(root) == DRIVE_CDROM, "%u", GetDriveTypeA(root));
		CHECK(GetVolumeInformationA(root, label, sizeof(label), NULL, NULL, NULL, fs, sizeof(fs)));
		CHECK(!strcmp(label, ISO_LABEL) && !strcmp(fs, "CDFS"), "%s %s", label, fs);
		CHECK(check_file(letter, ISO_FILE, ISO_TEXT));

		/* no disc: the drive stays */
		CHECK(!command(&cmd));
		CHECK(!ioctl(drive.file, IOCTL_STORAGE_CHECK_VERIFY, NULL, 0, NULL, 0, NULL) && GetLastError() == ERROR_NOT_READY);
		CHECK(!check_file(letter, ISO_FILE, ISO_TEXT) && GetLastError() == ERROR_NOT_READY);
		CHECK(GetLogicalDrives() & (1 << (letter - 'A')));
		cmd.u.medium.present = 1;
		CHECK(!command(&cmd));
		CHECK(check_file(letter, ISO_FILE, ISO_TEXT));
		CHECK(ioctl(drive.file, IOCTL_STORAGE_EJECT_MEDIA, NULL, 0, NULL, 0, NULL));
		CHECK(!check_file(letter, ISO_FILE, ISO_TEXT));
		CHECK(ioctl(drive.file, IOCTL_STORAGE_LOAD_MEDIA, NULL, 0, NULL, 0, NULL));
		CHECK(check_file(letter, ISO_FILE, ISO_TEXT));
	}
	CloseHandle(drive.file);
	unplug(2, 0);
	CHECK(wait_for_removal(&GUID_DEVINTERFACE_CDROM, 2, 0));
	if (letter)
		CHECK(wait_letter_gone(letter));
	free(image);
}

/* the adapter is removed, with a disk that is in use */
static void test_removal(void)
{
	const ULONG sectors = 16 * 2048;
	struct teststor_command waiting = { TESTSTOR_WAIT };
	OVERLAPPED ovl = { 0 };
	struct found disk;
	DWORD size;
	char letter;

	plug(0, 0, sectors, 512, 0);
	if (!wait_for_device(&GUID_DEVINTERFACE_DISK, 0, 0, &disk))
		return;
	create_partition(&disk, sectors, 0x5753a003);
	CloseHandle(disk.file);
	letter = wait_for_letter(disk.number, 1);
	if (letter) {
		CHECK(!format_drive(letter, "NTFS", "removed"));
		CHECK(write_file(letter, "a.txt", "a"));
	}
	ovl.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	CHECK(!DeviceIoControl(adapter, IOCTL_PROCESS_SERVICE_IRP, &waiting, sizeof(waiting), &waiting, sizeof(waiting), NULL, &ovl) &&
	      GetLastError() == ERROR_IO_PENDING);
	CHECK(CM_Get_Parent(&size, disk.instance, 0) == CR_SUCCESS);
	uninstall();
	CHECK(wait_for_removal(&GUID_DEVINTERFACE_DISK, 0, 0));
	if (letter)
		CHECK(wait_letter_gone(letter));
	CHECK(WaitForSingleObject(ovl.hEvent, 5000) == WAIT_OBJECT_0);
	CloseHandle(ovl.hEvent);
}

int main(int argc, char **argv)
{
	/* the same driver, which gets the requests of Windows 8 and later */
	extended = argc > 1 && !strcmp(argv[1], "extended");
	install();
	if (adapter == INVALID_HANDLE_VALUE)
		return finish("stor");
	RUN(test_adapter);
	RUN(test_disk);
	RUN(test_more_disks);
	RUN(test_read_only);
	RUN(test_cdrom);
	if (test_wanted("test_removal"))
		RUN(test_removal);
	else
		uninstall();
	return finish("stor");
}
