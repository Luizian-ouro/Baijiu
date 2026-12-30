// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A virtual storage adapter, for stor.c: the kind of driver that programs
 * bring along that show image files or disks of other computers.  Its disks
 * are memory.  StorPort does everything between it and Windows.
 */
#include <ddk/storport.h>
#include <ntddscsi.h>
#include "teststor.h"

#ifndef EXTENDED_REQUESTS
#define EXTENDED_REQUESTS 0	/* 1: get STORAGE_REQUEST_BLOCKs */
#endif

#define TAG 'dswl'

struct lun {
	BOOLEAN present;
	BOOLEAN cdrom;
	BOOLEAN removable;
	BOOLEAN read_only;
	BOOLEAN vpd;
	BOOLEAN no_medium;
	BOOLEAN new_medium;	/* not told yet */
	BOOLEAN started;
	ULONG sector_size;
	ULONGLONG sectors;
	UCHAR *data;
	ULONGLONG size;
	ULONG error_opcode, error_after, error_count, error_kind;
	PVOID lost;		/* the request that will never end */
};

struct adapter {
	PVOID context;		/* what it has got from StorPortInitialize() */
	BOOLEAN passive;
	ULONG delay;
	LONG active;
	PDEVICE_OBJECT pdo;
	PIRP waiting;
	KSPIN_LOCK lock;
	LIST_ENTRY requests;
	KEVENT wake;
	KEVENT stop;
	PVOID thread;
	struct teststor_command counts;
	struct lun luns[TESTSTOR_TARGETS][TESTSTOR_LUNS];
};

/* one of each command, and it is all zero when a command comes */
struct request {
	LIST_ENTRY entry;
	PVOID srb;
	ULONG seen;
};

/* the parts of the two kinds of requests that matter here */
struct command {
	UCHAR function;
	UCHAR path, target, lun;
	const UCHAR *cdb;
	UCHAR *data;
	ULONG *length;
	SENSE_DATA *sense;
	UCHAR sense_length;
	UCHAR *scsi_status;
};

