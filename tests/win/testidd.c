// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver for a graphics adapter without hardware, whose monitors only exist
 * for programs: a DLL for UMDF 2 which uses the class extension IddCx.  idd.c
 * installs it, and asks what the driver gets to see.
 */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

struct class_bind_info;
static struct class_bind_info class_info;
#define CLASS_BIND_INFO &class_info
#include "umdfentry.h"
#include "testidd.h"

/***** what is in Microsoft's IddCx.h, from the documentation *****/

typedef void *IDDCX_ADAPTER, *IDDCX_MONITOR, *IDDCX_SWAPCHAIN;

typedef struct {
	UINT Size, MajorVer, MinorVer, Build;
	UINT64 SKU;
} IDDCX_ENDPOINT_VERSION;

typedef struct {
	UINT Size;
	UINT TransmissionType;
	const WCHAR *pEndPointFriendlyName, *pEndPointModelName, *pEndPointManufacturerName;
	IDDCX_ENDPOINT_VERSION *pHardwareVersion, *pFirmwareVersion;
	UINT GammaSupport;
} IDDCX_ENDPOINT_DIAGNOSTIC_INFO;

typedef struct {
	UINT Size;
	UINT Flags;
	UINT64 MaxDisplayPipelineRate;
	UINT MaxMonitorsSupported;
	IDDCX_ENDPOINT_DIAGNOSTIC_INFO EndPointDiagnostics;
	UINT StaticDesktopReencodeFrameCount;
} IDDCX_ADAPTER_CAPS;

typedef struct {
	WDFDEVICE WdfDevice;
	IDDCX_ADAPTER_CAPS *pCaps;
	WDF_OBJECT_ATTRIBUTES *ObjectAttributes;
} IDARG_IN_ADAPTER_INIT;

typedef struct {
	UINT Size;
	UINT Type;
	UINT DataSize;
	void *pData;
} IDDCX_MONITOR_DESCRIPTION;

typedef struct {
	UINT Size;
	DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY MonitorType;
	UINT ConnectorIndex;
	IDDCX_MONITOR_DESCRIPTION MonitorDescription;
	GUID MonitorContainerId;
} IDDCX_MONITOR_INFO;

typedef struct {
	WDF_OBJECT_ATTRIBUTES *ObjectAttributes;
	IDDCX_MONITOR_INFO *pMonitorInfo;
} IDARG_IN_MONITORCREATE;

typedef struct {
	LUID OsAdapterLuid;
	UINT OsTargetId;
} IDARG_OUT_MONITORARRIVAL;

typedef struct {
	UINT Size;
	UINT Origin;
	DISPLAYCONFIG_VIDEO_SIGNAL_INFO MonitorVideoSignalInfo;
} IDDCX_MONITOR_MODE;

typedef struct {
	UINT Size;
	DISPLAYCONFIG_TARGET_MODE TargetVideoSignalInfo;
	UINT64 RequiredBandwidth;
} IDDCX_TARGET_MODE;

typedef struct {
	IDDCX_MONITOR_DESCRIPTION MonitorDescription;
	UINT MonitorModeBufferInputCount;
	IDDCX_MONITOR_MODE *pMonitorModes;
} IDARG_IN_PARSEMONITORDESCRIPTION;

typedef struct {
	UINT ModeBufferInputCount;
	IDDCX_MONITOR_MODE *pModes;
} IDARG_IN_GETDEFAULTDESCRIPTIONMODES;

typedef struct {
	UINT ModeBufferOutputCount;
	UINT PreferredMonitorModeIdx;
} IDARG_OUT_MODES;

typedef struct {
	IDDCX_MONITOR_DESCRIPTION MonitorDescription;
	UINT TargetModeBufferInputCount;
	IDDCX_TARGET_MODE *pTargetModes;
} IDARG_IN_QUERYTARGETMODES;

typedef struct {
	UINT Reason;
	UINT TargetModeCount;
	IDDCX_TARGET_MODE *pTargetModes;
} IDARG_IN_UPDATEMODES;

typedef struct {
	UINT Size;
	IDDCX_MONITOR MonitorObject;
	UINT Flags;	/* 1: changed, 2: active */
	DISPLAYCONFIG_VIDEO_SIGNAL_INFO TargetVideoSignalInfo;
} IDDCX_PATH;

typedef struct {
	UINT PathCount;
	IDDCX_PATH *pPaths;
} IDARG_IN_COMMITMODES;

