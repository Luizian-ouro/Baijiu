// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A virtual SCSI adapter, for scsi.c: the older kind of driver for virtual
 * drives, a miniport of scsiport.sys.  Its disks and discs are memory.
 */
#include <ntddk.h>
#include <srb.h>
#include <scsi.h>
#include <ntddscsi.h>
#include "testscsi.h"

#define TAG 0x6c777364	/* 'dswl' */
#define MAGIC 0x4c535721

/* The macros that some headers have in their place copy into the wrong direction, and ScsiPort has these, too. */
#undef ScsiPortReadRegisterUchar
#undef ScsiPortReadRegisterUshort
#undef ScsiPortReadRegisterUlong
#undef ScsiPortWriteRegisterUchar
#undef ScsiPortWriteRegisterUshort
#undef ScsiPortWriteRegisterUlong
#undef ScsiPortReadRegisterBufferUchar
#undef ScsiPortReadRegisterBufferUlong
#undef ScsiPortWriteRegisterBufferUshort
#undef ScsiPortMoveMemory
UCHAR NTAPI ScsiPortReadRegisterUchar(PUCHAR);
USHORT NTAPI ScsiPortReadRegisterUshort(PUSHORT);
ULONG NTAPI ScsiPortReadRegisterUlong(PULONG);
VOID NTAPI ScsiPortWriteRegisterUchar(PUCHAR, UCHAR);
VOID NTAPI ScsiPortWriteRegisterUshort(PUSHORT, USHORT);
VOID NTAPI ScsiPortWriteRegisterUlong(PULONG, ULONG);
VOID NTAPI ScsiPortReadRegisterBufferUchar(PUCHAR, PUCHAR, ULONG);
VOID NTAPI ScsiPortReadRegisterBufferUlong(PULONG, PULONG, ULONG);
VOID NTAPI ScsiPortWriteRegisterBufferUshort(PUSHORT, PUSHORT, ULONG);
VOID NTAPI ScsiPortMoveMemory(PVOID, PVOID, ULONG);

struct lun {
	BOOLEAN present;
	BOOLEAN cdrom;
	ULONG sector_size;
	ULONG sectors;
	UCHAR *data;
	ULONG size;
	ULONG error_opcode, error_count, error_kind;
	PSCSI_REQUEST_BLOCK lost;	/* the request that will never end */
	LONG active;
	BOOLEAN ready;
};

/* what ScsiPort has for each unit */
struct unit {
	ULONG magic;
	UCHAR sense_key, sense_code;	/* until somebody asks */
};

struct request {
	struct request *next;
	PSCSI_REQUEST_BLOCK srb;
};

struct shared {
	ULONG adapters;
	ULONG calls;
	BOOLEAN loading;	/* DriverEntry hasn't returned yet */
	PVOID threads[4];
	ULONG thread_count;
	PDRIVER_UNLOAD unload;
};

struct adapter {
	ULONG magic;
	struct shared *shared;
	BOOLEAN legacy;
	BOOLEAN ready;
	volatile BOOLEAN stopped;
	volatile BOOLEAN thread_gone;
	ULONG mode;
	ULONG several;
	PVOID inside_thread;
	struct request *requests;
	UCHAR *uncached;
	KSPIN_LOCK lock;
	KEVENT wake;
	ULONG calls;
	struct testscsi_command counts;
	struct lun luns[TESTSCSI_TARGETS][TESTSCSI_LUNS];
};

static struct shared shared;

/* ScsiPort calls everything of ours with one lock */
static BOOLEAN enter(struct adapter *adapter)
{
	if (InterlockedCompareExchangePointer(&adapter->inside_thread, PsGetCurrentThread(), NULL)) {
		if (adapter->inside_thread != PsGetCurrentThread())
			adapter->counts.u.counts.not_locked++;
		return FALSE;
	}
	return TRUE;
}

static void leave(struct adapter *adapter, BOOLEAN entered)
{
	if (entered)
		InterlockedExchangePointer(&adapter->inside_thread, NULL);
}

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