static ULONG get32(const UCHAR *p)
{
	return p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static void put32(UCHAR *p, ULONG value)
{
	p[0] = value >> 24;
	p[1] = value >> 16;
	p[2] = value >> 8;
	p[3] = value;
}

static void put64(UCHAR *p, ULONGLONG value)
{
	put32(p, value >> 32);
	put32(p + 4, value);
}

static struct request *get_extension(void *srb)
{
	SCSI_REQUEST_BLOCK *old = srb;

	if (old->Function == SRB_FUNCTION_STORAGE_REQUEST_BLOCK)
		return ((STORAGE_REQUEST_BLOCK *)srb)->MiniportContext;
	return old->SrbExtension;
}

static BOOLEAN parse(void *srb, struct command *cmd)
{
	SCSI_REQUEST_BLOCK *old = srb;
	STORAGE_REQUEST_BLOCK *new = srb;
	STOR_ADDR_BTL8 *address;
	SRBEX_DATA_SCSI_CDB16 *data;
	ULONG i;

	RtlZeroMemory(cmd, sizeof(*cmd));
	if ((old->Function == SRB_FUNCTION_STORAGE_REQUEST_BLOCK) != EXTENDED_REQUESTS)
		return FALSE;	/* not what we have asked for */
	if (old->Function != SRB_FUNCTION_STORAGE_REQUEST_BLOCK) {
		cmd->function = old->Function;
		cmd->path = old->PathId;
		cmd->target = old->TargetId;
		cmd->lun = old->Lun;
		cmd->cdb = old->Cdb;
		cmd->data = old->DataBuffer;
		cmd->length = &old->DataTransferLength;
		cmd->sense = old->SenseInfoBuffer;
		cmd->sense_length = old->SenseInfoBufferLength;
		cmd->scsi_status = &old->ScsiStatus;
		return TRUE;
	}
	if (new->Signature != SRB_SIGNATURE || new->Version != STORAGE_REQUEST_BLOCK_VERSION_1 || !new->AddressOffset)
		return FALSE;
	address = (STOR_ADDR_BTL8 *)((UCHAR *)srb + new->AddressOffset);
	if (address->Type != STOR_ADDRESS_TYPE_BTL8)
		return FALSE;
	cmd->function = new->SrbFunction;
	cmd->path = address->Path;
	cmd->target = address->Target;
	cmd->lun = address->Lun;
	cmd->data = new->DataBuffer;
	cmd->length = &new->DataTransferLength;
	for (i = 0; i < new->NumSrbExData; i++) {
		data = (SRBEX_DATA_SCSI_CDB16 *)((UCHAR *)srb + new->SrbExDataOffset[i]);
		if (data->Type != SrbExDataTypeScsiCdb16)
			continue;
		cmd->cdb = data->Cdb;
		cmd->sense = data->SenseInfoBuffer;
		cmd->sense_length = data->SenseInfoBufferLength;
		cmd->scsi_status = &data->ScsiStatus;
	}
	return cmd->function != SRB_FUNCTION_EXECUTE_SCSI || cmd->cdb;
}

static UCHAR set_sense(struct command *cmd, UCHAR key, UCHAR code, UCHAR qualifier)
{
	*cmd->scsi_status = SCSISTAT_CHECK_CONDITION;
	*cmd->length = 0;
	if (cmd->sense_length < sizeof(*cmd->sense))
		return SRB_STATUS_ERROR;
	RtlZeroMemory(cmd->sense, sizeof(*cmd->sense));
	cmd->sense->ErrorCode = SCSI_SENSE_ERRORCODE_FIXED_CURRENT;
	cmd->sense->SenseKey = key;
	cmd->sense->AdditionalSenseLength = sizeof(*cmd->sense) - 8;
	cmd->sense->AdditionalSenseCode = code;
	cmd->sense->AdditionalSenseCodeQualifier = qualifier;
	return SRB_STATUS_ERROR | SRB_STATUS_AUTOSENSE_VALID;
}

static UCHAR answer(struct command *cmd, const void *data, ULONG size)
{
	if (size < *cmd->length) {
		RtlCopyMemory(cmd->data, data, size);
		*cmd->length = size;
		return SRB_STATUS_DATA_OVERRUN;	/* less than wanted, this is no error */
	}
	RtlCopyMemory(cmd->data, data, *cmd->length);
	return SRB_STATUS_SUCCESS;
}

static void copy_text(UCHAR *to, const char *from, ULONG size)
{
	while (size--)
		*to++ = *from ? *from++ : ' ';
}

static UCHAR inquiry(struct lun *lun, struct command *cmd)
{
	INQUIRYDATA inquiry;
	UCHAR page[64];

	if (cmd->cdb[1] & 1) {
		RtlZeroMemory(page, sizeof(page));
		page[0] = lun->cdrom ? READ_ONLY_DIRECT_ACCESS_DEVICE : DIRECT_ACCESS_DEVICE;
		page[1] = cmd->cdb[2];
		if (!lun->vpd)
			return set_sense(cmd, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_INVALID_CDB, 0);
		switch (cmd->cdb[2]) {
		case VPD_SUPPORTED_PAGES:
			page[3] = 5;
			page[4] = VPD_SUPPORTED_PAGES;
			page[5] = VPD_SERIAL_NUMBER;
			page[6] = VPD_DEVICE_IDENTIFIERS;
			page[7] = VPD_BLOCK_LIMITS;
			page[8] = VPD_LOGICAL_BLOCK_PROVISIONING;
			return answer(cmd, page, 9);
		case VPD_SERIAL_NUMBER:
			page[3] = 8;
			copy_text(page + 4, "LSW-0000", 8);
			page[10] = '0' + cmd->target;
			page[11] = '0' + cmd->lun;
			return answer(cmd, page, 12);
		case VPD_DEVICE_IDENTIFIERS:
			page[3] = 12;
			page[4] = 1;	/* binary, NAA of the unit */
			page[5] = 3;
			page[7] = 8;
			put32(page + 8, 0x30000000);
			page[14] = cmd->target;
			page[15] = cmd->lun;
			return answer(cmd, page, 16);
		case VPD_BLOCK_LIMITS:
			page[3] = 0x3c;
			put32(page + 20, 0xffffffff);	/* unmapped at once */
			put32(page + 24, 16);		/* descriptors */
			put32(page + 28, 8);		/* granularity */
			return answer(cmd, page, 64);
		case VPD_LOGICAL_BLOCK_PROVISIONING:
			page[3] = 4;
			page[5] = 0x80;
			page[6] = 2;
			return answer(cmd, page, 8);
		}
		return set_sense(cmd, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_INVALID_CDB, 0);
	}
	RtlZeroMemory(&inquiry, sizeof(inquiry));
	inquiry.DeviceType = lun->cdrom ? READ_ONLY_DIRECT_ACCESS_DEVICE : DIRECT_ACCESS_DEVICE;
	inquiry.RemovableMedia = lun->removable;
	inquiry.Versions = 5;
	inquiry.ResponseDataFormat = 2;
	inquiry.CommandQueue = 1;
	inquiry.AdditionalLength = INQUIRYDATABUFFERSIZE - 5;
	copy_text(inquiry.VendorId, "LSW", 8);
	copy_text(inquiry.ProductId, lun->cdrom ? "Test CD" : "Test disk", 16);
	copy_text(inquiry.ProductRevisionLevel, "1.0", 4);
	return answer(cmd, &inquiry, INQUIRYDATABUFFERSIZE);
}

static UCHAR read_toc(struct lun *lun, struct command *cmd)
{
	BOOLEAN msf = (cmd->cdb[1] & 2) != 0;
	ULONG end = lun->sectors + 150;
	UCHAR toc[20] = { 0, 18, 1, 1 };

	if (cmd->cdb[2] & 0xf)
		return set_sense(cmd, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_INVALID_CDB, 0);
	toc[5] = toc[13] = 0x14;
	toc[6] = 1;
	toc[14] = 0xaa;
	if (msf) {
		toc[10] = 2;
		toc[17] = end / 75 / 60;
		toc[18] = end / 75 % 60;
		toc[19] = end % 75;
	} else {
		put32(toc + 16, lun->sectors);
	}
	return answer(cmd, toc, sizeof(toc));
}

static UCHAR transfer(struct adapter *adapter, struct lun *lun, struct command *cmd, ULONGLONG start, ULONG count, BOOLEAN write)
{
	ULONG size = count * lun->sector_size;
	UCHAR *data = lun->data + start * lun->sector_size;

	if (start > lun->sectors || count > lun->sectors - start)
		return set_sense(cmd, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_BLOCK, 0);
	if (write && lun->read_only)
		return set_sense(cmd, SCSI_SENSE_DATA_PROTECT, SCSI_ADSENSE_WRITE_PROTECT, 0);
	if (size > *cmd->length)
		return SRB_STATUS_INVALID_REQUEST;
	if (size > adapter->counts.u.counts.largest)
		adapter->counts.u.counts.largest = size;
	if (write)
		RtlCopyMemory(data, cmd->data, size);
	else
		RtlCopyMemory(cmd->data, data, size);
	*cmd->length = size;
	return SRB_STATUS_SUCCESS;
}

static UCHAR unmap(struct adapter *adapter, struct lun *lun, struct command *cmd)
{
	ULONG size = cmd->data[2] << 8 | cmd->data[3], pos, count;
	ULONGLONG start;

	if (*cmd->length < 8 || size > *cmd->length - 8)
		return SRB_STATUS_INVALID_REQUEST;
	for (pos = 8; pos < size + 8; pos += 16) {
		start = (ULONGLONG)get32(cmd->data + pos) << 32 | get32(cmd->data + pos + 4);
		count = get32(cmd->data + pos + 8);
		if (start > lun->sectors || count > lun->sectors - start)
			return set_sense(cmd, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_BLOCK, 0);
		RtlZeroMemory(lun->data + start * lun->sector_size, (ULONGLONG)count * lun->sector_size);
		adapter->counts.u.counts.unmapped += count;
	}
	return SRB_STATUS_SUCCESS;
}

static UCHAR report_luns(struct adapter *adapter, struct command *cmd)
{
	UCHAR data[8 + 8 * TESTSTOR_LUNS] = { 0 };
	ULONG i, count = 0;

	for (i = 0; i < TESTSTOR_LUNS; i++)
		if (adapter->luns[cmd->target][i].present)
			data[8 + 8 * count++ + 1] = i;
	put32(data, count * 8);
	return answer(cmd, data, 8 + 8 * count);
}

static void change_medium(struct lun *lun, ULONG present)
{
	lun->new_medium = present && lun->no_medium;
	lun->no_medium = !present;
}

static UCHAR execute(struct adapter *adapter, struct lun *lun, struct command *cmd)
{
	const UCHAR *cdb = cmd->cdb;
	UCHAR data[32] = { 0 };

	*cmd->scsi_status = SCSISTAT_GOOD;
	switch (cdb[0]) {
	case SCSIOP_REPORT_LUNS:
		return report_luns(adapter, cmd);
	case SCSIOP_INQUIRY:
		return inquiry(lun, cmd);
	}
	if (lun->error_count && lun->error_opcode == cdb[0] && !(lun->error_after && lun->error_after--)) {
		lun->error_count--;
		switch (lun->error_kind) {
		case TESTSTOR_ERROR_BUSY:
			*cmd->scsi_status = SCSISTAT_BUSY;
			return SRB_STATUS_BUSY;
		case TESTSTOR_ERROR_ATTENTION:
			return set_sense(cmd, SCSI_SENSE_UNIT_ATTENTION, SCSI_ADSENSE_BUS_RESET, 0);
		case TESTSTOR_ERROR_MEDIUM:
			return set_sense(cmd, SCSI_SENSE_MEDIUM_ERROR, 0x11, 0);
		case TESTSTOR_ERROR_ABORTED:
			return set_sense(cmd, SCSI_SENSE_ABORTED_COMMAND, 0, 0);
		case TESTSTOR_ERROR_LOST:
			return SRB_STATUS_PENDING;
		}
	}
	if (lun->no_medium && cdb[0] != SCSIOP_START_STOP_UNIT)
		return set_sense(cmd, SCSI_SENSE_NOT_READY, SCSI_ADSENSE_NO_MEDIA_IN_DEVICE, 0);
	if (lun->new_medium) {
		lun->new_medium = FALSE;
		return set_sense(cmd, SCSI_SENSE_UNIT_ATTENTION, SCSI_ADSENSE_MEDIUM_CHANGED, 0);
	}
	switch (cdb[0]) {
	case SCSIOP_TEST_UNIT_READY:
	case SCSIOP_MEDIUM_REMOVAL:
	case SCSIOP_VERIFY:
	case SCSIOP_VERIFY16:
		return SRB_STATUS_SUCCESS;
	case SCSIOP_START_STOP_UNIT:
		if (cdb[4] & 2)
			change_medium(lun, cdb[4] & 1);
		return SRB_STATUS_SUCCESS;
	case SCSIOP_SYNCHRONIZE_CACHE:
	case SCSIOP_SYNCHRONIZE_CACHE16:
		adapter->counts.u.counts.flushes++;
		return SRB_STATUS_SUCCESS;
	case SCSIOP_READ_CAPACITY:
		put32(data, lun->sectors - 1);
		put32(data + 4, lun->sector_size);
		return answer(cmd, data, 8);
	case SCSIOP_READ_CAPACITY16:
		put64(data, lun->sectors - 1);
		put32(data + 8, lun->sector_size);
		if (lun->vpd) {
			if (lun->sector_size == 512)
				data[13] = 3;	/* 4096 bytes in the real one */
			data[14] = 0xc0;	/* sectors can be unmapped, and are zero then */
		}
		return answer(cmd, data, 32);
	case SCSIOP_READ:
	case SCSIOP_WRITE:
		return transfer(adapter, lun, cmd, get32(cdb + 2), cdb[7] << 8 | cdb[8], cdb[0] == SCSIOP_WRITE);
	case SCSIOP_READ16:
	case SCSIOP_WRITE16:
		return transfer(adapter, lun, cmd, (ULONGLONG)get32(cdb + 2) << 32 | get32(cdb + 6), get32(cdb + 10),
				cdb[0] == SCSIOP_WRITE16);
	case SCSIOP_UNMAP:
		if (lun->vpd)
			return unmap(adapter, lun, cmd);
		break;
	case SCSIOP_READ_TOC:
		if (lun->cdrom)
			return read_toc(lun, cmd);
		break;
	case SCSIOP_MODE_SENSE:
		data[0] = 3;
		data[2] = lun->read_only ? 0x80 : 0;
		if (!lun->vpd)
			return answer(cmd, data, 4);
		/* it has a cache for writes */
		data[0] += 20;
		data[4] = 8;
		data[5] = 18;
		data[6] = 4;
		return answer(cmd, data, 24);
	case SCSIOP_MODE_SENSE10:
		data[1] = 6;
		data[3] = lun->read_only ? 0x80 : 0;
		return answer(cmd, data, 8);
	}
	return set_sense(cmd, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_COMMAND, 0);
}

static UCHAR io_control(struct adapter *adapter, struct command *cmd)
{
	SRB_IO_CONTROL *control = (SRB_IO_CONTROL *)cmd->data;
	UCHAR *data = (UCHAR *)(control + 1);
	ULONG i;

	adapter->counts.u.counts.io_controls++;
	if (*cmd->length < sizeof(*control) || RtlCompareMemory(control->Signature, TESTSTOR_SIGNATURE, 8) != 8 ||
	    control->ControlCode != TESTSTOR_ADD_ONE)
		return SRB_STATUS_INVALID_REQUEST;
	if (control->Length > *cmd->length - sizeof(*control))
		return SRB_STATUS_INVALID_REQUEST;
	for (i = 0; i < control->Length; i++)
		data[i]++;
	control->ReturnCode = control->Length;
	return SRB_STATUS_SUCCESS;
}

static UCHAR do_request(struct adapter *adapter, void *srb)
{
	struct command cmd;
	struct lun *lun;
	UCHAR status;

	if (!parse(srb, &cmd))
		return SRB_STATUS_INVALID_REQUEST;
	if (cmd.function == SRB_FUNCTION_IO_CONTROL)
		return io_control(adapter, &cmd);
	if (cmd.function == SRB_FUNCTION_PNP)
		return SRB_STATUS_SUCCESS;
	if (cmd.path || cmd.target >= TESTSTOR_TARGETS || cmd.lun >= TESTSTOR_LUNS)
		return SRB_STATUS_NO_DEVICE;
	lun = &adapter->luns[cmd.target][cmd.lun];
	switch (cmd.function) {
	case SRB_FUNCTION_EXECUTE_SCSI:
		if (!lun->present && cmd.cdb[0] != SCSIOP_REPORT_LUNS)
			return SRB_STATUS_NO_DEVICE;
		status = execute(adapter, lun, &cmd);
		if (!status)
			lun->lost = srb;
		return status;
	case SRB_FUNCTION_RESET_LOGICAL_UNIT:
	case SRB_FUNCTION_RESET_DEVICE:
		adapter->counts.u.counts.unit_resets++;
		return SRB_STATUS_INVALID_REQUEST;	/* so that it has to reset the bus */
	case SRB_FUNCTION_FLUSH:
		adapter->counts.u.counts.flushes++;
		return SRB_STATUS_SUCCESS;
	case SRB_FUNCTION_SHUTDOWN:
		adapter->counts.u.counts.shutdowns++;
		return SRB_STATUS_SUCCESS;
	}
	return SRB_STATUS_INVALID_REQUEST;
}

static void finish(struct adapter *adapter, void *srb, UCHAR status)
{
	InterlockedDecrement(&adapter->active);
	if (!status)
		return;
	/* at the same place in both */
	((SCSI_REQUEST_BLOCK *)srb)->SrbStatus = status;
	StorPortNotification(RequestComplete, adapter, srb);
}

static BOOLEAN NTAPI build_io(PVOID extension, PVOID srb)
{
	struct adapter *adapter = extension;
	struct request *request = get_extension(srb);
	const UCHAR *byte = (UCHAR *)request;
	ULONG i;

	InterlockedIncrement((LONG *)&adapter->counts.u.counts.build_io);
	for (i = 0; request && i < sizeof(*request) && !byte[i]; i++)
		;
	if (i < sizeof(*request)) {
		InterlockedIncrement((LONG *)&adapter->counts.u.counts.no_extension);
		((SCSI_REQUEST_BLOCK *)srb)->SrbStatus = SRB_STATUS_INTERNAL_ERROR;
		StorPortNotification(RequestComplete, adapter, srb);
		return FALSE;
	}
	request->srb = srb;
	request->seen = 1;
	return TRUE;
}

static BOOLEAN NTAPI start_io(PVOID extension, PVOID srb)
{
	struct adapter *adapter = extension;
	struct request *request = get_extension(srb);
	LONG active = InterlockedIncrement(&adapter->active);
	KIRQL irql;

	adapter->counts.u.counts.start_io++;
	if (((SCSI_REQUEST_BLOCK *)srb)->Function == SRB_FUNCTION_STORAGE_REQUEST_BLOCK)
		adapter->counts.u.counts.extended++;
	if (active > (LONG)adapter->counts.u.counts.at_once)
		adapter->counts.u.counts.at_once = active;
	if (request->srb != srb || request->seen != 1)
		adapter->counts.u.counts.no_extension++;
	if (!adapter->delay) {
		finish(adapter, srb, do_request(adapter, srb));
		return TRUE;
	}
	KeAcquireSpinLock(&adapter->lock, &irql);
	InsertTailList(&adapter->requests, &request->entry);
	KeReleaseSpinLock(&adapter->lock, irql);
	KeSetEvent(&adapter->wake, IO_NO_INCREMENT, FALSE);
	return TRUE;
}

/* what drivers of this kind have that ask a program or a server for the data */
static void NTAPI worker(PVOID arg)
{
	struct adapter *adapter = arg;
	PVOID objects[2] = { &adapter->stop, &adapter->wake };
	struct request *request;
	LARGE_INTEGER time;
	LIST_ENTRY list, *entry;
	KIRQL irql;

	while (KeWaitForMultipleObjects(2, objects, WaitAny, Executive, KernelMode, FALSE, NULL, NULL) != STATUS_WAIT_0) {
		time.QuadPart = adapter->delay * -10000LL;
		KeDelayExecutionThread(KernelMode, FALSE, &time);
		InitializeListHead(&list);
		KeAcquireSpinLock(&adapter->lock, &irql);
		while (!IsListEmpty(&adapter->requests)) {
			entry = RemoveHeadList(&adapter->requests);
			InsertTailList(&list, entry);
		}
		KeReleaseSpinLock(&adapter->lock, irql);
		/* the last one first, nobody promises an order */
		while (!IsListEmpty(&list)) {
			request = CONTAINING_RECORD(RemoveTailList(&list), struct request, entry);
			finish(adapter, request->srb, do_request(adapter, request->srb));
		}
	}
	PsTerminateSystemThread(STATUS_SUCCESS);
}

static ULONG NTAPI find_adapter(PVOID extension, PVOID hw_context, PVOID bus, PVOID lower, PCHAR arguments,
				PORT_CONFIGURATION_INFORMATION *config, PBOOLEAN again)
{
	struct adapter *adapter = extension;
	PDEVICE_OBJECT fdo = NULL, below = NULL;

	adapter->counts.u.counts.find_adapter++;
	if (!config->VirtualDevice || !hw_context || !lower || config->Length < sizeof(*config))
		return SP_RETURN_BAD_CONFIG;
	if (StorPortExtendedFunction(ExtFunctionGetDeviceObjects, adapter, &fdo, &adapter->pdo, &below) ||
	    !fdo || !adapter->pdo || below != lower)
		return SP_RETURN_ERROR;
	config->NumberOfBuses = 1;
	config->MaximumNumberOfTargets = TESTSTOR_TARGETS;
	config->MaximumNumberOfLogicalUnits = TESTSTOR_LUNS;
	config->MaximumTransferLength = 256 * 1024;
	config->NumberOfPhysicalBreaks = 65;
	config->AlignmentMask = FILE_LONG_ALIGNMENT;
	config->SynchronizationModel = StorSynchronizeFullDuplex;
	config->WmiDataProvider = FALSE;
	config->CachesData = FALSE;
	KeInitializeSpinLock(&adapter->lock);
	InitializeListHead(&adapter->requests);
	KeInitializeEvent(&adapter->wake, SynchronizationEvent, FALSE);
	KeInitializeEvent(&adapter->stop, NotificationEvent, FALSE);
	*again = FALSE;
	return SP_RETURN_FOUND;
}

static BOOLEAN NTAPI passive_initialize(PVOID extension)
{
	struct adapter *adapter = extension;
	HANDLE handle;

	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		return FALSE;
	adapter->counts.u.counts.passive++;
	if (PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, NULL, NULL, NULL, worker, adapter))
		return FALSE;
	ObReferenceObjectByHandle(handle, THREAD_ALL_ACCESS, NULL, KernelMode, &adapter->thread, NULL);
	ZwClose(handle);
	return TRUE;
}