typedef struct {
	IDDCX_SWAPCHAIN hSwapChain;
	HANDLE hNextSurfaceAvailable;
	LUID RenderAdapterLuid;
} IDARG_IN_SETSWAPCHAIN;

typedef struct {
	UINT Size;
	UINT PresentationFrameNumber;
	UINT DirtyRectCount;
	UINT MoveRegionCount;
	BOOL HwProtectedSurface;
	UINT64 PresentDisplayQPCTime;
	IDXGIResource *pSurface;
} IDDCX_METADATA;

typedef struct {
	UINT Size;
	UINT ValidFlags;
	UINT PresentationFrameNumber;
	UINT DirtyRectCount;
	BOOL HwProtectedSurface;
	UINT64 PresentDisplayQPCTime;
	IDXGIResource *pSurface;
	UINT SurfaceColorSpace;
	UINT SdrWhiteLevel;
	struct {
		UINT Size, Pitch, Height, Width;
		DXGI_FORMAT Format;
		void *pBuffer;
	} SystemBufferInfo;
	struct {
		UINT Type;
		USHORT NewMetaData[12];
	} Hdr10FrameMetaData;
} IDDCX_METADATA2;

typedef struct {
	UINT Size;
	BOOL AcquireSystemMemoryBuffer;
} IDARG_IN_RELEASEANDACQUIREBUFFER2;

typedef struct {
	UINT DirtyRectInCount;
	RECT *pDirtyRects;
} IDARG_IN_GETDIRTYRECTS;

typedef struct {
	ULONG Size;
	void (NTAPI *DeviceIoControl)(WDFDEVICE device, WDFREQUEST request, size_t out_size, size_t in_size, ULONG code);
	NTSTATUS (NTAPI *ParseMonitorDescription)(const IDARG_IN_PARSEMONITORDESCRIPTION *in, IDARG_OUT_MODES *out);
	NTSTATUS (NTAPI *AdapterInitFinished)(IDDCX_ADAPTER adapter, const NTSTATUS *result);
	NTSTATUS (NTAPI *AdapterCommitModes)(IDDCX_ADAPTER adapter, const IDARG_IN_COMMITMODES *in);
	NTSTATUS (NTAPI *MonitorGetDefaultDescriptionModes)(IDDCX_MONITOR monitor,
							    const IDARG_IN_GETDEFAULTDESCRIPTIONMODES *in,
							    IDARG_OUT_MODES *out);
	NTSTATUS (NTAPI *MonitorQueryTargetModes)(IDDCX_MONITOR monitor, const IDARG_IN_QUERYTARGETMODES *in, UINT *count);
	NTSTATUS (NTAPI *MonitorAssignSwapChain)(IDDCX_MONITOR monitor, const IDARG_IN_SETSWAPCHAIN *in);
	NTSTATUS (NTAPI *MonitorUnassignSwapChain)(IDDCX_MONITOR monitor);
	void *others[18];
} IDD_CX_CLIENT_CONFIG;

typedef struct idd_globals IDD_GLOBALS;