static struct lun *get_lun(struct adapter *adapter, PSCSI_REQUEST_BLOCK srb)
{
	if (srb->Function != SRB_FUNCTION_EXECUTE_SCSI || srb->PathId || srb->TargetId >= TESTSCSI_TARGETS || srb->Lun >= TESTSCSI_LUNS)
		return NULL;
	return &adapter->luns[srb->TargetId][srb->Lun];
}

/* This adapter doesn't fetch sense data itself: ScsiPort has to ask the unit for them. */
static UCHAR set_sense(struct unit *unit, PSCSI_REQUEST_BLOCK srb, UCHAR key, UCHAR code)
{
	unit->sense_key = key;
	unit->sense_code = code;
	srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
	srb->DataTransferLength = 0;
	return SRB_STATUS_ERROR;
}

static UCHAR answer(PSCSI_REQUEST_BLOCK srb, const void *data, ULONG size)
{
	if (size < srb->DataTransferLength) {
		ScsiPortMoveMemory(srb->DataBuffer, (PVOID)data, size);
		srb->DataTransferLength = size;
		return SRB_STATUS_DATA_OVERRUN;	/* less than wanted, this is no error */
	}
	ScsiPortMoveMemory(srb->DataBuffer, (PVOID)data, srb->DataTransferLength);
	return SRB_STATUS_SUCCESS;
}

static void copy_text(UCHAR *to, const char *from, ULONG size)
{
	while (size--)
		*to++ = *from ? *from++ : ' ';
}

static UCHAR transfer(struct adapter *adapter, struct lun *lun, struct unit *unit, PSCSI_REQUEST_BLOCK srb, BOOLEAN write)
{
	ULONG start = get32(srb->Cdb + 2), count = srb->Cdb[7] << 8 | srb->Cdb[8], size = count * lun->sector_size;
	UCHAR *data = lun->data + start * lun->sector_size;

	if (start > lun->sectors || count > lun->sectors - start)
		return set_sense(unit, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_BLOCK);
	if (write && lun->cdrom)
		return set_sense(unit, srb, SCSI_SENSE_DATA_PROTECT, SCSI_ADSENSE_WRITE_PROTECT);
	if (size > srb->DataTransferLength)
		return SRB_STATUS_INVALID_REQUEST;
	if (size > adapter->counts.u.counts.largest)
		adapter->counts.u.counts.largest = size;
	if (write)
		ScsiPortMoveMemory(data, srb->DataBuffer, size);
	else
		ScsiPortMoveMemory(srb->DataBuffer, data, size);
	srb->DataTransferLength = size;
	return SRB_STATUS_SUCCESS;
}

static UCHAR read_toc(struct lun *lun, struct unit *unit, PSCSI_REQUEST_BLOCK srb)
{
	ULONG end = lun->sectors + 150;
	UCHAR toc[20] = { 0, 18, 1, 1 };

	if (srb->Cdb[2] & 0xf)
		return set_sense(unit, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_INVALID_CDB);
	toc[5] = toc[13] = 0x14;
	toc[6] = 1;
	toc[14] = 0xaa;
	if (srb->Cdb[1] & 2) {
		toc[10] = 2;
		toc[17] = end / 75 / 60;
		toc[18] = end / 75 % 60;
		toc[19] = end % 75;
	} else {
		put32(toc + 16, lun->sectors);
	}
	return answer(srb, toc, sizeof(toc));
}