static BOOLEAN NTAPI initialize(PVOID extension)
{
	struct adapter *adapter = extension;
	BOOLEAN ret = FALSE;

	adapter->counts.u.counts.initialize++;
	StorPortNotification(EnablePassiveInitialization, adapter, passive_initialize, &ret);
	return ret;
}

static BOOLEAN NTAPI reset_bus(PVOID extension, ULONG path)
{
	struct adapter *adapter = extension;
	ULONG i;

	adapter->counts.u.counts.bus_resets++;
	for (i = 0; i < TESTSTOR_TARGETS * TESTSTOR_LUNS; i++) {
		struct lun *lun = &adapter->luns[i / TESTSTOR_LUNS][i % TESTSTOR_LUNS];

		if (lun->lost)
			StorPortCompleteRequest(adapter, path, i / TESTSTOR_LUNS, i % TESTSTOR_LUNS, SRB_STATUS_BUS_RESET);
		lun->lost = NULL;
	}
	return TRUE;
}

static void stop_worker(struct adapter *adapter)
{
	if (!adapter->thread)
		return;
	KeSetEvent(&adapter->stop, IO_NO_INCREMENT, FALSE);
	KeWaitForSingleObject(adapter->thread, Executive, KernelMode, FALSE, NULL);
	ObDereferenceObject(adapter->thread);
	adapter->thread = NULL;
}

