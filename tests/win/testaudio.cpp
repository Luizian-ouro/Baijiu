// SPDX-License-Identifier: LGPL-2.1-or-later
/* A driver with two virtual cables: what is played at one end is recorded at the other, sample by sample. The
 * first one is a WaveCyclic device, whose buffers the port copies, the second one a WaveRT device, whose buffers
 * programs can write to and read from themselves. */
#define PC_IMPLEMENTATION
#define NOBITMAP
#include <initguid.h>
/* mingw-w64's kernel headers aren't made for C++, and they lack some things */
#include <intrin.h>
#define InterlockedBitTestAndSet wdm_InterlockedBitTestAndSet
#define InterlockedBitTestAndReset wdm_InterlockedBitTestAndReset
extern "C" {
#include <wdm.h>
PHYSICAL_ADDRESS NTAPI MmGetPhysicalAddress(PVOID);
}
#ifndef DECLSPEC_NOVTABLE
#define DECLSPEC_NOVTABLE
#endif
#ifndef DECLSPEC_NOTHROW
#define DECLSPEC_NOTHROW
#endif
typedef WCHAR TCHAR;
#include <windef.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
typedef struct { ULONG FifoSize, ChipsetDelay, CodecDelay; } KSRTAUDIO_HWLATENCY;
typedef struct {
	PVOID		Register;
	ULONG		Width;
	ULONGLONG	Numerator, Denominator;
	ULONG		Accuracy;
} KSRTAUDIO_HWREGISTER;
#include <portcls.h>
#include "testaudio.h"

#define min(a, b)	((a) < (b) ? (a) : (b))
#define max(a, b)	((a) > (b) ? (a) : (b))
#define FRAME_SIZE	(CHANNELS * BITS / 8)
#define TICK_MS		5
#define TAG		0x61574c54

DEFINE_GUID(kernel_IID_IUnknown, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0x46);
DEFINE_GUID(name_line, 0x5a1b3a21, 0x6c1f, 0x4e0c, 0x9b, 0x7a, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66);

/* the C++ runtime */
void *operator new(size_t size, POOL_TYPE type) noexcept
{
	return ExAllocatePoolWithTag(type, size, TAG);
}
void operator delete(void *ptr) { if (ptr) ExFreePoolWithTag(ptr, TAG); }
void operator delete(void *ptr, size_t) { if (ptr) ExFreePoolWithTag(ptr, TAG); }
void operator delete(void *ptr, POOL_TYPE) { if (ptr) ExFreePoolWithTag(ptr, TAG); }
extern "C" void __cxa_pure_virtual(void) { KeBugCheckEx(0xdead, 0, 0, 0, 0); }

/***********************************************************************
 * the cables
 */

struct end
{
	BYTE		*buffer;	/* of the "hardware" */
	ULONG		 size;
	ULONGLONG	 pos;		/* bytes since the start */
	ULONG		 period;	/* bytes between two notifications */
	ULONG		 rest;		/* bytes until the next one */
	BOOLEAN		 running;
	KEVENT		*event;		/* one of the two ways of notification */
	IPortWaveCyclic	*port;
	IServiceGroup	*group;
};

struct cable
{
	KSPIN_LOCK	 lock;
	KTIMER		 timer;
	KDPC		 dpc;
	BOOLEAN		 active;
	ULONGLONG	 start;
	ULONGLONG	 done;		/* frames since then */
	struct end	*ends[2];	/* for playing and for recording */
};

static struct cable cables[2];

static void move(struct end *end, BYTE *data, ULONG size, BOOLEAN record)
{
	ULONG offset, count;

	while (size) {
		offset = end->pos % end->size;
		count = min(size, end->size - offset);
		if (record) RtlCopyMemory(end->buffer + offset, data, count);
		else RtlCopyMemory(data, end->buffer + offset, count);
		end->pos += count;
		data += count;
		size -= count;
	}
}

static BOOLEAN count_period(struct end *end, ULONG size)
{
	if (!end->period) return FALSE;
	if (end->rest > size) {
		end->rest -= size;
		return FALSE;
	}
	end->rest = end->period - (size - end->rest) % end->period;
	return TRUE;
}