static UCHAR execute(struct adapter *adapter, struct lun *lun, PSCSI_REQUEST_BLOCK srb)
{
	struct unit *unit = ScsiPortGetLogicalUnit(adapter, srb->PathId, srb->TargetId, srb->Lun);
	UCHAR data[36] = { 0 };

	if (!unit || (unit->magic && unit->magic != MAGIC)) {
		adapter->counts.u.counts.bad_srbs++;
		return SRB_STATUS_INTERNAL_ERROR;
	}
	unit->magic = MAGIC;
	srb->ScsiStatus = SCSISTAT_GOOD;
	switch (srb->Cdb[0]) {
	case SCSIOP_REQUEST_SENSE:
		adapter->counts.u.counts.senses++;
		data[0] = 0x70;
		data[2] = unit->sense_key;
		data[7] = 10;
		data[12] = unit->sense_code;
		unit->sense_key = unit->sense_code = 0;
		return answer(srb, data, 18);
	case SCSIOP_REPORT_LUNS:	/* not in the standard that the units follow */
		adapter->counts.u.counts.report_luns++;
		return set_sense(unit, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_COMMAND);
	case SCSIOP_INQUIRY:
		if (srb->Cdb[1] & 1)
			return set_sense(unit, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_INVALID_CDB);
		data[0] = lun->cdrom ? READ_ONLY_DIRECT_ACCESS_DEVICE : DIRECT_ACCESS_DEVICE;
		data[1] = lun->cdrom ? 0x80 : 0;
		data[2] = 2;	/* SCSI-2 */
		data[3] = 2;
		data[4] = sizeof(data) - 5;
		data[7] = 2;
		copy_text(data + 8, "LSW", 8);
		copy_text(data + 16, lun->cdrom ? "Old test CD" : "Old test disk", 16);
		copy_text(data + 32, "1.0", 4);
		return answer(srb, data, sizeof(data));
	}
	if (lun->error_count && lun->error_opcode == srb->Cdb[0]) {
		lun->error_count--;
		switch (lun->error_kind) {
		case TESTSCSI_ERROR_BUSY:
			srb->ScsiStatus = SCSISTAT_BUSY;
			return SRB_STATUS_BUSY;
		case TESTSCSI_ERROR_MEDIUM:
			return set_sense(unit, srb, SCSI_SENSE_MEDIUM_ERROR, 0x11);
		case TESTSCSI_ERROR_LOST:
			lun->lost = srb;
			return SRB_STATUS_PENDING;
		}
	}
	switch (srb->Cdb[0]) {
	case SCSIOP_TEST_UNIT_READY:
	case SCSIOP_MEDIUM_REMOVAL:
	case SCSIOP_VERIFY:
	case SCSIOP_START_STOP_UNIT:
	case SCSIOP_SYNCHRONIZE_CACHE:
		return SRB_STATUS_SUCCESS;
	case SCSIOP_READ_CAPACITY:
		put32(data, lun->sectors - 1);
		put32(data + 4, lun->sector_size);
		return answer(srb, data, 8);
	case SCSIOP_READ:
	case SCSIOP_WRITE:
		return transfer(adapter, lun, unit, srb, srb->Cdb[0] == SCSIOP_WRITE);
	case SCSIOP_READ_TOC:
		if (lun->cdrom)
			return read_toc(lun, unit, srb);
		break;
	case SCSIOP_MODE_SENSE:
		data[0] = 3;
		return answer(srb, data, 4);
	}
	return set_sense(unit, srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_COMMAND);
}

/***********************************************************************
 * tests of what ScsiPort has for its drivers
 */

static void NTAPI enabled_function(PVOID extension)
{
	struct adapter *adapter = extension;

	adapter->calls |= 2;
}

static void NTAPI disabled_function(PVOID extension)
{
	struct adapter *adapter = extension;
	BOOLEAN entered = enter(adapter);

	adapter->calls |= 1;
	ScsiPortNotification(CallEnableInterrupts, adapter, enabled_function);
	leave(adapter, entered);
}

#define EXPECT(cond) do { if (!(cond)) return __LINE__; } while (0)