static SCSI_ADAPTER_CONTROL_STATUS NTAPI adapter_control(PVOID extension, SCSI_ADAPTER_CONTROL_TYPE type, PVOID parameters)
{
	SCSI_SUPPORTED_CONTROL_TYPE_LIST *list = parameters;
	struct adapter *adapter = extension;

	switch (type) {
	case ScsiQuerySupportedControlTypes:
		if (list->MaxControlType > ScsiRestartAdapter) {
			list->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
			list->SupportedTypeList[ScsiStopAdapter] = TRUE;
			list->SupportedTypeList[ScsiRestartAdapter] = TRUE;
		}
		return ScsiAdapterControlSuccess;
	case ScsiStopAdapter:
	case ScsiRestartAdapter:
		return adapter->pdo ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;
	default:
		return ScsiAdapterControlUnsuccessful;
	}
}

static SCSI_UNIT_CONTROL_STATUS NTAPI unit_control(PVOID extension, SCSI_UNIT_CONTROL_TYPE type, PVOID parameters)
{
	SCSI_SUPPORTED_CONTROL_TYPE_LIST *list = parameters;
	struct adapter *adapter = extension;
	STOR_ADDR_BTL8 *address = parameters;
	ULONG i;

	switch (type) {
	case ScsiQuerySupportedUnitControlTypes:
		for (i = 0; i < list->MaxControlType; i++)
			if (i == ScsiUnitStart || i == ScsiUnitRemove || i == ScsiUnitSurpriseRemoval)
				list->SupportedTypeList[i] = TRUE;
		return ScsiUnitControlSuccess;
	case ScsiUnitStart:
		if (address->Type == STOR_ADDRESS_TYPE_BTL8 && address->Target < TESTSTOR_TARGETS && address->Lun < TESTSTOR_LUNS)
			adapter->counts.u.counts.units_started++;
		return ScsiUnitControlSuccess;
	case ScsiUnitRemove:
	case ScsiUnitSurpriseRemoval:
		if (address->Type == STOR_ADDRESS_TYPE_BTL8 && address->Target < TESTSTOR_TARGETS && address->Lun < TESTSTOR_LUNS)
			adapter->counts.u.counts.units_removed++;
		return ScsiUnitControlSuccess;
	default:
		return ScsiUnitControlUnsuccessful;
	}
}

