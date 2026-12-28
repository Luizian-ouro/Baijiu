// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Audio devices whose drivers are Windows drivers: installs the driver of two
 * virtual cables (testaudio.cpp) and checks that programs find both ends of
 * them, and that what they play at one end is what they record at the other
 * one, with WASAPI, with waveOut and with the filters of the driver themselves.
 *
 *	audio64.exe [32]	install the 64-bit or the 32-bit driver, test, remove it
 *	audio32.exe test	test only
 */
#define COBJMACROS
#include "wintest.h"
#include <math.h>
#include <setupapi.h>
#include <newdev.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <mmsystem.h>
#include <ks.h>
#include <ksmedia.h>
#include "testaudio.h"
#include <initguid.h>	/* only for the ones below */

DEFINE_GUID(clsid_enumerator, 0xbcde0395, 0xe52f, 0x467c, 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e);
DEFINE_GUID(iid_enumerator, 0xa95664d2, 0x9614, 0x4f35, 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6);
DEFINE_GUID(iid_endpoint, 0x1be09788, 0x6894, 0x4089, 0x85, 0x86, 0x9a, 0x2a, 0x6c, 0x26, 0x5a, 0xc5);
DEFINE_GUID(iid_client, 0x1cb9ad4c, 0xdbfa, 0x4c32, 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2);
DEFINE_GUID(iid_render, 0xf294acfc, 0x3146, 0x4483, 0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2);
DEFINE_GUID(iid_capture, 0xc8adbd64, 0xe71e, 0x48a0, 0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17);
DEFINE_GUID(iid_clock, 0xcd63314f, 0x3fba, 0x4a1b, 0x81, 0x2c, 0xef, 0x96, 0x35, 0x87, 0x28, 0xe7);
DEFINE_GUID(iid_volume, 0x87ce5498, 0x68d6, 0x44e5, 0x92, 0x15, 0x6d, 0xa4, 0x7e, 0xf8, 0x83, 0xd8);
DEFINE_GUID(media_class, 0x4d36e96c, 0xe325, 0x11ce, 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18);
DEFINE_GUID(audio_category, 0x6994ad04, 0x93ef, 0x11d0, 0xa3, 0xcc, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96);
DEFINE_GUID(audio_properties, 0x45ffaaa0, 0x6e1b, 0x11d0, 0xbc, 0xf2, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
DEFINE_GUID(pcm_subtype, 0x00000001, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
static const PROPERTYKEY friendly_name =
	{ { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 };
static const PROPERTYKEY description =
	{ { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 2 };
static const PROPERTYKEY form_factor =
	{ { 0x1da5d803, 0xd492, 0x4edd, { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } }, 0 };

static IMMDeviceEnumerator *enumerator;
static BOOL slow;	/* this machine can't do anything in time */

/* the ends of the cables: which way, name, form factor */
static const struct {
	EDataFlow flow;
	const WCHAR *name;
	EndpointFormFactor form;
} ends[2][2] = {
	{ { eRender, L"Speakers", Speakers }, { eCapture, L"Microphone", Microphone } },
	{ { eRender, L"Headphones", Headphones }, { eCapture, L"LSW line", LineLevel } },
};

static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=MEDIA\n"
	"ClassGuid={4d36e96c-e325-11ce-bfc1-08002be10318}\n"
	"Provider=%Provider%\n"
	"DriverVer=12/28/2026,1.0.0.0\n"
	"[Manufacturer]\n"
	"%Provider%=Models,NTamd64\n"
	"[Models.NTamd64]\n"
	"%DeviceName%=Install," HARDWARE_ID "\n"
	"[DestinationDirs]\n"
	"DefaultDestDir=12\n"
	"[Install.NT]\n"
	"Include=ks.inf,wdmaudio.inf\n"
	"Needs=KS.Registration,WDMAUDIO.Registration\n"
	"CopyFiles=Files\n"
	"AddReg=Names\n"
	"[Files]\n"
	DRIVER ".sys\n"
	"[Names]\n"
	"HKLM,SYSTEM\\CurrentControlSet\\Control\\MediaCategories\\{5a1b3a21-6c1f-4e0c-9b7a-112233445566},Name,,\"LSW line\"\n"
	"[Install.NT.Interfaces]\n"
	"AddInterface={6994ad04-93ef-11d0-a3cc-00a0c9223196},CyclicTopology,Interface\n"
	"AddInterface={6994ad04-93ef-11d0-a3cc-00a0c9223196},CyclicWave,Interface\n"
	"AddInterface={65e8773e-8f56-11d0-a3b9-00a0c9223196},CyclicWave,Interface\n"
	"AddInterface={65e8773d-8f56-11d0-a3b9-00a0c9223196},CyclicWave,Interface\n"
	"AddInterface={6994ad04-93ef-11d0-a3cc-00a0c9223196},RealtimeTopology,Interface\n"
	"AddInterface={6994ad04-93ef-11d0-a3cc-00a0c9223196},RealtimeWave,Interface\n"
	"AddInterface={65e8773e-8f56-11d0-a3b9-00a0c9223196},RealtimeWave,Interface\n"
	"AddInterface={65e8773d-8f56-11d0-a3b9-00a0c9223196},RealtimeWave,Interface\n"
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
	HDEVINFO set = SetupDiGetClassDevsA(&media_class, NULL, NULL, 0);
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

static void install(int bits)
{
	char dir[MAX_PATH], path[MAX_PATH + 20], src[MAX_PATH], *p;
	BOOL reboot = 2;
	FILE *file;

	remove_old_devices();

	GetModuleFileNameA(NULL, src, sizeof(src));
	p = strrchr(src, '\\') + 1;
	sprintf(p, "testaudio%d.sys", bits);
	GetTempPathA(sizeof(dir), dir);
	strcat(dir, DRIVER);
	CreateDirectoryA(dir, NULL);
	sprintf(path, "%s\\" DRIVER ".sys", dir);
	CHECK(CopyFileA(src, path, FALSE), "%s", src);
	sprintf(inf_path, "%s\\" DRIVER ".inf", dir);
	if (!(file = fopen(inf_path, "w"))) return;
	fputs(inf, file);
	fclose(file);

	device_set = SetupDiCreateDeviceInfoList(&media_class, NULL);
	CHECK(device_set != INVALID_HANDLE_VALUE);
	CHECK(SetupDiCreateDeviceInfoA(device_set, "LswTestAudio", &media_class, NULL, NULL, DICD_GENERATE_ID, &device));
	CHECK(SetupDiSetDeviceRegistryPropertyA(device_set, &device, SPDRP_HARDWAREID, (BYTE *)HARDWARE_ID "\0",
						sizeof(HARDWARE_ID "\0")));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, device_set, &device));
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, HARDWARE_ID, inf_path, INSTALLFLAG_FORCE, &reboot));
	CHECK(!reboot);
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

static void enable_device(BOOL enable)
{
	SP_PROPCHANGE_PARAMS params = { { sizeof(params.ClassInstallHeader), DIF_PROPERTYCHANGE } };

	params.StateChange = enable ? DICS_ENABLE : DICS_DISABLE;
	params.Scope = DICS_FLAG_GLOBAL;
	CHECK(SetupDiSetClassInstallParamsW(device_set, &device, &params.ClassInstallHeader, sizeof(params)));
	CHECK(SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, device_set, &device));
}