static ULONG test_functions(struct adapter *adapter, PSCSI_REQUEST_BLOCK srb)
{
	SCSI_PHYSICAL_ADDRESS address;
	LARGE_INTEGER time, later;
	UCHAR memory[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 }, copy[16];
	ULONG length = 0;

	/* the data of a request is in one piece, and found again */
	address = ScsiPortGetPhysicalAddress(adapter, srb, (UCHAR *)srb->DataBuffer + 100, &length);
	EXPECT(length == srb->DataTransferLength - 100);
	EXPECT(ScsiPortGetVirtualAddress(adapter, address) == (UCHAR *)srb->DataBuffer + 100);
	address = ScsiPortGetPhysicalAddress(adapter, NULL, adapter->uncached + 0x100, &length);
	EXPECT(length == 0x1f00);
	EXPECT(ScsiPortGetVirtualAddress(adapter, address) == adapter->uncached + 0x100);
	address = ScsiPortGetPhysicalAddress(adapter, srb, srb->SrbExtension, &length);
	EXPECT(length == sizeof(struct request));

	address = ScsiPortConvertUlongToPhysicalAddress(0x89abcdef);
	EXPECT(address.QuadPart == 0x89abcdef);
	EXPECT(ScsiPortConvertPhysicalAddressToUlong(address) == 0x89abcdef);

	/* registers are memory here */
	EXPECT(ScsiPortReadRegisterUchar(memory + 1) == 2);
	EXPECT(ScsiPortReadRegisterUshort((USHORT *)(memory + 2)) == 0x0403);
	EXPECT(ScsiPortReadRegisterUlong((ULONG *)(memory + 4)) == 0x08070605);
	ScsiPortWriteRegisterUchar(memory + 1, 0x12);
	ScsiPortWriteRegisterUshort((USHORT *)(memory + 2), 0x3456);
	ScsiPortWriteRegisterUlong((ULONG *)(memory + 4), 0x789abcde);
	EXPECT(memory[0] == 1 && memory[1] == 0x12 && *(USHORT *)(memory + 2) == 0x3456 && *(ULONG *)(memory + 4) == 0x789abcde);
	ScsiPortReadRegisterBufferUlong((ULONG *)memory, (ULONG *)copy, 4);
	EXPECT(RtlCompareMemory(memory, copy, 16) == 16);
	ScsiPortReadRegisterBufferUchar(memory + 8, copy, 3);
	ScsiPortWriteRegisterBufferUshort((USHORT *)(memory + 12), (USHORT *)copy, 2);
	EXPECT(memory[11] == 12 && memory[12] == 9 && memory[13] == 10 && memory[14] == 11 && memory[15] == copy[3]);

	/* nobody has got such hardware */
	EXPECT(ScsiPortValidateRange(adapter, Isa, 0, ScsiPortConvertUlongToPhysicalAddress(0x330), 4, TRUE));
	EXPECT(!ScsiPortGetDeviceBase(adapter, Isa, 0, ScsiPortConvertUlongToPhysicalAddress(0x330), 4, TRUE));
	EXPECT(!ScsiPortGetBusData(adapter, PCIConfiguration, 0, 0, copy, 16));

	ScsiPortQuerySystemTime(&time);
	ScsiPortStallExecution(40000);	/* the time makes steps */
	ScsiPortQuerySystemTime(&later);
	EXPECT(later.QuadPart - time.QuadPart >= 200000);

	EXPECT(!ScsiPortGetLogicalUnit(adapter, 0, 200, 0));
	EXPECT(!ScsiPortGetSrb(adapter, 0, 1, 1, 77));
	ScsiPortLogError(adapter, NULL, 0, 0, 0, SP_INTERNAL_ADAPTER_ERROR, 1);
	ScsiDebugPrint(1, "%s %d\n", "test", 1);
	return 0;
}

static ULONG plug(struct lun *lun, const struct testscsi_command *cmd)
{
	ULONG size = cmd->u.plug.sectors * cmd->u.plug.sector_size;

	if (lun->present)
		return 1;
	if (lun->data)
		ExFreePoolWithTag(lun->data, TAG);
	if (!(lun->data = ExAllocatePoolWithTag(NonPagedPool, size, TAG)))
		return 2;
	RtlZeroMemory(lun->data, size);
	lun->size = size;
	lun->sector_size = cmd->u.plug.sector_size;
	lun->sectors = cmd->u.plug.sectors;
	lun->cdrom = cmd->u.plug.cdrom != 0;
	lun->error_count = 0;
	lun->present = TRUE;
	return 0;
}