static void NTAPI free_adapter(PVOID extension)
{
	struct adapter *adapter = extension;
	ULONG i;

	stop_worker(adapter);
	for (i = 0; i < TESTSTOR_TARGETS * TESTSTOR_LUNS; i++)
		if (adapter->luns[i / TESTSTOR_LUNS][i % TESTSTOR_LUNS].data)
			ExFreePoolWithTag(adapter->luns[i / TESTSTOR_LUNS][i % TESTSTOR_LUNS].data, TAG);
}

/* tests of what StorPort has for its drivers */

struct function_test {
	KEVENT done;
	LONG calls;
	PVOID adapter;
	PVOID context;
	KIRQL irql;
};

static void NTAPI timer_function(PVOID extension, PVOID context)
{
	struct function_test *test = context;

	test->calls++;
	test->adapter = extension;
	test->irql = KeGetCurrentIrql();
	KeSetEvent(&test->done, IO_NO_INCREMENT, FALSE);
}

static void NTAPI work_function(PVOID extension, PVOID context, PVOID worker_context)
{
	struct function_test *test = context;

	test->calls++;
	test->adapter = extension;
	test->context = worker_context;
	test->irql = KeGetCurrentIrql();
	KeSetEvent(&test->done, IO_NO_INCREMENT, FALSE);
}