/***********************************************************************
 * endpoints
 */

static BOOL get_string(IMMDevice *dev, const PROPERTYKEY *key, WCHAR *buffer)
{
	IPropertyStore *store;
	PROPVARIANT value;

	buffer[0] = 0;
	if (IMMDevice_OpenPropertyStore(dev, STGM_READ, &store)) return FALSE;
	PropVariantInit(&value);
	if (!IPropertyStore_GetValue(store, key, &value) && value.vt == VT_LPWSTR) lstrcpynW(buffer, value.pwszVal, 200);
	PropVariantClear(&value);
	IPropertyStore_Release(store);
	return buffer[0] != 0;
}

/* get one end of a cable */
static IMMDevice *find_end(int cable, int end, DWORD states)
{
	IMMDeviceCollection *list;
	IMMDevice *dev, *ret = NULL;
	WCHAR name[200], expect[200];
	UINT count = 0, i;

	swprintf(expect, 200, L"%ls (" DEVICE_NAME ")", ends[cable][end].name);
	CHECK(!IMMDeviceEnumerator_EnumAudioEndpoints(enumerator, ends[cable][end].flow, states, &list));
	IMMDeviceCollection_GetCount(list, &count);
	for (i = 0; !ret && i < count; i++) {
		CHECK(!IMMDeviceCollection_Item(list, i, &dev));
		if (get_string(dev, &friendly_name, name) && !wcscmp(name, expect)) ret = dev;
		else IMMDevice_Release(dev);
	}
	IMMDeviceCollection_Release(list);
	return ret;
}

static IAudioClient *open_end(int cable, int end)
{
	IMMDevice *dev = find_end(cable, end, DEVICE_STATE_ACTIVE);
	IAudioClient *client = NULL;
	HRESULT hr;

	if (!dev) return NULL;
	hr = IMMDevice_Activate(dev, &iid_client, CLSCTX_ALL, NULL, (void **)&client);
	CHECK(!hr, "%#lx", hr);
	IMMDevice_Release(dev);
	return client;
}

static void init_format(WAVEFORMATEX *format, DWORD rate, WORD channels, WORD bits)
{
	memset(format, 0, sizeof(*format));
	format->wFormatTag = WAVE_FORMAT_PCM;
	format->nChannels = channels;
	format->nSamplesPerSec = rate;
	format->wBitsPerSample = bits;
	format->nBlockAlign = channels * bits / 8;
	format->nAvgBytesPerSec = rate * format->nBlockAlign;
}