/* do what has been due until now */
static void update(struct cable *cable)
{
	BOOLEAN notify[2] = { FALSE, FALSE };
	BYTE data[64 * FRAME_SIZE];
	ULONGLONG now;
	ULONG count;
	int i;

	if (!cable->active) return;
	now = (KeQueryInterruptTime() - cable->start) * RATE / 10000000;
	while (cable->done < now) {
		count = (ULONG)min(now - cable->done, 64) * FRAME_SIZE;
		if (cable->ends[0] && cable->ends[0]->running) move(cable->ends[0], data, count, FALSE);
		else RtlZeroMemory(data, count);
		if (cable->ends[1] && cable->ends[1]->running) move(cable->ends[1], data, count, TRUE);
		for (i = 0; i < 2; i++)
			if (cable->ends[i] && cable->ends[i]->running && count_period(cable->ends[i], count)) notify[i] = TRUE;
		cable->done += count / FRAME_SIZE;
	}
	for (i = 0; i < 2; i++) {
		if (!notify[i]) continue;
		if (cable->ends[i]->event) KeSetEvent(cable->ends[i]->event, 0, FALSE);
		if (cable->ends[i]->port) cable->ends[i]->port->Notify(cable->ends[i]->group);
	}
}

static void NTAPI timer_dpc(KDPC *dpc, void *context, void *arg1, void *arg2)
{
	struct cable *cable = (struct cable *)context;

	KeAcquireSpinLockAtDpcLevel(&cable->lock);
	update(cable);
	KeReleaseSpinLockFromDpcLevel(&cable->lock);
}

/* returns FALSE if the end is used already */
static BOOLEAN connect(struct cable *cable, struct end *end, BOOLEAN capture)
{
	BOOLEAN ret;
	KIRQL irql;

	KeAcquireSpinLock(&cable->lock, &irql);
	ret = !cable->ends[capture];
	if (ret) cable->ends[capture] = end;
	KeReleaseSpinLock(&cable->lock, irql);
	return ret;
}

static void disconnect(struct cable *cable, struct end *end)
{
	KIRQL irql;
	int i;

	KeAcquireSpinLock(&cable->lock, &irql);
	for (i = 0; i < 2; i++) if (cable->ends[i] == end) cable->ends[i] = NULL;
	KeReleaseSpinLock(&cable->lock, irql);
}

static NTSTATUS set_state(struct cable *cable, struct end *end, KSSTATE state)
{
	BOOLEAN active;
	LARGE_INTEGER due;
	KIRQL irql;

	if (state == KSSTATE_RUN && !end->buffer) return STATUS_INVALID_DEVICE_STATE;
	KeAcquireSpinLock(&cable->lock, &irql);
	update(cable);
	end->running = state == KSSTATE_RUN;
	if (state == KSSTATE_STOP) end->pos = 0;
	if (end->running && !end->rest) end->rest = end->period;
	active = (cable->ends[0] && cable->ends[0]->running) || (cable->ends[1] && cable->ends[1]->running);
	if (active && !cable->active) {
		cable->start = KeQueryInterruptTime();
		cable->done = 0;
		due.QuadPart = -TICK_MS * 10000;
		KeSetTimerEx(&cable->timer, due, TICK_MS, &cable->dpc);
	}
	if (!active && cable->active) KeCancelTimer(&cable->timer);
	cable->active = active;
	KeReleaseSpinLock(&cable->lock, irql);
	return STATUS_SUCCESS;
}

static ULONGLONG get_position(struct cable *cable, struct end *end)
{
	ULONGLONG ret;
	KIRQL irql;

	KeAcquireSpinLock(&cable->lock, &irql);
	update(cable);
	ret = end->pos;
	KeReleaseSpinLock(&cable->lock, irql);
	return ret;
}

static NTSTATUS check_format(const KSDATAFORMAT *format)
{
	const KSDATAFORMAT_WAVEFORMATEX *wave = (const KSDATAFORMAT_WAVEFORMATEX *)format;
	const WAVEFORMATEX *fmt = &wave->WaveFormatEx;

	if (format->FormatSize < sizeof(*wave) || !IsEqualGUID(format->MajorFormat, KSDATAFORMAT_TYPE_AUDIO) ||
	    !IsEqualGUID(format->Specifier, KSDATAFORMAT_SPECIFIER_WAVEFORMATEX) ||
	    !IsEqualGUID(format->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) ||
	    (fmt->wFormatTag != WAVE_FORMAT_PCM && fmt->wFormatTag != WAVE_FORMAT_EXTENSIBLE) ||
	    fmt->nSamplesPerSec != RATE || fmt->nChannels != CHANNELS || fmt->wBitsPerSample != BITS)
		return STATUS_INVALID_PARAMETER;
	return STATUS_SUCCESS;
}