static void NTAPI dpc_function(STOR_DPC *dpc, PVOID extension, PVOID arg1, PVOID arg2)
{
	struct function_test *test = arg1;
	STOR_LOCK_HANDLE lock;

	test->calls++;
	test->adapter = extension;
	test->context = arg2;
	test->irql = KeGetCurrentIrql();
	StorPortNotification(AcquireSpinLock, extension, DpcLock, dpc, &lock);
	StorPortNotification(ReleaseSpinLock, extension, &lock);
	KeSetEvent(&test->done, IO_NO_INCREMENT, FALSE);
}

static BOOLEAN wait_for(struct function_test *test, struct adapter *adapter, PVOID context, KIRQL irql)
{
	LARGE_INTEGER time;

	time.QuadPart = -100000000LL;
	if (KeWaitForSingleObject(&test->done, Executive, KernelMode, FALSE, &time))
		return FALSE;
	return test->calls == 1 && test->adapter == adapter && test->context == context && test->irql == irql;
}

static void start_test(struct function_test *test)
{
	RtlZeroMemory(test, sizeof(*test));
	KeInitializeEvent(&test->done, SynchronizationEvent, FALSE);
}

#define EXPECT(cond) do { if (!(cond)) return __LINE__; } while (0)

static ULONG test_functions(struct adapter *adapter)
{
	struct function_test test;
	STOR_LOCK_HANDLE lock;
	STOR_DPC dpc;
	PVOID memory, address, timer = NULL, work = NULL;
	SLIST_HEADER *list;
	SLIST_ENTRY *entries, *entry;
	LARGE_INTEGER now, later, frequency, counter;
	PMDL mdl = NULL;
	ULONG value = 0, size, i;
	BOOLEAN ret;
	UCHAR *buffer;

	EXPECT(!StorPortExtendedFunction(ExtFunctionAllocatePool, adapter, 100, TAG, &memory) && memory);
	EXPECT(!StorPortExtendedFunction(ExtFunctionAllocateMdl, adapter, memory, 100, &mdl) && mdl);
	EXPECT(!StorPortExtendedFunction(ExtFunctionBuildMdlForNonPagedPool, adapter, mdl));
	EXPECT(StorPortExtendedFunction(ExtFunctionGetSystemAddress, adapter, NULL, &address));
	EXPECT(MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority) == memory && MmGetMdlByteCount(mdl) == 100);
	EXPECT(!StorPortExtendedFunction(ExtFunctionFreeMdl, adapter, mdl));
	EXPECT(!StorPortExtendedFunction(ExtFunctionFreePool, adapter, memory));

	/* timers run once, with the adapter, and can be set again */
	start_test(&test);
	EXPECT(!StorPortExtendedFunction(ExtFunctionInitializeTimer, adapter, &timer) && timer);
	KeQuerySystemTime(&now);
	EXPECT(!StorPortExtendedFunction(ExtFunctionRequestTimer, adapter, timer, timer_function, &test, (ULONGLONG)50000,
					 (ULONGLONG)0));
	EXPECT(wait_for(&test, adapter, NULL, DISPATCH_LEVEL));
	KeQuerySystemTime(&later);
	EXPECT(later.QuadPart - now.QuadPart >= 400000);
	EXPECT(!StorPortExtendedFunction(ExtFunctionRequestTimer, adapter, timer, timer_function, &test, (ULONGLONG)30000000,
					 (ULONGLONG)0));
	/* 0 stops it */
	EXPECT(!StorPortExtendedFunction(ExtFunctionRequestTimer, adapter, timer, timer_function, &test, (ULONGLONG)0, (ULONGLONG)0));
	EXPECT(!StorPortExtendedFunction(ExtFunctionFreeTimer, adapter, timer));
	EXPECT(test.calls == 1);

	start_test(&test);
	EXPECT(!StorPortExtendedFunction(ExtFunctionInitializeWorker, adapter, &work) && work);
	EXPECT(!StorPortExtendedFunction(ExtFunctionQueueWorkItem, adapter, work_function, work, &test));
	EXPECT(wait_for(&test, adapter, work, PASSIVE_LEVEL));
	EXPECT(!StorPortExtendedFunction(ExtFunctionFreeWorker, adapter, work));

	start_test(&test);
	RtlZeroMemory(&dpc, sizeof(dpc));
	StorPortNotification(InitializeDpc, adapter, &dpc, dpc_function);
	ret = FALSE;
	StorPortNotification(IssueDpc, adapter, &dpc, &test, &work, &ret);
	EXPECT(ret);
	EXPECT(wait_for(&test, adapter, &work, DISPATCH_LEVEL));

	StorPortNotification(AcquireSpinLock, adapter, StartIoLock, NULL, &lock);
	EXPECT(KeGetCurrentIrql() == DISPATCH_LEVEL);
	StorPortNotification(ReleaseSpinLock, adapter, &lock);
	EXPECT(KeGetCurrentIrql() == PASSIVE_LEVEL);

	/* lists need aligned memory */
	EXPECT(!StorPortExtendedFunction(ExtFunctionAllocatePool, adapter, 256, TAG, &memory));
	list = memory;
	entries = (SLIST_ENTRY *)((UCHAR *)memory + 64);
	EXPECT(!StorPortExtendedFunction(ExtFunctionInitializeSListHead, adapter, list));
	for (i = 0; i < 3; i++)
		EXPECT(!StorPortExtendedFunction(ExtFunctionInterlockedPushEntrySList, adapter, list,
						 (SLIST_ENTRY *)((UCHAR *)entries + 32 * i), &entry));
	EXPECT(!StorPortExtendedFunction(ExtFunctionQueryDepthSList, adapter, list, &value) && (value & 0xffff) == 3);
	EXPECT(!StorPortExtendedFunction(ExtFunctionInterlockedPopEntrySList, adapter, list, &entry));
	EXPECT((UCHAR *)entry == (UCHAR *)entries + 64);
	EXPECT(!StorPortExtendedFunction(ExtFunctionInterlockedFlushSList, adapter, list, &entry));
	EXPECT((UCHAR *)entry == (UCHAR *)entries + 32 && entry->Next == entries);
	EXPECT(!StorPortExtendedFunction(ExtFunctionFreePool, adapter, memory));

	EXPECT(!StorPortExtendedFunction(ExtFunctionQueryPerformanceCounter, adapter, &frequency, &counter));
	EXPECT(frequency.QuadPart > 0 && counter.QuadPart > 0);
	EXPECT(!StorPortExtendedFunction(ExtFunctionGetActiveGroupCount, adapter, &value));

	/* a function that nobody knows */
	EXPECT(StorPortExtendedFunction(9999, adapter) == STOR_STATUS_NOT_IMPLEMENTED);

	/* values under Parameters\Device of the service */
	size = 64;
	buffer = StorPortAllocateRegistryBuffer(adapter, &size);
	EXPECT(buffer != NULL);
	*(ULONG *)buffer = 0x1234567;
	EXPECT(StorPortRegistryWrite(adapter, (UCHAR *)"Test", 1, REG_DWORD, buffer, 4));
	*(ULONG *)buffer = 0;
	size = 64;
	EXPECT(StorPortRegistryRead(adapter, (UCHAR *)"Test", 1, REG_DWORD, buffer, &size));
	EXPECT(size == 4 && *(ULONG *)buffer == 0x1234567);
	size = 64;
	EXPECT(!StorPortRegistryRead(adapter, (UCHAR *)"Missing", 1, REG_DWORD, buffer, &size));
	StorPortFreeRegistryBuffer(adapter, buffer);
	return 0;
}