/* the functions of version 1.10, those that are used here */
static struct {
	NTSTATUS (NTAPI *DeviceInitConfig)(IDD_GLOBALS *globals, PWDFDEVICE_INIT init, const IDD_CX_CLIENT_CONFIG *config);
	NTSTATUS (NTAPI *DeviceInitialize)(IDD_GLOBALS *globals, WDFDEVICE device);
	NTSTATUS (NTAPI *AdapterInitAsync)(IDD_GLOBALS *globals, const IDARG_IN_ADAPTER_INIT *in, IDDCX_ADAPTER *out);
	NTSTATUS (NTAPI *MonitorCreate)(IDD_GLOBALS *globals, IDDCX_ADAPTER adapter, const IDARG_IN_MONITORCREATE *in,
					IDDCX_MONITOR *out);
	NTSTATUS (NTAPI *MonitorArrival)(IDD_GLOBALS *globals, IDDCX_MONITOR monitor, IDARG_OUT_MONITORARRIVAL *out);
	NTSTATUS (NTAPI *MonitorDeparture)(IDD_GLOBALS *globals, IDDCX_MONITOR monitor);
	void *function6;
	NTSTATUS (NTAPI *MonitorUpdateModes)(IDD_GLOBALS *globals, IDDCX_MONITOR monitor, const IDARG_IN_UPDATEMODES *in);
	void *functions8[2];
	HRESULT (NTAPI *SwapChainSetDevice)(IDD_GLOBALS *globals, IDDCX_SWAPCHAIN swapchain, IDXGIDevice *const *in);
	HRESULT (NTAPI *SwapChainReleaseAndAcquireBuffer)(IDD_GLOBALS *globals, IDDCX_SWAPCHAIN swapchain,
							  IDDCX_METADATA *out);
	HRESULT (NTAPI *SwapChainGetDirtyRects)(IDD_GLOBALS *globals, IDDCX_SWAPCHAIN swapchain,
						const IDARG_IN_GETDIRTYRECTS *in, UINT *count);
	void *function13;
	HRESULT (NTAPI *SwapChainFinishedProcessingFrame)(IDD_GLOBALS *globals, IDDCX_SWAPCHAIN swapchain);
	void *functions15[4];
	NTSTATUS (NTAPI *GetVersion)(IDD_GLOBALS *globals, ULONG *version);
	void *functions20[11];
	HRESULT (NTAPI *SwapChainReleaseAndAcquireBuffer2)(IDD_GLOBALS *globals, IDDCX_SWAPCHAIN swapchain,
							   const IDARG_IN_RELEASEANDACQUIREBUFFER2 *in,
							   IDDCX_METADATA2 *out);
	void *functions32[4];
} idd;
static IDD_GLOBALS *idd_globals;

/* what Microsoft's IddCxStub.lib has for the linker */
static struct class_bind_info {
	ULONG size;
	const WCHAR *name;
	ULONG major, minor, build;
	void *functions;
	ULONG count;
	IDD_GLOBALS **globals;
	void *bind, *unbind, *module;
} class_info = {
	sizeof(class_info), L"IddCx", 1, 10, 0, &idd, sizeof(idd) / sizeof(void *), &idd_globals
};

/***** the monitors *****/

struct monitor {
	IDDCX_MONITOR handle;
	IDDCX_SWAPCHAIN swapchain;
	HANDLE available, stop, thread;
	LUID renderer;
	struct idd_pixels *pixels;
};

struct mode {
	ULONG width, height, frequency;
};

/* what the monitors can show, and what the adapter can */
static const struct mode monitor_modes[] = { { 640, 480, 60 }, { 800, 600, 60 }, { 1024, 768, 60 }, { 1280, 800, 60 } };
static const struct mode default_modes[] = { { 800, 600, 30 }, { 1280, 720, 30 } };
static const struct mode target_modes[] = { { 1280, 1024, 60 }, { 800, 600, 60 }, { 800, 600, 30 }, { 640, 480, 60 },
					     { 1280, 720, 30 },
					     /* after IOCTL_IDD_MODES only */ { 1024, 768, 60 } };
#define FIRST_MODES (ARRAYSIZE(target_modes) - 1)

static struct idd_state state;
static struct monitor monitors[IDD_MONITORS];
static CRITICAL_SECTION cs;	/* for the state and the pixels */
static IDDCX_ADAPTER adapter;
static UCHAR edid[128];

static void create_edid(void)
{
	static const UCHAR start[] = {
		0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0,
		('L' - '@') << 2 | ('S' - '@') >> 3, (('S' - '@') << 5 | ('W' - '@')) & 0xff, 0x34, 0x12, 1, 0, 0, 0,
		1, 35, 1, 3, 0x80, 40, 30, 120, 2,		/* 2025, version 1.3, digital, 40x30 cm */
		0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54,	/* the colours of sRGB */
		0x21, 0x08, 0,					/* 640x480, 800x600, 1024x768 */
		1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
		/* 800x600: 40 MHz, 1056x628 with blanking */
		0xa0, 0x0f, 0x20, 0x00, 0x31, 0x58, 0x1c, 0x20, 0x28, 0x80, 0x14, 0, 0x90, 0x2c, 0x11, 0, 0, 0x1e,
		0, 0, 0, 0xfc, 0, 'L', 'S', 'W', ' ', 's', 'c', 'r', 'e', 'e', 'n', '\n', ' ', ' '
	};
	UCHAR sum = 0;
	int i;

	memcpy(edid, start, sizeof(start));
	for (i = 0; i < 127; i++)
		sum += edid[i];
	edid[127] = -sum;
}