/***********************************************************************
 * objects
 */

#define IUNKNOWN_METHODS() \
	STDMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&ref); } \
	STDMETHODIMP_(ULONG) Release() \
	{ \
		ULONG ret = InterlockedDecrement(&ref); \
		if (!ret) delete this; \
		return ret; \
	} \
	LONG ref;

static BOOLEAN is_unknown(REFIID iid)
{
	return IsEqualGUID(iid, kernel_IID_IUnknown);
}

/***********************************************************************
 * streams of the WaveCyclic device
 */

class CyclicStream : public IMiniportWaveCyclicStream, public IDmaChannel
{
public:
	IUNKNOWN_METHODS()
	struct cable *cable;
	struct end end;
	ULONG allocated;

	CyclicStream() : ref(1), cable(&cables[0]), end(), allocated(0) {}
	virtual ~CyclicStream()
	{
		disconnect(cable, &end);
		if (end.port) end.port->Release();
		if (end.group) end.group->Release();
		if (end.buffer) ExFreePoolWithTag(end.buffer, TAG);
	}

	STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID iid, void **out)
	{
		if (is_unknown(iid) || IsEqualGUID(iid, IID_IMiniportWaveCyclicStream))
			*out = static_cast<IMiniportWaveCyclicStream *>(this);
		else if (IsEqualGUID(iid, IID_IDmaChannel)) *out = static_cast<IDmaChannel *>(this);
		else {
			*out = NULL;
			return STATUS_INVALID_PARAMETER;
		}
		AddRef();
		return STATUS_SUCCESS;
	}

	STDMETHODIMP_(NTSTATUS) SetFormat(PKSDATAFORMAT format) { return check_format(format); }

	STDMETHODIMP_(ULONG) SetNotificationFreq(ULONG interval, PULONG frame_size)
	{
		end.period = RATE * interval / 1000 * FRAME_SIZE;
		*frame_size = end.period;
		return interval;
	}

	STDMETHODIMP_(NTSTATUS) SetState(KSSTATE state) { return set_state(cable, &end, state); }

	STDMETHODIMP_(NTSTATUS) GetPosition(PULONG position)
	{
		*position = end.size ? (ULONG)(get_position(cable, &end) % end.size) : 0;
		return STATUS_SUCCESS;
	}

	STDMETHODIMP_(NTSTATUS) NormalizePhysicalPosition(PLONGLONG position)
	{
		*position = *position * 10000000 / (RATE * FRAME_SIZE);
		return STATUS_SUCCESS;
	}

	STDMETHODIMP_(void) Silence(PVOID buffer, ULONG count) { RtlZeroMemory(buffer, count); }

	/* there is no DMA, the port has to use these functions */
	STDMETHODIMP_(NTSTATUS) AllocateBuffer(ULONG size, PPHYSICAL_ADDRESS)
	{
		if (end.buffer) return STATUS_INVALID_DEVICE_STATE;
		if (!(end.buffer = (BYTE *)ExAllocatePoolWithTag(NonPagedPool, size, TAG))) return STATUS_NO_MEMORY;
		RtlZeroMemory(end.buffer, size);
		end.size = allocated = size;
		return STATUS_SUCCESS;
	}
	STDMETHODIMP_(void) FreeBuffer()
	{
		if (end.buffer) ExFreePoolWithTag(end.buffer, TAG);
		end.buffer = NULL;
		end.size = allocated = 0;
	}
	STDMETHODIMP_(ULONG) TransferCount() { return end.size; }
	STDMETHODIMP_(ULONG) MaximumBufferSize() { return allocated; }
	STDMETHODIMP_(ULONG) AllocatedBufferSize() { return allocated; }
	STDMETHODIMP_(ULONG) BufferSize() { return end.size; }
	STDMETHODIMP_(void) SetBufferSize(ULONG size) { if (size && size <= allocated) end.size = size; }
	STDMETHODIMP_(PVOID) SystemAddress() { return end.buffer; }
	STDMETHODIMP_(PHYSICAL_ADDRESS) PhysicalAddress() { return MmGetPhysicalAddress(end.buffer); }
	STDMETHODIMP_(PADAPTER_OBJECT) GetAdapterObject() { return NULL; }
	STDMETHODIMP_(void) CopyTo(PVOID dst, PVOID src, ULONG count) { RtlCopyMemory(dst, src, count); }
	STDMETHODIMP_(void) CopyFrom(PVOID dst, PVOID src, ULONG count) { RtlCopyMemory(dst, src, count); }
};