static void test_endpoints(void)
{
	WAVEFORMATEX format, *mix;
	IPropertyStore *store;
	IAudioClient *client;
	PROPVARIANT value;
	IMMEndpoint *endpoint;
	EDataFlow flow;
	IMMDevice *dev;
	WCHAR name[200];
	HRESULT hr;
	int i, j;

	for (i = 0; i < 2; i++) for (j = 0; j < 2; j++) {
		dev = find_end(i, j, DEVICE_STATE_ACTIVE);
		CHECK(dev != NULL, "%d %d", i, j);
		if (!dev) continue;
		CHECK(get_string(dev, &description, name) && !wcscmp(name, ends[i][j].name), "%ls", name);
		CHECK(!IMMDevice_OpenPropertyStore(dev, STGM_READ, &store));
		PropVariantInit(&value);
		CHECK(!IPropertyStore_GetValue(store, &form_factor, &value));
		CHECK(value.vt == VT_UI4 && value.ulVal == ends[i][j].form, "%u %lu", value.vt, value.ulVal);
		IPropertyStore_Release(store);
		CHECK(!IMMDevice_QueryInterface(dev, &iid_endpoint, (void **)&endpoint));
		CHECK(!IMMEndpoint_GetDataFlow(endpoint, &flow) && flow == ends[i][j].flow);
		IMMEndpoint_Release(endpoint);
		IMMDevice_Release(dev);

		if (!(client = open_end(i, j))) continue;
		hr = IAudioClient_GetMixFormat(client, &mix);
		CHECK(!hr, "%#lx", hr);
		if (!hr) CHECK(mix->nSamplesPerSec == RATE && mix->nChannels == CHANNELS && mix->wBitsPerSample == 32,
			       "%lu %u %u", mix->nSamplesPerSec, mix->nChannels, mix->wBitsPerSample);

		/* exclusive mode has the formats of the device only */
		init_format(&format, RATE, CHANNELS, BITS);
		hr = IAudioClient_IsFormatSupported(client, AUDCLNT_SHAREMODE_EXCLUSIVE, &format, NULL);
		CHECK(!hr, "%#lx", hr);
		init_format(&format, 44100, CHANNELS, BITS);
		hr = IAudioClient_IsFormatSupported(client, AUDCLNT_SHAREMODE_EXCLUSIVE, &format, NULL);
		CHECK(hr == AUDCLNT_E_UNSUPPORTED_FORMAT, "%#lx", hr);
		init_format(&format, RATE, CHANNELS, 24);
		hr = IAudioClient_IsFormatSupported(client, AUDCLNT_SHAREMODE_EXCLUSIVE, &format, NULL);
		CHECK(hr == AUDCLNT_E_UNSUPPORTED_FORMAT, "%#lx", hr);

		/* another rate in shared mode has to be asked for */
		init_format(&format, 44100, CHANNELS, BITS);
		hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, &format, NULL);
		CHECK(hr == AUDCLNT_E_UNSUPPORTED_FORMAT, "%#lx", hr);
		IAudioClient_Release(client);
	}
}

/***********************************************************************
 * streams
 */

struct stream {
	IAudioClient *client;
	WAVEFORMATEX format;
	HANDLE event;
	UINT32 size;		/* of the buffer */
	int late;		/* how often the buffer ran empty or over */
	void (*make)(const struct stream *, UINT64 pos, BYTE *data, UINT32 count);
	double hz;
	UINT64 done, total;
	BYTE *data;		/* what has been recorded */
};

static HRESULT init_client(struct stream *stream, IAudioClient *client, DWORD flags, AUDCLNT_SHAREMODE mode, DWORD rate,
			   WORD channels, WORD bits)
{
	HRESULT hr;

	memset(stream, 0, sizeof(*stream));
	if (!(stream->client = client)) return E_FAIL;
	init_format(&stream->format, rate, channels, bits);
	stream->event = CreateEventA(NULL, FALSE, FALSE, NULL);
	hr = IAudioClient_Initialize(stream->client, mode, flags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 1000000,
				     mode ? 1000000 : 0, &stream->format, NULL);
	if (!hr) hr = IAudioClient_SetEventHandle(stream->client, stream->event);
	if (!hr) hr = IAudioClient_GetBufferSize(stream->client, &stream->size);
	CHECK(!hr, "%#lx", hr);
	return hr;
}

static HRESULT init_stream(struct stream *stream, int cable, int end, DWORD flags, AUDCLNT_SHAREMODE mode, DWORD rate,
			   WORD channels, WORD bits)
{
	return init_client(stream, open_end(cable, end), flags, mode, rate, channels, bits);
}

static void free_stream(struct stream *stream)
{
	if (stream->client) IAudioClient_Release(stream->client);
	CloseHandle(stream->event);
	free(stream->data);
}

/* fill the buffer as far as possible */
static HRESULT fill(struct stream *stream, IAudioRenderClient *render)
{
	UINT32 padding, count;
	BYTE *data;
	HRESULT hr;

	if ((hr = IAudioClient_GetCurrentPadding(stream->client, &padding))) return hr;
	if (!padding && stream->done && stream->done < stream->total) stream->late++;
	count = min(stream->size - padding, stream->total - stream->done);
	if (!count) return S_OK;
	if ((hr = IAudioRenderClient_GetBuffer(render, count, &data))) return hr;
	stream->make(stream, stream->done, data, count);
	stream->done += count;
	return IAudioRenderClient_ReleaseBuffer(render, count, 0);
}

static DWORD WINAPI play_thread(void *arg)
{
	struct stream *stream = arg;
	IAudioRenderClient *render;
	UINT32 padding = 1;
	HRESULT hr;
	int i;

	hr = IAudioClient_GetService(stream->client, &iid_render, (void **)&render);
	CHECK(!hr, "%#lx", hr);
	if (hr) return 0;
	if (!hr) hr = fill(stream, render);
	if (!hr) hr = IAudioClient_Start(stream->client);
	while (!hr && stream->done < stream->total) {
		if (WaitForSingleObject(stream->event, 5000)) {
			CHECK(0, "no event");
			break;
		}
		hr = fill(stream, render);
	}
	CHECK(!hr, "%#lx", hr);
	for (i = 0; !hr && padding && i < 500; i++) {
		Sleep(10);
		hr = IAudioClient_GetCurrentPadding(stream->client, &padding);
	}
	CHECK(!padding, "%u", padding);
	IAudioRenderClient_Release(render);
	return 0;
}