static UCHAR io_control(struct adapter *adapter, PSCSI_REQUEST_BLOCK srb)
{
	struct testscsi_command *cmd = srb->DataBuffer;
	ULONG calls, find_adapter, initialize;
	struct lun *lun;

	if (srb->DataTransferLength < sizeof(cmd->header) || RtlCompareMemory(cmd->header.Signature, TESTSCSI_SIGNATURE, 8) != 8)
		return SRB_STATUS_INVALID_REQUEST;
	if (srb->DataTransferLength < sizeof(*cmd) || cmd->target >= TESTSCSI_TARGETS || cmd->lun >= TESTSCSI_LUNS)
		return SRB_STATUS_INVALID_REQUEST;
	lun = &adapter->luns[cmd->target][cmd->lun];
	cmd->header.ReturnCode = 0;
	switch (cmd->header.ControlCode) {
	case TESTSCSI_PLUG:
		cmd->header.ReturnCode = plug(lun, cmd);
		ScsiPortNotification(BusChangeDetected, adapter, 0);
		break;
	case TESTSCSI_UNPLUG:
		lun->present = FALSE;
		ScsiPortNotification(BusChangeDetected, adapter, 0);
		break;
	case TESTSCSI_PUT:
		if (!lun->present || cmd->u.put.size > TESTSCSI_DATA || cmd->u.put.offset > lun->size ||
		    cmd->u.put.size > lun->size - cmd->u.put.offset)
			return SRB_STATUS_INVALID_REQUEST;
		RtlCopyMemory(lun->data + cmd->u.put.offset, cmd->u.put.data, cmd->u.put.size);
		break;
	case TESTSCSI_ERROR:
		lun->error_opcode = cmd->u.error.opcode;
		lun->error_kind = cmd->u.error.kind;
		lun->error_count = cmd->u.error.count;
		break;
	case TESTSCSI_MODE:
		adapter->mode = cmd->u.mode.mode;
		adapter->several = cmd->u.mode.several;
		break;
	case TESTSCSI_COUNTS:
		calls = adapter->calls;
		find_adapter = adapter->counts.u.counts.find_adapter;
		initialize = adapter->counts.u.counts.initialize;
		adapter->counts.u.counts.legacy = adapter->legacy;
		adapter->counts.u.counts.adapters = shared.adapters;
		if (calls && calls != 3)	/* both functions, or none */
			adapter->counts.u.counts.bad_srbs += 1000;
		cmd->u = adapter->counts.u;
		RtlZeroMemory(&adapter->counts.u, FIELD_OFFSET(struct testscsi_command, u.counts.argument) -
						  FIELD_OFFSET(struct testscsi_command, u));
		adapter->counts.u.counts.find_adapter = find_adapter;
		adapter->counts.u.counts.initialize = initialize;
		break;
	case TESTSCSI_FUNCTIONS:
		cmd->header.ReturnCode = test_functions(adapter, srb);
		adapter->calls = 0;
		ScsiPortNotification(CallDisableInterrupts, adapter, disabled_function);
		break;
	default:
		return SRB_STATUS_INVALID_REQUEST;
	}
	return SRB_STATUS_SUCCESS;
}

/***********************************************************************
 * requests
 */

static UCHAR do_request(struct adapter *adapter, PSCSI_REQUEST_BLOCK srb)
{
	struct lun *lun = get_lun(adapter, srb);

	switch (srb->Function) {
	case SRB_FUNCTION_IO_CONTROL:
		return io_control(adapter, srb);
	case SRB_FUNCTION_EXECUTE_SCSI:
		if (!lun || !lun->present)
			return SRB_STATUS_SELECTION_TIMEOUT;
		return execute(adapter, lun, srb);
	case SRB_FUNCTION_FLUSH:
	case SRB_FUNCTION_SHUTDOWN:
		return SRB_STATUS_SUCCESS;
	}
	adapter->counts.u.counts.others++;
	return SRB_STATUS_INVALID_REQUEST;
}

static void finish(struct adapter *adapter, PSCSI_REQUEST_BLOCK srb)
{
	struct lun *lun = get_lun(adapter, srb);
	LONG tag = (srb->SrbFlags & SRB_FLAGS_QUEUE_ACTION_ENABLE) ? srb->QueueTag : SP_UNTAGGED;
	struct request *request = srb->SrbExtension;

	/* it has to be the only one that isn't tagged, or one of several with different tags */
	if ((lun && ScsiPortGetSrb(adapter, srb->PathId, srb->TargetId, srb->Lun, tag) != srb) || request->srb != srb)
		adapter->counts.u.counts.bad_srbs++;
	if (!(srb->SrbStatus = do_request(adapter, srb)))
		return;
	if (lun)
		lun->active--;
	ScsiPortNotification(RequestComplete, adapter, srb);
}