/***********************************************************************
 * streams of the WaveRT device
 */

class RealtimeStream : public IMiniportWaveRTStreamNotification
{
public:
	IUNKNOWN_METHODS()
	struct cable *cable;
	struct end end;
	IPortWaveRTStream *port;

	RealtimeStream() : ref(1), cable(&cables[1]), end(), port(NULL) {}
	virtual ~RealtimeStream()
	{
		disconnect(cable, &end);
		if (port) port->Release();
	}

	STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID iid, void **out)
	{
		*out = NULL;
		if (!is_unknown(iid) && !IsEqualGUID(iid, IID_IMiniportWaveRTStream) &&
		    !IsEqualGUID(iid, IID_IMiniportWaveRTStreamNotification)) return STATUS_INVALID_PARAMETER;
		*out = static_cast<IMiniportWaveRTStreamNotification *>(this);
		AddRef();
		return STATUS_SUCCESS;
	}

	STDMETHODIMP_(NTSTATUS) SetFormat(PKSDATAFORMAT format) { return check_format(format); }
	STDMETHODIMP_(NTSTATUS) SetState(KSSTATE state) { return set_state(cable, &end, state); }

	STDMETHODIMP_(NTSTATUS) GetPosition(PKSAUDIO_POSITION position)
	{
		position->PlayOffset = position->WriteOffset = end.size ? get_position(cable, &end) % end.size : 0;
		return STATUS_SUCCESS;
	}

	NTSTATUS allocate(ULONG count, ULONG size, PMDL *mdl, ULONG *actual, ULONG *offset, MEMORY_CACHING_TYPE *type)
	{
		PHYSICAL_ADDRESS high;

		/* the halves have to have the same size */
		size -= size % (FRAME_SIZE * 2);
		if (!size) return STATUS_INVALID_PARAMETER;
		high.QuadPart = -1;
		if (!(*mdl = port->AllocatePagesForMdl(high, size))) return STATUS_INSUFFICIENT_RESOURCES;
		if (!(end.buffer = (BYTE *)port->MapAllocatedPages(*mdl, MmCached))) {
			port->FreePagesFromMdl(*mdl);
			return STATUS_INSUFFICIENT_RESOURCES;
		}
		RtlZeroMemory(end.buffer, size);
		end.size = size;
		end.period = count ? size / count : 0;
		*actual = size;
		*offset = 0;
		*type = MmCached;
		return STATUS_SUCCESS;
	}

	STDMETHODIMP_(NTSTATUS) AllocateAudioBuffer(ULONG size, PMDL *mdl, ULONG *actual, ULONG *offset,
						    MEMORY_CACHING_TYPE *type)
	{
		return allocate(0, size, mdl, actual, offset, type);
	}
	STDMETHODIMP_(NTSTATUS) AllocateBufferWithNotification(ULONG count, ULONG size, PMDL *mdl, ULONG *actual,
							       ULONG *offset, MEMORY_CACHING_TYPE *type)
	{
		if (count != 1 && count != 2) return STATUS_INVALID_PARAMETER;
		return allocate(count, size, mdl, actual, offset, type);
	}
	STDMETHODIMP_(VOID) FreeAudioBuffer(PMDL mdl, ULONG size)
	{
		if (!mdl) return;
		port->UnmapAllocatedPages(end.buffer, mdl);
		port->FreePagesFromMdl(mdl);
		end.buffer = NULL;
		end.size = 0;
	}
	STDMETHODIMP_(VOID) FreeBufferWithNotification(PMDL mdl, ULONG size) { FreeAudioBuffer(mdl, size); }

	STDMETHODIMP_(VOID) GetHWLatency(KSRTAUDIO_HWLATENCY *latency)
	{
		latency->FifoSize = 64 * FRAME_SIZE;
		latency->ChipsetDelay = latency->CodecDelay = 0;
	}
	STDMETHODIMP_(NTSTATUS) GetPositionRegister(KSRTAUDIO_HWREGISTER *) { return STATUS_NOT_IMPLEMENTED; }
	STDMETHODIMP_(NTSTATUS) GetClockRegister(KSRTAUDIO_HWREGISTER *) { return STATUS_NOT_IMPLEMENTED; }

	NTSTATUS set_event(PKEVENT old_event, PKEVENT event)
	{
		NTSTATUS status = STATUS_UNSUCCESSFUL;
		KIRQL irql;

		KeAcquireSpinLock(&cable->lock, &irql);
		if (end.event == old_event) {
			end.event = event;
			status = STATUS_SUCCESS;
		}
		KeReleaseSpinLock(&cable->lock, irql);
		return status;
	}
	STDMETHODIMP_(NTSTATUS) RegisterNotificationEvent(PKEVENT event) { return set_event(NULL, event); }
	STDMETHODIMP_(NTSTATUS) UnregisterNotificationEvent(PKEVENT event) { return set_event(event, NULL); }
};