static void set_signal(DISPLAYCONFIG_VIDEO_SIGNAL_INFO *signal, const struct mode *mode, int is_target)
{
	signal->activeSize.cx = signal->totalSize.cx = mode->width;
	signal->activeSize.cy = signal->totalSize.cy = mode->height;
	signal->vSyncFreq.Numerator = mode->frequency;
	signal->vSyncFreq.Denominator = 1;
	signal->hSyncFreq.Numerator = mode->frequency * mode->height;
	signal->hSyncFreq.Denominator = 1;
	signal->pixelRate = (UINT64)mode->frequency * mode->width * mode->height;
	signal->videoStandard = 255 | (is_target ? 1 << 16 : 0);	/* one frame for each vertical sync */
	signal->scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
}

static void set_monitor_modes(IDDCX_MONITOR_MODE *out, const struct mode *modes, int count, int origin)
{
	int i;

	for (i = 0; i < count; i++) {
		memset(&out[i], 0, sizeof(out[i]));
		out[i].Size = sizeof(out[i]);
		out[i].Origin = origin;
		set_signal(&out[i].MonitorVideoSignalInfo, &modes[i], 0);
	}
}

static void set_target_modes(IDDCX_TARGET_MODE *out, int count)
{
	int i;

	for (i = 0; i < count; i++) {
		memset(&out[i], 0, sizeof(out[i]));
		out[i].Size = sizeof(out[i]);
		set_signal(&out[i].TargetVideoSignalInfo.targetVideoSignalInfo, &target_modes[i], 1);
	}
}

static int find_monitor(IDDCX_MONITOR handle)
{
	NTSTATUS status = STATUS_SUCCESS;
	int i;

	for (i = 0; i < IDD_MONITORS; i++)
		if (handle && monitors[i].handle == handle)
			return i;
	CHECK(!"an unknown monitor");
	return 0;
}