static struct request *get_requests(struct adapter *adapter)
{
	struct request *list;
	KIRQL irql;

	KeAcquireSpinLock(&adapter->lock, &irql);
	list = adapter->requests;
	adapter->requests = NULL;
	KeReleaseSpinLock(&adapter->lock, irql);
	return list;
}

static void finish_all(struct adapter *adapter)
{
	struct request *list = get_requests(adapter), *next;

	/* the last one first, nobody promises an order */
	for (; list; list = next) {
		next = list->next;
		finish(adapter, list->srb);
	}
}

static void want_next(struct adapter *adapter, PSCSI_REQUEST_BLOCK srb, BOOLEAN same)
{
	struct lun *lun = get_lun(adapter, srb);

	adapter->ready = TRUE;
	if (same && lun) {
		lun->ready = TRUE;
		ScsiPortNotification(NextLuRequest, adapter, srb->PathId, srb->TargetId, srb->Lun);
	} else {
		ScsiPortNotification(NextRequest, adapter);
	}
}

static void NTAPI timer(PVOID extension)
{
	struct adapter *adapter = extension;
	BOOLEAN entered = enter(adapter);

	adapter->counts.u.counts.timer++;
	finish_all(adapter);
	if (!adapter->ready) {
		adapter->ready = TRUE;
		ScsiPortNotification(NextRequest, adapter);
	}
	leave(adapter, entered);
}

static BOOLEAN NTAPI start_io(PVOID extension, PSCSI_REQUEST_BLOCK srb)
{
	struct adapter *adapter = extension;
	struct request *request = srb->SrbExtension;
	struct lun *lun = get_lun(adapter, srb);
	BOOLEAN entered = enter(adapter);
	KIRQL irql;

	adapter->counts.u.counts.start_io++;
	if (srb->SrbFlags & SRB_FLAGS_QUEUE_ACTION_ENABLE)
		adapter->counts.u.counts.tagged++;
	if (!adapter->ready || (lun && lun->active && !lun->ready))
		adapter->counts.u.counts.not_wanted++;
	adapter->ready = FALSE;
	if (lun) {
		lun->ready = FALSE;
		lun->active++;
		if (lun->active > (LONG)adapter->counts.u.counts.at_once)
			adapter->counts.u.counts.at_once = lun->active;
	}
	if (srb->Length != sizeof(*srb) || !request)
		adapter->counts.u.counts.bad_srbs++;
	request->srb = srb;
	if (adapter->mode == TESTSCSI_AT_ONCE || srb->Function == SRB_FUNCTION_IO_CONTROL) {
		finish(adapter, srb);
		want_next(adapter, srb, adapter->several);
	} else {
		KeAcquireSpinLock(&adapter->lock, &irql);
		request->next = adapter->requests;
		adapter->requests = request;
		KeReleaseSpinLock(&adapter->lock, irql);
		if (adapter->mode == TESTSCSI_THREAD) {
			KeSetEvent(&adapter->wake, IO_NO_INCREMENT, FALSE);
		} else {
			ScsiPortNotification(RequestTimerCall, adapter, timer, 5000);
			if (adapter->several)
				want_next(adapter, srb, TRUE);
		}
	}
	leave(adapter, entered);
	return TRUE;
}

static void NTAPI worker(PVOID arg)
{
	struct adapter *adapter = arg;

	for (;;) {
		KeWaitForSingleObject(&adapter->wake, Executive, KernelMode, FALSE, NULL);
		if (adapter->stopped) {
			adapter->thread_gone = TRUE;
			break;
		}
		finish_all(adapter);
		if (!adapter->ready) {
			adapter->ready = TRUE;
			ScsiPortNotification(NextRequest, adapter);
		}
	}
	PsTerminateSystemThread(STATUS_SUCCESS);
}