/***********************************************************************
 * the filters for streams: pin 0 plays, 2 records, 1 and 3 are where the topology filter is connected
 */

static KSDATARANGE_AUDIO audio_range =
{
	{ { sizeof(KSDATARANGE_AUDIO), 0, 0, 0, { STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO) },
	    { STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM) }, { STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX) } } },
	CHANNELS, BITS, BITS, RATE, RATE
};
static KSDATARANGE bridge_range =
{
	{ sizeof(KSDATARANGE), 0, 0, 0, { STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO) },
	  { STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG) }, { STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE) } }
};
static PKSDATARANGE audio_ranges[] = { (PKSDATARANGE)&audio_range };
static PKSDATARANGE bridge_ranges[] = { &bridge_range };

#define STREAM_PIN(flow, dir, category) \
	{ 1, 1, 0, NULL, { 0, NULL, 0, NULL, ARRAYSIZE(audio_ranges), audio_ranges, flow, dir, category, NULL, { 0 } } }
#define BRIDGE_PIN(flow, category, name) \
	{ 0, 0, 0, NULL, { 0, NULL, 0, NULL, ARRAYSIZE(bridge_ranges), bridge_ranges, flow, KSPIN_COMMUNICATION_NONE, \
			   category, name, { 0 } } }

static const PCPIN_DESCRIPTOR wave_pins[] =
{
	STREAM_PIN(KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_SINK, &KSCATEGORY_AUDIO),
	BRIDGE_PIN(KSPIN_DATAFLOW_OUT, &KSCATEGORY_AUDIO, NULL),
	STREAM_PIN(KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_SINK, &PINNAME_CAPTURE),
	BRIDGE_PIN(KSPIN_DATAFLOW_IN, &KSCATEGORY_AUDIO, NULL),
};
static const PCCONNECTION_DESCRIPTOR wave_connections[] =
{
	{ PCFILTER_NODE, 0, PCFILTER_NODE, 1 },
	{ PCFILTER_NODE, 3, PCFILTER_NODE, 2 },
};
static const PCFILTER_DESCRIPTOR wave_filter =
{
	0, NULL, sizeof(PCPIN_DESCRIPTOR), ARRAYSIZE(wave_pins), wave_pins, sizeof(PCNODE_DESCRIPTOR), 0, NULL,
	ARRAYSIZE(wave_connections), wave_connections, 0, NULL
};

/* let the port find the format */
#define MINIPORT_METHODS(filter) \
	STDMETHODIMP_(NTSTATUS) GetDescription(PPCFILTER_DESCRIPTOR *description) \
	{ \
		*description = (PPCFILTER_DESCRIPTOR)&filter; \
		return STATUS_SUCCESS; \
	} \
	STDMETHODIMP_(NTSTATUS) DataRangeIntersection(ULONG, PKSDATARANGE, PKSDATARANGE, ULONG, PVOID, PULONG) \
	{ \
		return STATUS_NOT_IMPLEMENTED; \
	}