static DWORD WINAPI record_thread(void *arg)
{
	struct stream *stream = arg;
	UINT64 pos, time, last_pos = 0, last_time = 0;
	IAudioCaptureClient *capture;
	UINT32 count;
	DWORD flags;
	HRESULT hr;
	BYTE *data;

	stream->data = malloc(stream->total * stream->format.nBlockAlign);
	hr = IAudioClient_GetService(stream->client, &iid_capture, (void **)&capture);
	if (!hr) hr = IAudioClient_Start(stream->client);
	CHECK(!hr, "%#lx", hr);
	while (!hr && stream->done < stream->total) {
		if (WaitForSingleObject(stream->event, 5000)) {
			CHECK(0, "no event");
			break;
		}
		while (!(hr = IAudioCaptureClient_GetBuffer(capture, &data, &count, &flags, &pos, &time))) {
			if (stream->done && (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY)) stream->late++;
			else CHECK(!stream->done || pos == last_pos, "%llu %llu", pos, last_pos);
			CHECK(time > last_time, "%llu %llu", time, last_time);
			last_pos = pos + count;
			last_time = time;
			pos = min(count, stream->total - stream->done);
			memcpy(stream->data + stream->done * stream->format.nBlockAlign, data,
			       pos * stream->format.nBlockAlign);
			stream->done += pos;
			hr = IAudioCaptureClient_ReleaseBuffer(capture, count);
			CHECK(!hr, "%#lx", hr);
		}
		if (hr == AUDCLNT_S_BUFFER_EMPTY) hr = S_OK;
	}
	CHECK(!hr, "%#lx", hr);
	IAudioCaptureClient_Release(capture);
	hr = IAudioClient_Stop(stream->client);
	CHECK(!hr, "%#lx", hr);
	return 0;
}

/* every frame has a different value, from which the number of the frame can be found */
static DWORD get_frame(DWORD n)
{
	n *= 0x9e3779b1;
	return n ^ n >> 16;
}

static DWORD get_number(DWORD frame)
{
	return (frame ^ frame >> 16) * 0x0e8b2f51;	/* the inverse of the factor above */
}

static void make_numbers(const struct stream *stream, UINT64 pos, BYTE *data, UINT32 count)
{
	DWORD *frames = (DWORD *)data;

	while (count--) *frames++ = get_frame(++pos);
}

/* count jumps between the frames that were recorded */
static int check_numbers(const struct stream *stream, DWORD total)
{
	/* silence is frame 0 */
	DWORD i, n, next = 1, *frames = (DWORD *)stream->data;
	int jumps = 0, wrong = 0, missing = total;

	for (i = 0; i < stream->done; i++) {
		if (!(n = get_number(frames[i]))) continue;
		if (n > total) {
			wrong++;
			continue;
		}
		if (n != next) jumps++;
		next = n + 1;
		missing--;
	}
	if (next != total + 1) jumps++;
	CHECK(!wrong, "%d", wrong);
	CHECK(missing < (int)total / (slow ? 2 : 10), "%d", missing);
	return jumps;
}

/* everything that is played must be recorded without a change */
static void transfer(int cable, BOOL loopback, AUDCLNT_SHAREMODE mode)
{
	struct stream play, record;
	HANDLE threads[2];
	int run, jumps = -1;

	for (run = 0; run < 5 && jumps; run++) {
		if (init_stream(&record, cable, !loopback, loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0,
				loopback ? AUDCLNT_SHAREMODE_SHARED : mode, RATE, CHANNELS, BITS)) return;
		if (init_stream(&play, cable, 0, 0, mode, RATE, CHANNELS, BITS)) return;
		play.make = make_numbers;
		play.total = RATE;
		record.total = RATE * 2;
		threads[0] = CreateThread(NULL, 0, record_thread, &record, 0, NULL);
		Sleep(100);
		threads[1] = CreateThread(NULL, 0, play_thread, &play, 0, NULL);
		WaitForMultipleObjects(2, threads, TRUE, INFINITE);
		CloseHandle(threads[0]);
		CloseHandle(threads[1]);
		jumps = check_numbers(&record, play.total);
		if (jumps) printf("cable %d, loopback %d, mode %d: %d jumps, late %d %d\n", cable, loopback, mode, jumps,
				  play.late, record.late);
		free_stream(&play);
		free_stream(&record);
	}
	CHECK(!jumps || slow, "%d", jumps);
}

static void test_transfer(void)
{
	int i;

	for (i = 0; i < 2; i++) {
		transfer(i, FALSE, AUDCLNT_SHAREMODE_SHARED);
		transfer(i, TRUE, AUDCLNT_SHAREMODE_SHARED);
		transfer(i, FALSE, AUDCLNT_SHAREMODE_EXCLUSIVE);
	}
}

static void make_sine(const struct stream *stream, UINT64 pos, BYTE *data, UINT32 count)
{
	WORD channels = stream->format.nChannels, bits = stream->format.wBitsPerSample, j;
	UINT32 i;

	for (i = 0; i < count; i++) {
		double value = 0.5 * sin(2 * M_PI * stream->hz * (pos + i) / stream->format.nSamplesPerSec);
		int sample = lrint(value * 2147483647);

		for (j = 0; j < channels; j++) {
			if (bits == 8) *data++ = (sample >> 24) + 128;
			else {
				memcpy(data, (BYTE *)&sample + 4 - bits / 8, bits / 8);
				data += bits / 8;
			}
		}
	}
}

/* get the amplitude of a frequency in what was recorded, and how much else there is */
static double analyze(const struct stream *stream, double hz, double *rest)
{
	double w = 2 * M_PI * hz / RATE, ss = 0, sc = 0, cc = 0, ys = 0, yc = 0, yy = 0, a, b, det;
	const short *data = (const short *)stream->data;
	UINT64 start = 0, i, count = RATE / 4;

	while (start < stream->done && abs(data[start * CHANNELS]) < 500) start++;
	start += RATE / 20;
	*rest = 1;
	if (start + count > stream->done) return 0;
	for (i = 0; i < count; i++) {
		double y = data[(start + i) * CHANNELS] / 32768.0, s = sin(w * i), c = cos(w * i);

		ss += s * s; cc += c * c; sc += s * c; ys += y * s; yc += y * c; yy += y * y;
	}
	det = ss * cc - sc * sc;
	a = (ys * cc - yc * sc) / det;
	b = (yc * ss - ys * sc) / det;
	*rest = sqrt(max(yy - a * ys - b * yc, 0) / max(yy, 1e-9));
	return sqrt(a * a + b * b);
}