static ULONG NTAPI find_adapter(PVOID extension, PVOID context, PVOID bus, PCHAR argument,
				PPORT_CONFIGURATION_INFORMATION config, PBOOLEAN again)
{
	struct adapter *adapter = extension;
	ULONG i;

	if (adapter->magic || context != &shared || config->Length != sizeof(*config))
		return SP_RETURN_BAD_CONFIG;
	if (config->MaximumNumberOfTargets != SCSI_MAXIMUM_TARGETS || config->MaximumNumberOfLogicalUnits != SCSI_MAXIMUM_LOGICAL_UNITS ||
	    config->MaximumTransferLength != SP_UNINITIALIZED_VALUE || config->SrbExtensionSize != 1 ||
	    config->SpecificLuExtensionSize != sizeof(struct unit) || !config->TaggedQueuing || config->AutoRequestSense)
		return SP_RETURN_BAD_CONFIG;
	/* a driver that looks for its adapters itself: the first call finds one, the second nothing, the third another */
	if (shared.calls++ == 1 && argument && !strcmp(argument, "two adapters")) {
		*again = TRUE;
		return SP_RETURN_NOT_FOUND;
	}
	*again = argument && !strcmp(argument, "two adapters") && shared.calls < 3;
	adapter->magic = MAGIC;
	adapter->legacy = shared.loading;
	adapter->ready = TRUE;
	adapter->mode = TESTSCSI_TIMER;
	adapter->several = TRUE;
	for (i = 0; argument && argument[i] && i < sizeof(adapter->counts.u.counts.argument) - 1; i++)
		adapter->counts.u.counts.argument[i] = argument[i];
	adapter->counts.u.counts.find_adapter++;
	KeInitializeSpinLock(&adapter->lock);
	KeInitializeEvent(&adapter->wake, SynchronizationEvent, FALSE);

	config->NumberOfBuses = 1;
	config->InitiatorBusId[0] = 7;
	config->MaximumNumberOfTargets = TESTSCSI_TARGETS;
	config->MaximumNumberOfLogicalUnits = TESTSCSI_LUNS;
	config->MaximumTransferLength = 128 * 1024;
	config->NumberOfPhysicalBreaks = 33;
	config->ScatterGather = TRUE;
	config->Master = TRUE;
	config->CachesData = FALSE;
	config->SrbExtensionSize = sizeof(struct request);
	if (!(adapter->uncached = ScsiPortGetUncachedExtension(adapter, config, 0x2000)))
		return SP_RETURN_ERROR;
	return SP_RETURN_FOUND;
}

/* the driver is for two kinds of buses, and there is nothing on this one */
static ULONG NTAPI find_no_adapter(PVOID extension, PVOID context, PVOID bus, PCHAR argument,
				   PPORT_CONFIGURATION_INFORMATION config, PBOOLEAN again)
{
	*again = FALSE;
	return SP_RETURN_NOT_FOUND;
}

static BOOLEAN NTAPI initialize(PVOID extension)
{
	struct adapter *adapter = extension;
	BOOLEAN entered = enter(adapter);
	HANDLE handle;

	adapter->counts.u.counts.initialize++;
	shared.adapters++;
	if (shared.thread_count == 4 || PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, NULL, NULL, NULL, worker, adapter))
		return FALSE;
	ObReferenceObjectByHandle(handle, THREAD_ALL_ACCESS, NULL, KernelMode, &shared.threads[shared.thread_count++], NULL);
	ZwClose(handle);
	leave(adapter, entered);
	return TRUE;
}

static BOOLEAN NTAPI reset_bus(PVOID extension, ULONG path)
{
	struct adapter *adapter = extension;
	BOOLEAN entered = enter(adapter);
	ULONG i;

	adapter->counts.u.counts.bus_resets++;
	get_requests(adapter);
	for (i = 0; i < TESTSCSI_TARGETS * TESTSCSI_LUNS; i++) {
		adapter->luns[i / TESTSCSI_LUNS][i % TESTSCSI_LUNS].lost = NULL;
		adapter->luns[i / TESTSCSI_LUNS][i % TESTSCSI_LUNS].active = 0;
	}
	ScsiPortCompleteRequest(adapter, path, SP_UNTAGGED, SP_UNTAGGED, SRB_STATUS_BUS_RESET);
	adapter->ready = TRUE;
	leave(adapter, entered);
	return TRUE;
}