#define QUERY_INTERFACE(iface) \
	STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID iid, void **out) \
	{ \
		*out = NULL; \
		if (!is_unknown(iid) && !IsEqualGUID(iid, IID_IMiniport) && !IsEqualGUID(iid, IID_##iface)) \
			return STATUS_INVALID_PARAMETER; \
		*out = static_cast<iface *>(this); \
		AddRef(); \
		return STATUS_SUCCESS; \
	}

class CyclicMiniport : public IMiniportWaveCyclic
{
public:
	IUNKNOWN_METHODS()
	QUERY_INTERFACE(IMiniportWaveCyclic)
	MINIPORT_METHODS(wave_filter)
	IPortWaveCyclic *port;

	CyclicMiniport() : ref(1), port(NULL) {}
	virtual ~CyclicMiniport() { if (port) port->Release(); }

	STDMETHODIMP_(NTSTATUS) Init(PUNKNOWN, PRESOURCELIST, PPORTWAVECYCLIC new_port)
	{
		port = new_port;
		port->AddRef();
		return STATUS_SUCCESS;
	}

	STDMETHODIMP_(NTSTATUS) NewStream(PMINIPORTWAVECYCLICSTREAM *ret, PUNKNOWN, POOL_TYPE, ULONG pin, BOOLEAN capture,
					  PKSDATAFORMAT format, PDMACHANNEL *dma, PSERVICEGROUP *group)
	{
		CyclicStream *stream;
		NTSTATUS status;

		if ((status = check_format(format))) return status;
		if (pin != (capture ? 2 : 0)) return STATUS_INVALID_PARAMETER;
		if (!(stream = new(NonPagedPool) CyclicStream())) return STATUS_NO_MEMORY;
		if (!connect(stream->cable, &stream->end, capture)) status = STATUS_DEVICE_BUSY;
		if (!status) status = PcNewServiceGroup(&stream->end.group, NULL);
		if (!status) status = stream->AllocateBuffer(RATE * FRAME_SIZE / 10, NULL);
		if (status) {
			stream->Release();
			return status;
		}
		stream->end.port = port;
		port->AddRef();

		*ret = stream;
		*dma = stream;
		stream->AddRef();
		*group = stream->end.group;
		(*group)->AddRef();
		return STATUS_SUCCESS;
	}
};

class RealtimeMiniport : public IMiniportWaveRT
{
public:
	IUNKNOWN_METHODS()
	QUERY_INTERFACE(IMiniportWaveRT)
	MINIPORT_METHODS(wave_filter)

	RealtimeMiniport() : ref(1) {}
	virtual ~RealtimeMiniport() {}

	STDMETHODIMP_(NTSTATUS) Init(PUNKNOWN, PRESOURCELIST, PPORTWAVERT) { return STATUS_SUCCESS; }

	STDMETHODIMP_(NTSTATUS) NewStream(PMINIPORTWAVERTSTREAM *ret, PPORTWAVERTSTREAM port, ULONG pin, BOOLEAN capture,
					  PKSDATAFORMAT format)
	{
		RealtimeStream *stream;
		NTSTATUS status;

		if ((status = check_format(format))) return status;
		if (pin != (capture ? 2 : 0)) return STATUS_INVALID_PARAMETER;
		if (!(stream = new(NonPagedPool) RealtimeStream())) return STATUS_NO_MEMORY;
		stream->port = port;
		port->AddRef();
		if (!connect(stream->cable, &stream->end, capture)) {
			stream->Release();
			return STATUS_DEVICE_BUSY;
		}
		*ret = stream;
		return STATUS_SUCCESS;
	}

	STDMETHODIMP_(NTSTATUS) GetDeviceDescription(PDEVICE_DESCRIPTION description)
	{
		RtlZeroMemory(description, sizeof(*description));
		description->Version = DEVICE_DESCRIPTION_VERSION;
		description->Master = TRUE;
		description->ScatterGather = TRUE;
		description->Dma32BitAddresses = TRUE;
		description->InterfaceType = PCIBus;
		description->MaximumLength = 0xffffffff;
		return STATUS_SUCCESS;
	}
};

/***********************************************************************
 * the filters with the plugs, and with a volume control that does nothing
 */

static LONG volumes[2];
static NTSTATUS NTAPI volume_handler(PPCPROPERTY_REQUEST request);

static const PCPROPERTY_ITEM volume_properties[] =
{
	{ &KSPROPSETID_Audio, KSPROPERTY_AUDIO_VOLUMELEVEL,
	  KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT, volume_handler },
};
static const PCAUTOMATION_TABLE volume_automation =
{
	sizeof(PCPROPERTY_ITEM), ARRAYSIZE(volume_properties), volume_properties, 0, 0, NULL, 0, 0, NULL, 0
};
static const PCNODE_DESCRIPTOR topology_nodes[] =
{
	{ 0, &volume_automation, &KSNODETYPE_VOLUME, &KSAUDFNAME_MASTER_VOLUME },
};
static const PCCONNECTION_DESCRIPTOR topology_connections[] =
{
	{ PCFILTER_NODE, 0, 0, 1 },
	{ 0, 0, PCFILTER_NODE, 1 },
	{ PCFILTER_NODE, 2, PCFILTER_NODE, 3 },
};

static const PCPIN_DESCRIPTOR cyclic_topology_pins[] =
{
	BRIDGE_PIN(KSPIN_DATAFLOW_IN, &KSCATEGORY_AUDIO, NULL),
	BRIDGE_PIN(KSPIN_DATAFLOW_OUT, &KSNODETYPE_SPEAKER, NULL),
	BRIDGE_PIN(KSPIN_DATAFLOW_IN, &KSNODETYPE_MICROPHONE, NULL),
	BRIDGE_PIN(KSPIN_DATAFLOW_OUT, &KSCATEGORY_AUDIO, NULL),
};
static const PCFILTER_DESCRIPTOR cyclic_topology_filter =
{
	0, NULL, sizeof(PCPIN_DESCRIPTOR), ARRAYSIZE(cyclic_topology_pins), cyclic_topology_pins,
	sizeof(PCNODE_DESCRIPTOR), ARRAYSIZE(topology_nodes), topology_nodes,
	ARRAYSIZE(topology_connections), topology_connections, 0, NULL
};

/* the .inf file has the name of the last one */
static const PCPIN_DESCRIPTOR realtime_topology_pins[] =
{
	BRIDGE_PIN(KSPIN_DATAFLOW_IN, &KSCATEGORY_AUDIO, NULL),
	BRIDGE_PIN(KSPIN_DATAFLOW_OUT, &KSNODETYPE_HEADPHONES, NULL),
	BRIDGE_PIN(KSPIN_DATAFLOW_IN, &KSNODETYPE_LINE_CONNECTOR, &name_line),
	BRIDGE_PIN(KSPIN_DATAFLOW_OUT, &KSCATEGORY_AUDIO, NULL),
};
static const PCFILTER_DESCRIPTOR realtime_topology_filter =
{
	0, NULL, sizeof(PCPIN_DESCRIPTOR), ARRAYSIZE(realtime_topology_pins), realtime_topology_pins,
	sizeof(PCNODE_DESCRIPTOR), ARRAYSIZE(topology_nodes), topology_nodes,
	ARRAYSIZE(topology_connections), topology_connections, 0, NULL
};

class TopologyMiniport : public IMiniportTopology
{
public:
	IUNKNOWN_METHODS()
	QUERY_INTERFACE(IMiniportTopology)
	int index;

	TopologyMiniport(int n) : ref(1), index(n) {}
	virtual ~TopologyMiniport() {}

	STDMETHODIMP_(NTSTATUS) GetDescription(PPCFILTER_DESCRIPTOR *description)
	{
		*description = (PPCFILTER_DESCRIPTOR)(index ? &realtime_topology_filter : &cyclic_topology_filter);
		return STATUS_SUCCESS;
	}
	STDMETHODIMP_(NTSTATUS) DataRangeIntersection(ULONG, PKSDATARANGE, PKSDATARANGE, ULONG, PVOID, PULONG)
	{
		return STATUS_NOT_IMPLEMENTED;
	}
	STDMETHODIMP_(NTSTATUS) Init(PUNKNOWN, PRESOURCELIST, PPORTTOPOLOGY) { return STATUS_SUCCESS; }
};

static NTSTATUS NTAPI volume_handler(PPCPROPERTY_REQUEST request)
{
	TopologyMiniport *miniport = static_cast<TopologyMiniport *>((IMiniportTopology *)request->MajorTarget);
	LONG *volume = &volumes[miniport->index], *value = (LONG *)request->Value, channel;

	if (request->Node != 0) return STATUS_INVALID_PARAMETER;
	if (request->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
		struct {
			KSPROPERTY_DESCRIPTION	 desc;
			KSPROPERTY_MEMBERSHEADER members;
			KSPROPERTY_STEPPING_LONG stepping;
		} *support = (decltype(support))request->Value;
		ULONG access = KSPROPERTY_TYPE_BASICSUPPORT | KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET;

		if (!request->ValueSize) {
			request->ValueSize = sizeof(*support);
			return STATUS_BUFFER_OVERFLOW;
		}
		if (request->ValueSize < sizeof(ULONG)) return STATUS_BUFFER_TOO_SMALL;
		if (request->ValueSize < sizeof(*support)) {
			*(ULONG *)value = access;
			request->ValueSize = sizeof(ULONG);
			return STATUS_SUCCESS;
		}
		RtlZeroMemory(support, sizeof(*support));
		support->desc.AccessFlags = access;
		support->desc.DescriptionSize = sizeof(*support);
		support->desc.PropTypeSet.Set = KSPROPTYPESETID_General;
		support->desc.PropTypeSet.Id = VT_I4;
		support->desc.MembersListCount = 1;
		support->members.MembersFlags = KSPROPERTY_MEMBER_STEPPEDRANGES;
		support->members.MembersSize = sizeof(support->stepping);
		support->members.MembersCount = 1;
		support->stepping.SteppingDelta = VOLUME_STEP;
		support->stepping.Bounds.SignedMinimum = VOLUME_MIN;
		support->stepping.Bounds.SignedMaximum = VOLUME_MAX;
		request->ValueSize = sizeof(*support);
		return STATUS_SUCCESS;
	}
	/* the instance data starts behind the node */
	if (request->InstanceSize < sizeof(LONG)) return STATUS_INVALID_PARAMETER;
	channel = *(LONG *)request->Instance;
	if (channel != 0 && channel != 1 && channel != -1) return STATUS_INVALID_PARAMETER;
	if (!request->ValueSize) {
		request->ValueSize = sizeof(*value);
		return STATUS_BUFFER_OVERFLOW;
	}
	if (request->ValueSize < sizeof(*value)) return STATUS_BUFFER_TOO_SMALL;
	if (request->Verb & KSPROPERTY_TYPE_GET) {
		*value = *volume;
		request->ValueSize = sizeof(*value);
		return STATUS_SUCCESS;
	}
	if (request->Verb & KSPROPERTY_TYPE_SET) {
		*volume = max(min(*value, VOLUME_MAX), VOLUME_MIN);
		return STATUS_SUCCESS;
	}
	return STATUS_INVALID_DEVICE_REQUEST;
}

/***********************************************************************
 * the device
 */

static NTSTATUS add_subdevice(DEVICE_OBJECT *device, IRP *irp, REFCLSID port_id, IUnknown *miniport,
			      PRESOURCELIST resources, const WCHAR *name, IUnknown **ret)
{
	NTSTATUS status;
	PPORT port;

	*ret = NULL;
	if (!miniport) return STATUS_NO_MEMORY;
	if (!(status = PcNewPort(&port, port_id))) {
		if (!(status = port->Init(device, irp, miniport, NULL, resources)) &&
		    !(status = PcRegisterSubdevice(device, (WCHAR *)name, port)))
			status = port->QueryInterface(kernel_IID_IUnknown, (void **)ret);
		port->Release();
	}
	miniport->Release();
	return status;
}

static NTSTATUS NTAPI start_device(DEVICE_OBJECT *device, IRP *irp, PRESOURCELIST resources)
{
	IUnknown *wave[2] = { NULL, NULL }, *topology[2] = { NULL, NULL };
	NTSTATUS status;
	int i;

	status = add_subdevice(device, irp, CLSID_PortTopology, new(NonPagedPool) TopologyMiniport(0), resources,
			       L"CyclicTopology", &topology[0]);
	if (!status) status = add_subdevice(device, irp, CLSID_PortWaveCyclic, new(NonPagedPool) CyclicMiniport(), resources,
					    L"CyclicWave", &wave[0]);
	if (!status) status = add_subdevice(device, irp, CLSID_PortTopology, new(NonPagedPool) TopologyMiniport(1), resources,
					    L"RealtimeTopology", &topology[1]);
	if (!status) status = add_subdevice(device, irp, CLSID_PortWaveRT, new(NonPagedPool) RealtimeMiniport(), resources,
					    L"RealtimeWave", &wave[1]);
	for (i = 0; !status && i < 2; i++) {
		status = PcRegisterPhysicalConnection(device, wave[i], 1, topology[i], 0);
		if (!status) status = PcRegisterPhysicalConnection(device, topology[i], 3, wave[i], 3);
	}
	for (i = 0; i < 2; i++) {
		if (wave[i]) wave[i]->Release();
		if (topology[i]) topology[i]->Release();
	}
	return status;
}

static NTSTATUS NTAPI add_device(DRIVER_OBJECT *driver, DEVICE_OBJECT *pdo)
{
	return PcAddAdapterDevice(driver, pdo, start_device, 4, 0);
}

extern "C" NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	int i;

	for (i = 0; i < 2; i++) {
		KeInitializeSpinLock(&cables[i].lock);
		KeInitializeTimer(&cables[i].timer);
		KeInitializeDpc(&cables[i].dpc, timer_dpc, &cables[i]);
	}
	return PcInitializeAdapterDriver(driver, path, add_device);
}