static NTSTATUS NTAPI parse_description(const IDARG_IN_PARSEMONITORDESCRIPTION *in, IDARG_OUT_MODES *out)
{
	NTSTATUS status = STATUS_SUCCESS;

	CHECK(in->MonitorDescription.Type == 1 && in->MonitorDescription.DataSize == sizeof(edid) &&
	      !memcmp(in->MonitorDescription.pData, edid, sizeof(edid)));
	out->ModeBufferOutputCount = ARRAYSIZE(monitor_modes);
	out->PreferredMonitorModeIdx = 1;
	if (!in->MonitorModeBufferInputCount)
		return STATUS_SUCCESS;
	if (in->MonitorModeBufferInputCount < ARRAYSIZE(monitor_modes))
		return STATUS_BUFFER_TOO_SMALL;
	set_monitor_modes(in->pMonitorModes, monitor_modes, ARRAYSIZE(monitor_modes), 1);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI get_default_modes(IDDCX_MONITOR monitor, const IDARG_IN_GETDEFAULTDESCRIPTIONMODES *in,
					IDARG_OUT_MODES *out)
{
	NTSTATUS status = STATUS_SUCCESS;

	CHECK(find_monitor(monitor) == 1);
	out->ModeBufferOutputCount = ARRAYSIZE(default_modes);
	out->PreferredMonitorModeIdx = 1;
	if (!in->ModeBufferInputCount)
		return STATUS_SUCCESS;
	if (in->ModeBufferInputCount < ARRAYSIZE(default_modes))
		return STATUS_BUFFER_TOO_SMALL;
	set_monitor_modes(in->pModes, default_modes, ARRAYSIZE(default_modes), 2);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI query_target_modes(IDDCX_MONITOR monitor, const IDARG_IN_QUERYTARGETMODES *in, UINT *count)
{
	find_monitor(monitor);
	*count = FIRST_MODES;
	if (in->TargetModeBufferInputCount >= FIRST_MODES)
		set_target_modes(in->pTargetModes, FIRST_MODES);
	return STATUS_SUCCESS;
}

static NTSTATUS connect_monitor(ULONG connector)
{
	IDDCX_MONITOR_INFO info = { sizeof(info), DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI, connector };
	WDF_OBJECT_ATTRIBUTES attributes;
	IDARG_IN_MONITORCREATE in = { &attributes, &info };
	IDARG_OUT_MONITORARRIVAL arrival;
	NTSTATUS status;

	if (connector >= IDD_MONITORS || monitors[connector].handle)
		return STATUS_INVALID_PARAMETER;
	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
	info.MonitorDescription.Size = sizeof(info.MonitorDescription);
	info.MonitorDescription.Type = 1;
	info.MonitorContainerId = (GUID)IDD_INTERFACE;
	info.MonitorContainerId.Data4[7] = 0x30 + connector;
	if (!connector) {
		info.MonitorDescription.DataSize = sizeof(edid);
		info.MonitorDescription.pData = edid;
	}
	status = idd.MonitorCreate(idd_globals, adapter, &in, &monitors[connector].handle);
	CHECK(!status);
	if (status)
		return status;
	status = idd.MonitorArrival(idd_globals, monitors[connector].handle, &arrival);
	CHECK(!status);
	if (status)
		return status;
	EnterCriticalSection(&cs);
	state.monitors[connector].luid = arrival.OsAdapterLuid;
	state.monitors[connector].target_id = arrival.OsTargetId;
	state.monitors[connector].connected = 1;
	LeaveCriticalSection(&cs);
	return STATUS_SUCCESS;
}

static NTSTATUS disconnect_monitor(ULONG connector)
{
	NTSTATUS status;

	if (connector >= IDD_MONITORS || !monitors[connector].handle)
		return STATUS_INVALID_PARAMETER;
	status = idd.MonitorDeparture(idd_globals, monitors[connector].handle);
	CHECK(!status);
	/* it has taken the swap chain back before that */
	CHECK(!monitors[connector].thread);
	EnterCriticalSection(&cs);
	monitors[connector].handle = NULL;
	state.monitors[connector].connected = 0;
	LeaveCriticalSection(&cs);
	return status;
}

static NTSTATUS update_modes(ULONG connector)
{
	IDDCX_TARGET_MODE modes[ARRAYSIZE(target_modes)];
	IDARG_IN_UPDATEMODES in = { 0, ARRAYSIZE(modes), modes };

	if (connector >= IDD_MONITORS || !monitors[connector].handle)
		return STATUS_INVALID_PARAMETER;
	set_target_modes(modes, ARRAYSIZE(modes));
	return idd.MonitorUpdateModes(idd_globals, monitors[connector].handle, &in);
}

static NTSTATUS NTAPI commit_modes(IDDCX_ADAPTER handle, const IDARG_IN_COMMITMODES *in)
{
	NTSTATUS status = STATUS_SUCCESS;
	UINT i;

	CHECK(handle == adapter);
	EnterCriticalSection(&cs);
	for (i = 0; i < in->PathCount; i++) {
		const DISPLAYCONFIG_VIDEO_SIGNAL_INFO *signal = &in->pPaths[i].TargetVideoSignalInfo;
		struct idd_monitor *monitor = &state.monitors[find_monitor(in->pPaths[i].MonitorObject)];

		CHECK(in->pPaths[i].Size == sizeof(IDDCX_PATH));
		if (!(in->pPaths[i].Flags & 1))
			continue;
		monitor->commits++;
		monitor->active = !!(in->pPaths[i].Flags & 2);
		if (!monitor->active)
			continue;
		monitor->width = signal->activeSize.cx;
		monitor->height = signal->activeSize.cy;
		monitor->frequency = signal->vSyncFreq.Numerator;
		monitor->denominator = signal->vSyncFreq.Denominator;
	}
	LeaveCriticalSection(&cs);
	return STATUS_SUCCESS;
}

/***** frames *****/

static ID3D11Device *create_device(const LUID *luid)
{
	ID3D11Device *device = NULL;
	NTSTATUS status = STATUS_SUCCESS;
	IDXGIAdapter1 *gpu;
	IDXGIFactory1 *factory;
	HRESULT hr;
	int i, found = 0;

	status = hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory);
	CHECK(!hr);
	for (i = 0; !found && !hr && !IDXGIFactory1_EnumAdapters1(factory, i, &gpu); i++) {
		DXGI_ADAPTER_DESC1 desc;

		IDXGIAdapter1_GetDesc1(gpu, &desc);
		if (!memcmp(&desc.AdapterLuid, luid, sizeof(*luid))) {
			found = 1;
			status = D3D11CreateDevice((IDXGIAdapter *)gpu, D3D_DRIVER_TYPE_UNKNOWN, NULL,
						   D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &device,
						   NULL, NULL);
			CHECK(!status);
		}
		IDXGIAdapter1_Release(gpu);
	}
	CHECK(found);
	if (!hr)
		IDXGIFactory1_Release(factory);
	return device;
}

/* the caller has the lock */
static void store(ULONG connector, ULONG number, ULONG width, ULONG height, const char *data, ULONG pitch)
{
	struct idd_pixels *pixels = monitors[connector].pixels;
	ULONG y;

	if (width * height > ARRAYSIZE(pixels->data))
		return;
	pixels->frame = number;
	pixels->width = width;
	pixels->height = height;
	for (y = 0; y < height; y++)
		memcpy(pixels->data + y * width, data + y * pitch, width * 4);
}

static void copy_surface(ULONG connector, ULONG number, ID3D11Device *device, IDXGIResource *resource)
{
	ID3D11Texture2D *texture, *copy = NULL;
	D3D11_MAPPED_SUBRESOURCE map;
	ID3D11DeviceContext *context;
	D3D11_TEXTURE2D_DESC desc;
	NTSTATUS status;

	status = IDXGIResource_QueryInterface(resource, &IID_ID3D11Texture2D, (void **)&texture);
	CHECK(!status);
	if (status)
		return;
	ID3D11Texture2D_GetDesc(texture, &desc);
	CHECK(desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = desc.MiscFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	status = ID3D11Device_CreateTexture2D(device, &desc, NULL, &copy);
	CHECK(!status);
	ID3D11Device_GetImmediateContext(device, &context);
	if (!status) {
		ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)copy, (ID3D11Resource *)texture);
		status = ID3D11DeviceContext_Map(context, (ID3D11Resource *)copy, 0, D3D11_MAP_READ, 0, &map);
		CHECK(!status);
		if (!status) {
			EnterCriticalSection(&cs);
			store(connector, number, desc.Width, desc.Height, map.pData, map.RowPitch);
			LeaveCriticalSection(&cs);
			ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)copy, 0);
		}
		ID3D11Texture2D_Release(copy);
	}
	ID3D11DeviceContext_Release(context);
	ID3D11Texture2D_Release(texture);
}