static SCSI_ADAPTER_CONTROL_STATUS NTAPI adapter_control(PVOID extension, SCSI_ADAPTER_CONTROL_TYPE type, PVOID parameters)
{
	PSCSI_SUPPORTED_CONTROL_TYPE_LIST list = parameters;
	struct adapter *adapter = extension;
	ULONG i;

	switch (type) {
	case ScsiQuerySupportedControlTypes:
		for (i = 0; i < list->MaxControlType; i++)
			if (i == ScsiQuerySupportedControlTypes || i == ScsiStopAdapter || i == ScsiRestartAdapter)
				list->SupportedTypeList[i] = TRUE;
		return ScsiAdapterControlSuccess;
	case ScsiStopAdapter:
		ScsiPortNotification(RequestTimerCall, adapter, timer, 0);
		adapter->stopped = TRUE;
		KeSetEvent(&adapter->wake, IO_NO_INCREMENT, FALSE);
		while (!adapter->thread_gone)
			ScsiPortStallExecution(100);
		for (i = 0; i < TESTSCSI_TARGETS * TESTSCSI_LUNS; i++)
			if (adapter->luns[i / TESTSCSI_LUNS][i % TESTSCSI_LUNS].data) {
				ExFreePoolWithTag(adapter->luns[i / TESTSCSI_LUNS][i % TESTSCSI_LUNS].data, TAG);
				adapter->luns[i / TESTSCSI_LUNS][i % TESTSCSI_LUNS].data = NULL;
				adapter->luns[i / TESTSCSI_LUNS][i % TESTSCSI_LUNS].present = FALSE;
			}
		shared.adapters--;
		return ScsiAdapterControlSuccess;
	default:
		return ScsiAdapterControlUnsuccessful;
	}
}

/* the threads must not be in our code any more */
static void NTAPI unload(PDRIVER_OBJECT driver)
{
	while (shared.thread_count) {
		KeWaitForSingleObject(shared.threads[--shared.thread_count], Executive, KernelMode, FALSE, NULL);
		ObDereferenceObject(shared.threads[shared.thread_count]);
	}
	shared.unload(driver);
}

ULONG NTAPI DriverEntry(PVOID arg1, PVOID arg2)
{
	HW_INITIALIZATION_DATA data;
	PDRIVER_OBJECT driver = arg1;
	ULONG ret, other;

	RtlZeroMemory(&data, sizeof(data));
	data.HwInitializationDataSize = sizeof(data);
	data.AdapterInterfaceType = Internal;
	data.HwInitialize = initialize;
	data.HwStartIo = start_io;
	data.HwFindAdapter = find_adapter;
	data.HwResetBus = reset_bus;
	data.HwAdapterControl = adapter_control;
	data.DeviceExtensionSize = sizeof(struct adapter);
	data.SpecificLuExtensionSize = sizeof(struct unit);
	data.SrbExtensionSize = 1;	/* it says more later */
	data.MapBuffers = TRUE;
	data.NeedPhysicalAddresses = TRUE;
	data.TaggedQueuing = TRUE;
	data.MultipleRequestPerLu = TRUE;

	shared.loading = TRUE;
	ret = ScsiPortInitialize(driver, arg2, &data, &shared);
	/* this structure had one member less in Windows NT */
	data.HwInitializationDataSize = FIELD_OFFSET(HW_INITIALIZATION_DATA, HwAdapterControl);
	data.AdapterInterfaceType = PCIBus;
	data.HwFindAdapter = find_no_adapter;
	other = ScsiPortInitialize(driver, arg2, &data, &shared);
	shared.loading = FALSE;
	if (other != (ULONG)STATUS_DEVICE_DOES_NOT_EXIST)
		return STATUS_UNSUCCESSFUL;
	if (NT_SUCCESS(ret)) {
		shared.unload = driver->DriverUnload;
		driver->DriverUnload = unload;
	}
	return ret;	/* success if one of them has worked */
}