static void convert(int cable, DWORD rate, WORD channels, WORD bits, double hz, float volume)
{
	struct stream play, record;
	double amplitude = 0, rest = 1, limit = bits == 8 ? 0.02 : 0.001;
	ISimpleAudioVolume *control;
	HANDLE threads[2];
	HRESULT hr;
	int run;

	for (run = 0; run < 5 && rest > limit; run++) {
		if (init_stream(&record, cable, 1, 0, AUDCLNT_SHAREMODE_SHARED, RATE, CHANNELS, BITS)) return;
		if (init_stream(&play, cable, 0, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, AUDCLNT_SHAREMODE_SHARED, rate, channels,
				bits)) return;
		hr = IAudioClient_GetService(play.client, &iid_volume, (void **)&control);
		CHECK(!hr, "%#lx", hr);
		CHECK(!ISimpleAudioVolume_SetMasterVolume(control, volume, NULL));
		play.make = make_sine;
		play.hz = hz;
		play.total = rate / 2;
		record.total = RATE;
		threads[0] = CreateThread(NULL, 0, record_thread, &record, 0, NULL);
		Sleep(100);
		threads[1] = CreateThread(NULL, 0, play_thread, &play, 0, NULL);
		WaitForMultipleObjects(2, threads, TRUE, INFINITE);
		CloseHandle(threads[0]);
		CloseHandle(threads[1]);
		amplitude = analyze(&record, hz, &rest);
		if (rest > limit) printf("cable %d, %lu Hz, %u channels, %u bits: %g, %g; late %d %d\n", cable, rate, channels,
					 bits, amplitude, rest, play.late, record.late);
		CHECK(!ISimpleAudioVolume_SetMasterVolume(control, 1, NULL));
		ISimpleAudioVolume_Release(control);
		free_stream(&play);
		free_stream(&record);
	}
	CHECK(slow || rest <= limit, "%lu Hz, %u channels, %u bits: %g", rate, channels, bits, rest);
	CHECK(slow || fabs(amplitude - 0.5 * volume) < 0.01 * volume, "%lu Hz, %u channels, %u bits: %g", rate, channels,
	      bits, amplitude);
}

static void test_conversion(void)
{
	convert(0, 44100, 2, 16, 1000, 1);
	convert(1, 44100, 1, 16, 440, 1);
	convert(0, 22050, 1, 8, 1000, 1);
	convert(1, 96000, 2, 24, 5000, 1);
	convert(0, 8000, 1, 16, 3000, 1);
	convert(1, RATE, 2, 32, 1000, 0.25);
}

static void test_clock(void)
{
	struct stream play;
	IAudioClock *clock;
	UINT64 freq, pos, start_pos, last, qpc;
	double start, elapsed;
	HANDLE thread;
	HRESULT hr;
	int i, j;

	for (i = 0; i < 2; i++) {
		if (init_stream(&play, i, 0, 0, AUDCLNT_SHAREMODE_SHARED, RATE, CHANNELS, BITS)) return;
		play.make = make_numbers;
		play.total = RATE;
		hr = IAudioClient_GetService(play.client, &iid_clock, (void **)&clock);
		CHECK(!hr, "%#lx", hr);
		CHECK(!IAudioClock_GetFrequency(clock, &freq) && freq);
		CHECK(!IAudioClock_GetPosition(clock, &pos, &qpc) && !pos, "%llu", pos);
		thread = CreateThread(NULL, 0, play_thread, &play, 0, NULL);
		for (j = 0, pos = 0; !pos && j < 500; j++) {
			Sleep(1);
			IAudioClock_GetPosition(clock, &pos, &qpc);
		}
		start = seconds();
		last = start_pos = pos;
		do {
			Sleep(1);
			CHECK(!IAudioClock_GetPosition(clock, &pos, &qpc));
			CHECK(pos >= last, "%llu %llu", pos, last);
			last = pos;
			elapsed = seconds() - start;
		} while (elapsed < 0.6);
		CHECK(slow || fabs((double)(pos - start_pos) / freq - elapsed) < 0.03, "%g in %g s",
		      (double)(pos - start_pos) / freq, elapsed);
		WaitForSingleObject(thread, INFINITE);
		CloseHandle(thread);
		Sleep(200);	/* until the end has been played, too */
		IAudioClock_GetPosition(clock, &pos, &qpc);
		CHECK(fabs((double)pos / freq - 1) < 0.001, "%llu %llu", pos, freq);
		CHECK(!IAudioClient_Stop(play.client));
		CHECK(!IAudioClient_Reset(play.client));
		CHECK(!IAudioClock_GetPosition(clock, &pos, &qpc) && !pos, "%llu", pos);
		IAudioClock_Release(clock);
		free_stream(&play);
	}
}