static void count_frame(ULONG connector, IDDCX_SWAPCHAIN swapchain, UINT count)
{
	struct idd_monitor *monitor = &state.monitors[connector];
	IDARG_IN_GETDIRTYRECTS in;
	RECT rects[64], all = { 0 };
	UINT i, copied = 0;
	NTSTATUS status;

	in.DirtyRectInCount = ARRAYSIZE(rects);
	in.pDirtyRects = rects;
	status = idd.SwapChainGetDirtyRects(idd_globals, swapchain, &in, &copied);
	CHECK(!status && copied == count);
	for (i = 0; i < copied; i++)
		UnionRect(&all, &all, &rects[i]);
	EnterCriticalSection(&cs);
	if (IsRectEmpty(&all)) {
		monitor->repeated++;
	} else {
		monitor->frames++;
		monitor->dirty = all;
		monitor->dirty_count = copied;
	}
	LeaveCriticalSection(&cs);
}

static HRESULT get_frame(ULONG connector, IDDCX_SWAPCHAIN swapchain, ID3D11Device *device)
{
	IDARG_IN_RELEASEANDACQUIREBUFFER2 in = { sizeof(in), TRUE };
	IDDCX_METADATA2 data2 = { sizeof(data2) };
	IDDCX_METADATA data;
	HRESULT hr;

	if (connector) {
		/* in memory, which is possible since version 1.10 */
		hr = idd.SwapChainReleaseAndAcquireBuffer2(idd_globals, swapchain, &in, &data2);
		if (hr)
			return hr;
		EnterCriticalSection(&cs);
		if (data2.ValidFlags & 1)
			store(connector, data2.PresentationFrameNumber, data2.SystemBufferInfo.Width,
			      data2.SystemBufferInfo.Height, data2.SystemBufferInfo.pBuffer, data2.SystemBufferInfo.Pitch);
		LeaveCriticalSection(&cs);
		count_frame(connector, swapchain, data2.DirtyRectCount);
	} else {
		hr = idd.SwapChainReleaseAndAcquireBuffer(idd_globals, swapchain, &data);
		if (hr)
			return hr;
		copy_surface(connector, data.PresentationFrameNumber, device, data.pSurface);
		IDXGIResource_Release(data.pSurface);
		count_frame(connector, swapchain, data.DirtyRectCount);
	}
	return idd.SwapChainFinishedProcessingFrame(idd_globals, swapchain);
}