static ULONG plug(struct adapter *adapter, struct lun *lun, const struct teststor_command *cmd)
{
	ULONGLONG size = (ULONGLONG)cmd->u.plug.sectors * cmd->u.plug.sector_size;

	if (lun->present)
		return 1;
	/* the same disk when it comes back */
	if (lun->data && lun->size != size) {
		ExFreePoolWithTag(lun->data, TAG);
		lun->data = NULL;
	}
	if (!lun->data) {
		if (!(lun->data = ExAllocatePoolWithTag(NonPagedPool, size, TAG)))
			return 2;
		RtlZeroMemory(lun->data, size);
	}
	lun->size = size;
	lun->sector_size = cmd->u.plug.sector_size;
	lun->sectors = cmd->u.plug.sectors;
	lun->cdrom = cmd->u.plug.cdrom != 0;
	lun->removable = cmd->u.plug.cdrom || cmd->u.plug.removable;
	lun->read_only = cmd->u.plug.cdrom || cmd->u.plug.read_only;
	lun->vpd = cmd->u.plug.vpd != 0;
	lun->no_medium = lun->new_medium = FALSE;
	lun->error_count = 0;
	lun->lost = NULL;
	lun->present = TRUE;
	StorPortNotification(BusChangeDetected, adapter, 0);
	return 0;
}