/* the oldest interface */
static void test_wave(void)
{
	WAVEOUTCAPSW caps;
	WAVEFORMATEX format;
	WAVEHDR header = { 0 };
	struct stream stream;
	double start, elapsed;
	HWAVEOUT wave;
	HANDLE event;
	UINT i, count = waveOutGetNumDevs(), ret;

	for (i = 0; i < count; i++)
		if (!waveOutGetDevCapsW(i, &caps, sizeof(caps)) && !wcsncmp(caps.szPname, L"Speakers (" DEVICE_NAME, 20)) break;
	CHECK(i < count, "%u devices", count);
	if (i == count) return;
	event = CreateEventA(NULL, FALSE, FALSE, NULL);
	init_format(&format, 11025, 1, 8);
	ret = waveOutOpen(&wave, i, &format, (DWORD_PTR)event, 0, CALLBACK_EVENT);
	CHECK(!ret, "%u", ret);
	if (ret) return;
	stream.format = format;
	stream.hz = 440;
	header.dwBufferLength = 5512;
	header.lpData = malloc(header.dwBufferLength);
	make_sine(&stream, 0, (BYTE *)header.lpData, header.dwBufferLength);
	CHECK(!waveOutPrepareHeader(wave, &header, sizeof(header)));
	start = seconds();
	CHECK(!waveOutWrite(wave, &header, sizeof(header)));
	while (!(header.dwFlags & WHDR_DONE) && !WaitForSingleObject(event, 5000));
	elapsed = seconds() - start;
	CHECK(header.dwFlags & WHDR_DONE);
	CHECK(elapsed > 0.35 && (slow || elapsed < 0.8), "%g", elapsed);
	CHECK(!waveOutUnprepareHeader(wave, &header, sizeof(header)));
	CHECK(!waveOutClose(wave));
	free(header.lpData);
	CloseHandle(event);
}

/***********************************************************************
 * the filters of the driver
 */

static DWORD ks_property(HANDLE filter, void *property, DWORD size, void *data, DWORD data_size, DWORD *ret_size)
{
	OVERLAPPED ovl = { 0 };
	DWORD ret = 0, dummy;

	if (!ret_size) ret_size = &dummy;
	*ret_size = 0;
	ovl.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	if (!DeviceIoControl(filter, IOCTL_KS_PROPERTY, property, size, data, data_size, ret_size, &ovl)) {
		ret = GetLastError();
		if (ret == ERROR_IO_PENDING) ret = GetOverlappedResult(filter, &ovl, ret_size, TRUE) ? 0 : GetLastError();
	}
	CloseHandle(ovl.hEvent);
	return ret;
}