static DWORD CALLBACK frame_thread(void *arg)
{
	ULONG connector = (ULONG_PTR)arg;
	struct monitor *monitor = &monitors[connector];
	HANDLE handles[2] = { monitor->stop, monitor->available };
	IDDCX_SWAPCHAIN swapchain = monitor->swapchain;
	ID3D11Device *device = create_device(&monitor->renderer);
	NTSTATUS status = STATUS_SUCCESS;
	IDXGIDevice *dxgi_device;
	HRESULT hr;

	if (device) {
		status = ID3D11Device_QueryInterface(device, &IID_IDXGIDevice, (void **)&dxgi_device);
		CHECK(!status);
		hr = idd.SwapChainSetDevice(idd_globals, swapchain, &dxgi_device);
		status = hr;
		CHECK(!hr || hr == (HRESULT)0xc0262012);	/* ERROR_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN */
		while (!hr) {
			hr = get_frame(connector, swapchain, device);
			if (hr == E_PENDING && WaitForMultipleObjects(2, handles, FALSE, 1000) != WAIT_OBJECT_0)
				hr = S_OK;
			else if (!hr && !WaitForSingleObject(monitor->stop, 0))
				hr = S_FALSE;
		}
		IDXGIDevice_Release(dxgi_device);
	}
	/* the monitor gets another one if this wasn't wanted */
	WdfObjectDelete((WDFOBJECT)swapchain);
	if (device)
		ID3D11Device_Release(device);
	return 0;
}

static void stop_frames(struct monitor *monitor)
{
	if (!monitor->thread)
		return;
	SetEvent(monitor->stop);
	WaitForSingleObject(monitor->thread, INFINITE);
	CloseHandle(monitor->thread);
	monitor->thread = NULL;
}

static NTSTATUS NTAPI assign_swapchain(IDDCX_MONITOR handle, const IDARG_IN_SETSWAPCHAIN *in)
{
	ULONG connector = find_monitor(handle);
	struct monitor *monitor = &monitors[connector];

	stop_frames(monitor);
	EnterCriticalSection(&cs);
	state.monitors[connector].assigned++;
	LeaveCriticalSection(&cs);
	monitor->swapchain = in->hSwapChain;
	monitor->available = in->hNextSurfaceAvailable;
	monitor->renderer = in->RenderAdapterLuid;
	ResetEvent(monitor->stop);
	monitor->thread = CreateThread(NULL, 0, frame_thread, (void *)(ULONG_PTR)connector, 0, NULL);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI unassign_swapchain(IDDCX_MONITOR handle)
{
	ULONG connector = find_monitor(handle);

	EnterCriticalSection(&cs);
	state.monitors[connector].unassigned++;
	LeaveCriticalSection(&cs);
	stop_frames(&monitors[connector]);
	return STATUS_SUCCESS;
}

/***** the device *****/

static NTSTATUS NTAPI adapter_finished(IDDCX_ADAPTER handle, const NTSTATUS *result)
{
	NTSTATUS status = *result;

	CHECK(handle == adapter && !status);
	if (!status)
		status = connect_monitor(0);
	EnterCriticalSection(&cs);
	state.ready++;
	LeaveCriticalSection(&cs);
	return status;
}

static NTSTATUS NTAPI d0_entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
	IDDCX_ENDPOINT_VERSION version = { sizeof(version), 1 };
	IDDCX_ADAPTER_CAPS caps = { sizeof(caps) };
	WDF_OBJECT_ATTRIBUTES attributes;
	IDARG_IN_ADAPTER_INIT in = { device, &caps, &attributes };
	NTSTATUS status;

	if (adapter)
		return STATUS_SUCCESS;
	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
	caps.MaxMonitorsSupported = IDD_MONITORS;
	caps.EndPointDiagnostics.Size = sizeof(caps.EndPointDiagnostics);
	caps.EndPointDiagnostics.GammaSupport = 1;	/* none */
	caps.EndPointDiagnostics.TransmissionType = 6;	/* something else */
	caps.EndPointDiagnostics.pEndPointFriendlyName = L"LSW test display";
	caps.EndPointDiagnostics.pEndPointManufacturerName = L"LSW";
	caps.EndPointDiagnostics.pEndPointModelName = L"Test";
	caps.EndPointDiagnostics.pFirmwareVersion = &version;
	caps.EndPointDiagnostics.pHardwareVersion = &version;
	status = idd.AdapterInitAsync(idd_globals, &in, &adapter);
	CHECK(!status);
	return status;
}