static void NTAPI process_service_request(PVOID extension, PVOID arg)
{
	struct adapter *adapter = extension;
	PIRP irp = arg, waiting;
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	struct teststor_command *cmd = irp->AssociatedIrp.SystemBuffer;
	struct lun *lun;

	irp->IoStatus.Information = 0;
	irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
	if (stack->Parameters.DeviceIoControl.InputBufferLength < sizeof(*cmd) ||
	    stack->Parameters.DeviceIoControl.OutputBufferLength < sizeof(*cmd) ||
	    cmd->target >= TESTSTOR_TARGETS || cmd->lun >= TESTSTOR_LUNS) {
		StorPortExtendedFunction(ExtFunctionCompleteServiceIrp, adapter, irp);
		return;
	}
	lun = &adapter->luns[cmd->target][cmd->lun];
	cmd->result = 0;
	switch (cmd->code) {
	case TESTSTOR_PLUG:
		cmd->result = plug(adapter, lun, cmd);
		break;
	case TESTSTOR_UNPLUG:
		lun->present = FALSE;
		StorPortNotification(BusChangeDetected, adapter, 0);
		break;
	case TESTSTOR_ERROR:
		lun->error_opcode = cmd->u.error.opcode;
		lun->error_after = cmd->u.error.after;
		lun->error_kind = cmd->u.error.kind;
		lun->error_count = cmd->u.error.count;
		break;
	case TESTSTOR_DELAY:
		adapter->delay = cmd->u.delay.delay;
		break;
	case TESTSTOR_PAUSE:
		if (cmd->u.delay.delay)
			StorPortPause(adapter, cmd->u.delay.delay / 1000);
		else
			StorPortResume(adapter);
		break;
	case TESTSTOR_MEDIUM:
		change_medium(lun, cmd->u.medium.present);
		break;
	case TESTSTOR_COUNTS:
		cmd->u = adapter->counts.u;
		RtlZeroMemory(&adapter->counts, sizeof(adapter->counts));
		break;
	case TESTSTOR_WAIT:
		if (adapter->waiting) {
			cmd->result = 1;
			break;
		}
		IoMarkIrpPending(irp);
		adapter->waiting = irp;
		return;
	case TESTSTOR_WAKE:
		waiting = InterlockedExchangePointer((PVOID *)&adapter->waiting, NULL);
		if (!waiting) {
			cmd->result = 1;
			break;
		}
		((struct teststor_command *)waiting->AssociatedIrp.SystemBuffer)->result = 77;
		waiting->IoStatus.Status = STATUS_SUCCESS;
		waiting->IoStatus.Information = sizeof(*cmd);
		StorPortExtendedFunction(ExtFunctionCompleteServiceIrp, adapter, waiting);
		break;
	case TESTSTOR_FUNCTIONS:
		cmd->result = test_functions(adapter);
		break;
	default:
		cmd->result = ~0u;
	}
	irp->IoStatus.Status = STATUS_SUCCESS;
	irp->IoStatus.Information = sizeof(*cmd);
	StorPortExtendedFunction(ExtFunctionCompleteServiceIrp, adapter, irp);
}

/* the device goes away: nothing may be left */
static void NTAPI complete_service_irp(PVOID extension)
{
	struct adapter *adapter = extension;
	PIRP waiting = InterlockedExchangePointer((PVOID *)&adapter->waiting, NULL);

	if (!waiting)
		return;
	waiting->IoStatus.Status = STATUS_CANCELLED;
	waiting->IoStatus.Information = 0;
	StorPortExtendedFunction(ExtFunctionCompleteServiceIrp, adapter, waiting);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *registry)
{
	HW_INITIALIZATION_DATA data;

	RtlZeroMemory(&data, sizeof(data));
	data.HwInitializationDataSize = sizeof(data);
	data.AdapterInterfaceType = Internal;
	data.HwInitialize = initialize;
	data.HwBuildIo = build_io;
	data.HwStartIo = start_io;
	data.HwFindAdapter = find_adapter;
	data.HwResetBus = reset_bus;
	data.HwAdapterControl = adapter_control;
	data.HwUnitControl = unit_control;
	data.HwFreeAdapterResources = free_adapter;
	data.HwProcessServiceRequest = process_service_request;
	data.HwCompleteServiceIrp = complete_service_irp;
	data.DeviceExtensionSize = sizeof(struct adapter);
	data.SrbExtensionSize = sizeof(struct request);
	data.MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
	data.TaggedQueuing = TRUE;
	data.AutoRequestSense = TRUE;
	data.MultipleRequestPerLu = TRUE;
	data.FeatureSupport = STOR_FEATURE_VIRTUAL_MINIPORT;
#if EXTENDED_REQUESTS
	data.SrbTypeFlags = SRB_TYPE_FLAG_STORAGE_REQUEST_BLOCK;
	data.AddressTypeFlags = ADDRESS_TYPE_FLAG_BTL8;
#endif
	return StorPortInitialize(driver, registry, &data, NULL);
}