static HANDLE open_filter(const char *name)
{
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	HANDLE ret = INVALID_HANDLE_VALUE;
	char buffer[1000];
	SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail = (void *)buffer;
	HDEVINFO set;
	DWORD i;

	set = SetupDiGetClassDevsA(&audio_category, NULL, NULL, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
	for (i = 0; ret == INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(set, NULL, &audio_category, i, &iface); i++) {
		detail->cbSize = sizeof(*detail);
		if (!SetupDiGetDeviceInterfaceDetailA(set, &iface, detail, sizeof(buffer), NULL, NULL)) continue;
		strlwr(detail->DevicePath);
		if (!strstr(detail->DevicePath, "#lswtestaudio#") || !strstr(detail->DevicePath, name)) continue;
		ret = CreateFileA(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
				  FILE_FLAG_OVERLAPPED, NULL);
		CHECK(ret != INVALID_HANDLE_VALUE, "%s", detail->DevicePath);
	}
	SetupDiDestroyDeviceInfoList(set);
	return ret;
}

/* the WaveRT device, which has the bit 8 in the id, has another interface */
static DWORD create_pin(HANDLE filter, DWORD id, DWORD rate, HANDLE *pin)
{
	struct {
		KSPIN_CONNECT connect;
		KSDATAFORMAT format;
		WAVEFORMATEX wave;
		WORD pad;
	} request;

	memset(&request, 0, sizeof(request));
	request.connect.Interface.Set = KSINTERFACESETID_Standard;
	request.connect.Interface.Id = id & 0x100 ? KSINTERFACE_STANDARD_LOOPED_STREAMING : KSINTERFACE_STANDARD_STREAMING;
	request.connect.Medium.Set = KSMEDIUMSETID_Standard;
	request.connect.Medium.Id = KSMEDIUM_TYPE_ANYINSTANCE;
	request.connect.PinId = id & 0xff;
	request.connect.Priority.PriorityClass = KSPRIORITY_NORMAL;
	request.connect.Priority.PrioritySubClass = 1;
	request.format.FormatSize = sizeof(request.format) + sizeof(request.wave);
	request.format.SampleSize = CHANNELS * BITS / 8;
	request.format.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
	request.format.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
	request.format.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
	init_format(&request.wave, rate, CHANNELS, BITS);
	*pin = NULL;
	return KsCreatePin(filter, &request.connect, GENERIC_READ | GENERIC_WRITE, pin);
}

static void test_filters(void)
{
	static const char *const names[2][2] = { { "cyclictopology", "cyclicwave" }, { "realtimetopology", "realtimewave" } };
	struct {
		KSPROPERTY_DESCRIPTION desc;
		KSPROPERTY_MEMBERSHEADER members;
		KSPROPERTY_STEPPING_LONG stepping;
	} support;
	KSNODEPROPERTY_AUDIO_CHANNEL volume;
	HANDLE filter, pin, pin2;
	LONG level;
	KSP_PIN property;
	DWORD ret, size, value;
	int i;

	memset(&volume, 0, sizeof(volume));
	for (i = 0; i < 2; i++) {
		filter = open_filter(names[i][0]);
		CHECK(filter != INVALID_HANDLE_VALUE, "%s", names[i][0]);
		memset(&property, 0, sizeof(property));
		property.Property.Set = KSPROPSETID_Pin;
		property.Property.Id = KSPROPERTY_PIN_CTYPES;
		property.Property.Flags = KSPROPERTY_TYPE_GET;
		ret = ks_property(filter, &property, sizeof(property), &value, sizeof(value), &size);
		CHECK(!ret && size == sizeof(value) && value == 4, "%lu %lu %lu", ret, size, value);
		property.Property.Id = KSPROPERTY_PIN_DATAFLOW;
		property.PinId = 4;
		ret = ks_property(filter, &property, sizeof(property), &value, sizeof(value), &size);
		CHECK(ret != 0);

		/* the property of the node is handled by the driver */
		volume.NodeProperty.Property.Set = audio_properties;
		volume.NodeProperty.Property.Id = KSPROPERTY_AUDIO_VOLUMELEVEL;
		volume.NodeProperty.Property.Flags = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_TOPOLOGY;
		volume.NodeProperty.NodeId = 0;
		ret = ks_property(filter, &volume, sizeof(volume), &level, sizeof(level), &size);
		CHECK(!ret && size == sizeof(level), "%lu %lu", ret, size);
		volume.NodeProperty.Property.Flags = KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_TOPOLOGY;
		level = -(i + 6) * 65536;
		ret = ks_property(filter, &volume, sizeof(volume), &level, sizeof(level), &size);
		CHECK(!ret, "%lu", ret);
		volume.NodeProperty.Property.Flags = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_TOPOLOGY;
		level = 1;
		ret = ks_property(filter, &volume, sizeof(volume), &level, sizeof(level), &size);
		CHECK(!ret && level == -(i + 6) * 65536, "%lu %ld", ret, level);
		ret = ks_property(filter, &volume, sizeof(volume), NULL, 0, &size);
		CHECK(ret == ERROR_MORE_DATA, "%lu %lu", ret, size);
		volume.NodeProperty.Property.Flags = KSPROPERTY_TYPE_BASICSUPPORT | KSPROPERTY_TYPE_TOPOLOGY;
		ret = ks_property(filter, &volume, sizeof(volume), &value, sizeof(value), &size);
		CHECK(!ret && (value & KSPROPERTY_TYPE_SET), "%lu %#lx", ret, value);
		ret = ks_property(filter, &volume, sizeof(volume), &support, sizeof(support), &size);
		CHECK(!ret && size == sizeof(support) && support.stepping.SteppingDelta == VOLUME_STEP &&
		      support.stepping.Bounds.SignedMinimum == VOLUME_MIN, "%lu %lu", ret, size);
		volume.NodeProperty.NodeId = 1;
		ret = ks_property(filter, &volume, sizeof(volume), &value, sizeof(value), &size);
		CHECK(ret != 0);
		volume.NodeProperty.NodeId = 0;
		volume.NodeProperty.Property.Id = KSPROPERTY_AUDIO_MUTE;
		ret = ks_property(filter, &volume, sizeof(volume), &value, sizeof(value), &size);
		CHECK(ret == ERROR_SET_NOT_FOUND || ret == ERROR_NOT_FOUND, "%lu", ret);
		CloseHandle(filter);

		/* there is only one stream for each pin, and only one format */
		filter = open_filter(names[i][1]);
		CHECK(filter != INVALID_HANDLE_VALUE, "%s", names[i][1]);
		for (value = 0; value < 4; value += 2) {
			DWORD id = value | i << 8;

			for (size = 0; size < 100; size++) {
				/* the audio service might not have closed it yet */
				if (!(ret = create_pin(filter, id, RATE, &pin))) break;
				Sleep(50);
			}
			CHECK(!ret, "%lx: %lu", id, ret);
			ret = create_pin(filter, id, RATE, &pin2);
			CHECK(ret != 0, "%lx: %lu", id, ret);
			CloseHandle(pin);
			ret = create_pin(filter, id, 44100, &pin);
			CHECK(ret != 0, "%lx: %lu", id, ret);
			ret = create_pin(filter, id + 1, RATE, &pin);
			CHECK(ret != 0, "%lx: %lu", id, ret);
			ret = create_pin(filter, id, RATE, &pin);
			CHECK(!ret, "%lx: %lu", id, ret);
			CloseHandle(pin);
		}
		CloseHandle(filter);
	}
}

/***********************************************************************
 * devices that come and go
 */

static LONG active, gone;

static HRESULT WINAPI client_QueryInterface(IMMNotificationClient *iface, REFIID iid, void **out)
{
	*out = iface;
	return S_OK;
}
static ULONG WINAPI client_AddRef(IMMNotificationClient *iface) { return 2; }
static ULONG WINAPI client_Release(IMMNotificationClient *iface) { return 1; }
static HRESULT WINAPI client_OnDeviceStateChanged(IMMNotificationClient *iface, const WCHAR *id, DWORD state)
{
	InterlockedIncrement(state == DEVICE_STATE_ACTIVE ? &active : &gone);
	return S_OK;
}
static HRESULT WINAPI client_OnDeviceAdded(IMMNotificationClient *iface, const WCHAR *id) { return S_OK; }
static HRESULT WINAPI client_OnDeviceRemoved(IMMNotificationClient *iface, const WCHAR *id) { return S_OK; }
static HRESULT WINAPI client_OnDefaultDeviceChanged(IMMNotificationClient *iface, EDataFlow flow, ERole role, const WCHAR *id)
{
	return S_OK;
}
static HRESULT WINAPI client_OnPropertyValueChanged(IMMNotificationClient *iface, const WCHAR *id, const PROPERTYKEY key)
{
	return S_OK;
}
static IMMNotificationClientVtbl client_vtbl =
{
	client_QueryInterface, client_AddRef, client_Release, client_OnDeviceStateChanged, client_OnDeviceAdded,
	client_OnDeviceRemoved, client_OnDefaultDeviceChanged, client_OnPropertyValueChanged
};
static IMMNotificationClient notification_client = { &client_vtbl };

static void test_plug(void)
{
	struct stream play;
	UINT32 padding;
	IMMDevice *dev;
	HRESULT hr;
	int i;

	CHECK(!IMMDeviceEnumerator_RegisterEndpointNotificationCallback(enumerator, &notification_client));
	if (init_stream(&play, 1, 0, 0, AUDCLNT_SHAREMODE_SHARED, RATE, CHANNELS, BITS)) return;
	hr = IAudioClient_Start(play.client);
	CHECK(!hr, "%#lx", hr);

	enable_device(FALSE);
	for (i = 0; gone < 4 && i < 600; i++) Sleep(50);
	CHECK(gone == 4 && !active, "%ld %ld", gone, active);
	for (i = 0; !(hr = IAudioClient_GetCurrentPadding(play.client, &padding)) && i < 600; i++) Sleep(50);
	CHECK(hr == AUDCLNT_E_DEVICE_INVALIDATED, "%#lx", hr);
	free_stream(&play);
	CHECK(!find_end(0, 0, DEVICE_STATE_ACTIVE));
	dev = find_end(0, 0, DEVICE_STATE_NOTPRESENT);
	CHECK(dev != NULL);
	if (dev) IMMDevice_Release(dev);

	enable_device(TRUE);
	for (i = 0; active < 4 && i < 600; i++) Sleep(50);
	CHECK(active == 4 && gone == 4, "%ld %ld", gone, active);
	CHECK(!IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(enumerator, &notification_client));
	transfer(0, FALSE, AUDCLNT_SHAREMODE_SHARED);
	transfer(1, FALSE, AUDCLNT_SHAREMODE_SHARED);
}

/* does the machine run threads in time? */
/* play a tone on a device whose name contains this, for tests of other drivers */
static void play_tone(const char *name, double hz, double seconds)
{
	IAudioClient *client = NULL;
	IMMDeviceCollection *list;
	struct stream stream;
	WCHAR buffer[200];
	char text[200];
	IMMDevice *dev;
	UINT count = 0, i;

	CHECK(!IMMDeviceEnumerator_EnumAudioEndpoints(enumerator, eRender, DEVICE_STATE_ACTIVE, &list));
	IMMDeviceCollection_GetCount(list, &count);
	for (i = 0; !client && i < count; i++) {
		CHECK(!IMMDeviceCollection_Item(list, i, &dev));
		get_string(dev, &friendly_name, buffer);
		WideCharToMultiByte(CP_ACP, 0, buffer, -1, text, sizeof(text), NULL, NULL);
		if (strstr(text, name)) CHECK(!IMMDevice_Activate(dev, &iid_client, CLSCTX_ALL, NULL, (void **)&client));
		IMMDevice_Release(dev);
	}
	IMMDeviceCollection_Release(list);
	CHECK(client != NULL, "%s is not there", name);
	if (init_client(&stream, client, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, AUDCLNT_SHAREMODE_SHARED, RATE, CHANNELS, BITS)) return;
	printf("playing on %s\n", text);
	stream.make = make_sine;
	stream.hz = hz;
	stream.total = seconds * RATE;
	play_thread(&stream);
	free_stream(&stream);
}

static void check_speed(void)
{
	double longest = 0;
	int i;

	timeBeginPeriod(1);
	for (i = 0; i < 100; i++) {
		double start = seconds();

		Sleep(5);
		longest = max(longest, seconds() - start);
	}
	slow = longest > 0.02;
	printf("sleeping for 5 ms takes up to %.1f ms%s\n", longest * 1000, slow ? ": too slow for some checks" : "");
}

static void run_tests(void)
{
	RUN(test_endpoints);
	RUN(test_transfer);
	RUN(test_conversion);
	RUN(test_clock);
	RUN(test_wave);
	RUN(test_filters);
}

/* the same with the 32-bit program */
static void test_32bit(void)
{
	STARTUPINFOA startup = { sizeof(startup) };
	PROCESS_INFORMATION process;
	char command[MAX_PATH + 10];
	DWORD code = ~0u;

	GetModuleFileNameA(NULL, command, MAX_PATH);
	strcpy(strrchr(command, '\\') + 1, "audio32.exe test");
	if (!CreateProcessA(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &process)) {
		CHECK(0, "%s", command);
		return;
	}
	WaitForSingleObject(process.hProcess, INFINITE);
	GetExitCodeProcess(process.hProcess, &code);
	CHECK(!code, "%lu", code);
	CloseHandle(process.hProcess);
	CloseHandle(process.hThread);
}

int main(int argc, char **argv)
{
	BOOL only_test = argc > 1 && (!strcmp(argv[1], "test") || !strcmp(argv[1], "play"));
	HRESULT hr;

	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	check_speed();
	if (!only_test) install(argc > 1 ? atoi(argv[1]) : 64);
	hr = CoCreateInstance(&clsid_enumerator, NULL, CLSCTX_ALL, &iid_enumerator, (void **)&enumerator);
	CHECK(!hr, "%#lx", hr);
	if (!hr && argc > 4 && !strcmp(argv[1], "play")) play_tone(argv[2], atof(argv[3]), atof(argv[4]));
	else if (!hr) {
		run_tests();
		if (!only_test) {
			RUN(test_32bit);
			RUN(test_plug);
		}
	}
	if (!only_test) RUN(remove_device);
	return finish("audio");
}