static NTSTATUS get_result(WDFREQUEST request, ULONG code, ULONG connector, ULONG_PTR *size)
{
	NTSTATUS status;
	void *buffer;

	switch (code) {
	case IOCTL_IDD_STATE:
		*size = sizeof(state);
		break;
	case IOCTL_IDD_PIXELS:
		*size = sizeof(struct idd_pixels);
		if (connector >= IDD_MONITORS)
			return STATUS_INVALID_PARAMETER;
		break;
	}
	status = WdfRequestRetrieveOutputBuffer(request, *size, &buffer, NULL);
	if (status)
		return status;
	EnterCriticalSection(&cs);
	memcpy(buffer, code == IOCTL_IDD_STATE ? (void *)&state : monitors[connector].pixels, *size);
	LeaveCriticalSection(&cs);
	return STATUS_SUCCESS;
}

static void NTAPI device_control(WDFDEVICE device, WDFREQUEST request, size_t out_size, size_t in_size, ULONG code)
{
	ULONG connector = 0, *in;
	ULONG_PTR size = 0;
	NTSTATUS status;

	if (!WdfRequestRetrieveInputBuffer(request, sizeof(*in), (void **)&in, NULL))
		connector = *in;
	switch (code) {
	case IOCTL_IDD_STATE:
	case IOCTL_IDD_PIXELS:
		status = get_result(request, code, connector, &size);
		if (status)
			size = 0;
		break;
	case IOCTL_IDD_CONNECT:
		status = connect_monitor(connector);
		break;
	case IOCTL_IDD_DISCONNECT:
		status = disconnect_monitor(connector);
		break;
	case IOCTL_IDD_MODES:
		status = update_modes(connector);
		break;
	case IOCTL_IDD_ABANDON:
		status = connector < IDD_MONITORS ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
		if (!status)
			SetEvent(monitors[connector].stop);
		break;
	default:
		status = STATUS_INVALID_DEVICE_REQUEST;
	}
	WdfRequestCompleteWithInformation(request, status, size);
}

static NTSTATUS NTAPI add_device(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
	static const GUID interface_guid = IDD_INTERFACE;
	WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
	IDD_CX_CLIENT_CONFIG config = { sizeof(config) };
	NTSTATUS status;
	WDFDEVICE device;

	config.DeviceIoControl = device_control;
	config.ParseMonitorDescription = parse_description;
	config.AdapterInitFinished = adapter_finished;
	config.AdapterCommitModes = commit_modes;
	config.MonitorGetDefaultDescriptionModes = get_default_modes;
	config.MonitorQueryTargetModes = query_target_modes;
	config.MonitorAssignSwapChain = assign_swapchain;
	config.MonitorUnassignSwapChain = unassign_swapchain;
	WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
	callbacks.EvtDeviceD0Entry = d0_entry;
	WdfDeviceInitSetPnpPowerEventCallbacks(init, &callbacks);
	status = idd.DeviceInitConfig(idd_globals, init, &config);
	CHECK(!status);
	if (status)
		return status;
	status = WdfDeviceCreate(&init, WDF_NO_OBJECT_ATTRIBUTES, &device);
	CHECK(!status);
	if (status)
		return status;
	status = WdfDeviceCreateDeviceInterface(device, &interface_guid, NULL);
	CHECK(!status);
	status = idd.DeviceInitialize(idd_globals, device);
	CHECK(!status);
	return status;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, UNICODE_STRING *path)
{
	WDF_DRIVER_CONFIG config;
	int i;

	InitializeCriticalSection(&cs);
	report = &state.report;
	state.size = sizeof(state);
	state.pid = GetCurrentProcessId();
	idd.GetVersion(idd_globals, &state.version);
	for (i = 0; i < IDD_MONITORS; i++) {
		monitors[i].stop = CreateEventW(NULL, TRUE, FALSE, NULL);
		monitors[i].pixels = VirtualAlloc(NULL, sizeof(*monitors[i].pixels), MEM_COMMIT, PAGE_READWRITE);
		if (!monitors[i].stop || !monitors[i].pixels)
			return STATUS_NO_MEMORY;
	}
	create_edid();
	WDF_DRIVER_CONFIG_INIT(&config, add_device);
	return WdfDriverCreate(driver, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
