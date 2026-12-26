// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Parts of the Windows Runtime that programs made with .NET and WinUI 3 count
 * on: the error of a thread, addresses, deferrals, the application object, and
 * the free-threaded marshaler; and the registration for error reports.
 *
 * The interfaces are called by the number of the method, since not all headers
 * have them.
 */
#include "wintest.h"
#include <objbase.h>
#include <oleauto.h>
#include <winstring.h>

typedef IUnknown *obj;
#define M(o, n, ...) (((HRESULT (WINAPI *)(obj, ##__VA_ARGS__))(*(void ***)(o))[n]))

static const GUID iid_agile = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};
static const GUID iid_uri_factory = {0x44a9796f, 0x723e, 0x4fdf, {0xa2, 0x18, 0x03, 0x3e, 0x75, 0xb0, 0xc0, 0x84}};
static const GUID iid_uri_escape = {0xc1d432ba, 0xc824, 0x4452, {0xa7, 0xfd, 0x51, 0x2b, 0xc3, 0xbb, 0xe9, 0xa1}};
static const GUID iid_stringable = {0x96369f54, 0x8eb6, 0x48f0, {0xab, 0xce, 0xc1, 0xb2, 0x11, 0xe6, 0x27, 0xc3}};
static const GUID iid_deferral_factory = {0x65a1ecc5, 0x3fb5, 0x4832, {0x8c, 0xa9, 0xf0, 0x61, 0xb2, 0x81, 0xd1, 0x3a}};
static const GUID iid_closable = {0x30d5a829, 0x7fa4, 0x4026, {0x83, 0xbb, 0xd7, 0x5b, 0xae, 0x4e, 0xa9, 0x9e}};
static const GUID iid_core_app = {0x0aacf7a4, 0x5e1d, 0x49df, {0x80, 0x34, 0xfb, 0x6a, 0x68, 0xbc, 0x5e, 0xd1}};

static const GUID iid_keyboard = {0x3a3f9b56, 0x6798, 0x4bbc, {0x83, 0x3e, 0x0f, 0x34, 0xb1, 0x7c, 0x65, 0xff}};
static const GUID iid_mouse = {0xbca5e023, 0x7dd9, 0x4b6b, {0x9a, 0x92, 0x55, 0xd4, 0x3c, 0xb3, 0x8f, 0x73}};
static const GUID iid_touch = {0x20dd55f9, 0x13f1, 0x46c8, {0x92, 0x85, 0x2c, 0x05, 0xfa, 0x3e, 0xda, 0x6f}};

static HRESULT (WINAPI *pRoInitialize)(int);
static HRESULT (WINAPI *pRoGetActivationFactory)(HSTRING, REFIID, void **);
static BOOL (WINAPI *pRoOriginateErrorW)(HRESULT, UINT, const WCHAR *);
static BOOL (WINAPI *pRoTransformErrorW)(HRESULT, HRESULT, UINT, const WCHAR *);
static HRESULT (WINAPI *pGetRestrictedErrorInfo)(obj *);
static HRESULT (WINAPI *pSetRestrictedErrorInfo)(obj);
static void (WINAPI *pRoClearError)(void);
static HRESULT (WINAPI *pRoGetMatchingRestrictedErrorInfo)(HRESULT, obj *);
static HRESULT (WINAPI *pWindowsCreateString)(const WCHAR *, UINT32, HSTRING *);
static HRESULT (WINAPI *pWindowsDeleteString)(HSTRING);
static const WCHAR *(WINAPI *pWindowsGetStringRawBuffer)(HSTRING, UINT32 *);

static void load(void)
{
	HMODULE dll = LoadLibraryW(L"combase.dll");

#define F(name) p##name = (void *)GetProcAddress(dll, #name); CHECK(p##name != NULL, #name)
	F(RoInitialize);
	F(RoGetActivationFactory);
	F(RoOriginateErrorW);
	F(RoTransformErrorW);
	F(GetRestrictedErrorInfo);
	F(SetRestrictedErrorInfo);
	F(RoClearError);
	F(RoGetMatchingRestrictedErrorInfo);
	F(WindowsCreateString);
	F(WindowsDeleteString);
	F(WindowsGetStringRawBuffer);
#undef F
}

static HSTRING str(const WCHAR *s)
{
	HSTRING h = NULL;

	pWindowsCreateString(s, lstrlenW(s), &h);
	return h;
}

/* compares and frees the string */
static BOOL is(HSTRING h, const WCHAR *want)
{
	BOOL ret = !lstrcmpW(pWindowsGetStringRawBuffer(h, NULL), want);

	if (!ret)
		printf("got \"%ls\", wanted \"%ls\"\n", pWindowsGetStringRawBuffer(h, NULL), want);
	pWindowsDeleteString(h);
	return ret;
}

static obj factory(const WCHAR *class, const GUID *iid)
{
	HSTRING name = str(class);
	obj ret = NULL;
	HRESULT hr = pRoGetActivationFactory(name, iid, (void **)&ret);

	CHECK(hr == S_OK && ret, "%ls: %#lx", class, hr);
	pWindowsDeleteString(name);
	return ret;
}

static HRESULT details(obj info, WCHAR *text, HRESULT *error)
{
	BSTR desc = NULL, restricted = NULL, sid = NULL;
	HRESULT hr = M(info, 3, BSTR *, HRESULT *, BSTR *, BSTR *)(info, &desc, error, &restricted, &sid);

	lstrcpynW(text, restricted ? restricted : L"", 100);
	SysFreeString(desc);
	SysFreeString(restricted);
	SysFreeString(sid);
	return hr;
}

static void errors(void)
{
	WCHAR text[100];
	obj info, plain;
	HRESULT hr, error;

	pRoClearError();
	info = (obj)1;
	hr = pGetRestrictedErrorInfo(&info);
	CHECK(hr == S_FALSE && !info, "%#lx %p", hr, info);

	CHECK(!pRoOriginateErrorW(S_OK, 0, L"no error"));
	CHECK(pRoOriginateErrorW(E_ACCESSDENIED, 0, L"not today"));
	hr = pGetRestrictedErrorInfo(&info);
	CHECK(hr == S_OK && info, "%#lx", hr);
	if (!info)
		return;
	hr = details(info, text, &error);
	CHECK(hr == S_OK && error == E_ACCESSDENIED && !lstrcmpW(text, L"not today"), "%#lx %#lx %ls", hr, error, text);

	/* whoever gets it takes it away, and can put it back */
	plain = NULL;
	CHECK(pGetRestrictedErrorInfo(&plain) == S_FALSE && !plain);
	CHECK(pSetRestrictedErrorInfo(info) == S_OK);
	hr = pRoGetMatchingRestrictedErrorInfo(E_ACCESSDENIED, &plain);
	CHECK(hr == S_OK && plain, "%#lx", hr);
	if (plain) {
		hr = details(plain, text, &error);
		CHECK(hr == S_OK && error == E_ACCESSDENIED && !lstrcmpW(text, L"not today"), "%#lx %#lx %ls",
		      hr, error, text);
		plain->lpVtbl->Release(plain);
	}

	/* the older interface sees it too */
	pSetRestrictedErrorInfo(info);
	plain = NULL;
	hr = GetErrorInfo(0, (IErrorInfo **)&plain);
	CHECK(hr == S_OK && plain, "%#lx", hr);
	if (plain) {
		BSTR desc = NULL;

		hr = M(plain, 5, BSTR *)(plain, &desc);
		CHECK(hr == S_OK && desc && !lstrcmpW(desc, L"not today"), "%#lx %ls", hr, desc);
		SysFreeString(desc);
		plain->lpVtbl->Release(plain);
	}
	info->lpVtbl->Release(info);

	/* another code for the same error */
	CHECK(pRoOriginateErrorW(E_FAIL, 5, L"first one"));
	CHECK(pRoTransformErrorW(E_FAIL, E_INVALIDARG, 0, L"second"));
	info = NULL;
	hr = pGetRestrictedErrorInfo(&info);
	CHECK(hr == S_OK && info, "%#lx", hr);
	if (info) {
		hr = details(info, text, &error);
		CHECK(hr == S_OK && error == E_INVALIDARG && !lstrcmpW(text, L"second"), "%#lx %#lx %ls", hr, error, text);
		info->lpVtbl->Release(info);
	}
}

static void marshaler(void)
{
	IUnknown *ftm = NULL, *agile = NULL;
	HRESULT hr = CoCreateFreeThreadedMarshaler(NULL, &ftm);

	CHECK(hr == S_OK && ftm, "%#lx", hr);
	if (!ftm)
		return;
	hr = ftm->lpVtbl->QueryInterface(ftm, &iid_agile, (void **)&agile);
	CHECK(hr == S_OK && agile, "%#lx", hr);
	if (agile)
		agile->lpVtbl->Release(agile);
	ftm->lpVtbl->Release(ftm);
}

static const struct {
	int method;
	const WCHAR *want;
} parts[] = {
	{ 6, L"https://me:secret@www.example.com:8443/some/page.html?a=1&b=two#there" },
	{ 8, L"example.com" },		/* Domain */
	{ 9, L".html" },
	{ 10, L"#there" },
	{ 11, L"www.example.com" },
	{ 12, L"secret" },
	{ 13, L"/some/page.html" },
	{ 14, L"?a=1&b=two" },
	{ 17, L"https" },
	{ 18, L"me" },
};

static obj make_uri(obj uris, const WCHAR *text, HRESULT *hr)
{
	HSTRING s = str(text);
	obj uri = NULL;

	*hr = M(uris, 6, HSTRING, obj *)(uris, s, &uri);
	pWindowsDeleteString(s);
	return uri;
}

static void addresses(void)
{
	obj uris = factory(L"Windows.Foundation.Uri", &iid_uri_factory), uri, other, stringable = NULL;
	BOOLEAN same;
	HSTRING s, out;
	HRESULT hr;
	INT32 port;
	int i;

	if (!uris)
		return;
	uri = make_uri(uris, parts[0].want, &hr);
	CHECK(hr == S_OK && uri, "%#lx", hr);
	if (!uri)
		return;
	for (i = 0; i < (int)ARRAYSIZE(parts); i++) {
		out = NULL;
		hr = M(uri, parts[i].method, HSTRING *)(uri, &out);
		CHECK(hr == S_OK, "%d: %#lx", i, hr);
		CHECK(is(out, parts[i].want), "%d", i);
	}
	hr = M(uri, 19, INT32 *)(uri, &port);
	CHECK(hr == S_OK && port == 8443, "%#lx %d", hr, port);

	other = make_uri(uris, L"HTTPS://me:secret@WWW.example.com:8443/some/page.html?a=1&b=two#there", &hr);
	CHECK(hr == S_OK && other, "%#lx", hr);
	same = 0;
	hr = M(uri, 21, obj, BOOLEAN *)(uri, other, &same);
	CHECK(hr == S_OK && same, "%#lx %d", hr, same);
	other->lpVtbl->Release(other);

	s = str(L"../other/x.png?q");
	other = NULL;
	hr = M(uri, 22, HSTRING, obj *)(uri, s, &other);
	CHECK(hr == S_OK && other, "%#lx", hr);
	pWindowsDeleteString(s);
	if (other) {
		hr = M(uri, 21, obj, BOOLEAN *)(uri, other, &same);
		CHECK(hr == S_OK && !same, "%#lx %d", hr, same);
		out = NULL;
		hr = M(other, 13, HSTRING *)(other, &out);
		CHECK(hr == S_OK && is(out, L"/other/x.png"), "%#lx", hr);
		out = NULL;
		hr = M(other, 14, HSTRING *)(other, &out);
		CHECK(hr == S_OK && is(out, L"?q"), "%#lx", hr);
		other->lpVtbl->Release(other);
	}

	/* the kind that WinUI programs name their files with */
	other = make_uri(uris, L"ms-appx:///Assets/icon.png", &hr);
	CHECK(hr == S_OK && other, "%#lx", hr);
	if (other) {
		out = NULL;
		hr = M(other, 17, HSTRING *)(other, &out);
		CHECK(hr == S_OK && is(out, L"ms-appx"), "%#lx", hr);
		out = NULL;
		hr = M(other, 13, HSTRING *)(other, &out);
		CHECK(hr == S_OK && is(out, L"/Assets/icon.png"), "%#lx", hr);
		out = NULL;
		hr = M(other, 11, HSTRING *)(other, &out);
		CHECK(hr == S_OK && is(out, L""), "%#lx", hr);
		hr = other->lpVtbl->QueryInterface(other, &iid_stringable, (void **)&stringable);
		CHECK(hr == S_OK, "%#lx", hr);
		if (stringable) {
			out = NULL;
			hr = M(stringable, 6, HSTRING *)(stringable, &out);
			CHECK(hr == S_OK && is(out, L"ms-appx:///Assets/icon.png"), "%#lx", hr);
			stringable->lpVtbl->Release(stringable);
		}
		other->lpVtbl->Release(other);
	}

	other = make_uri(uris, L"no/scheme", &hr);
	CHECK(hr == E_INVALIDARG && !other, "%#lx", hr);
	uri->lpVtbl->Release(uri);
	uris->lpVtbl->Release(uris);

	uris = factory(L"Windows.Foundation.Uri", &iid_uri_escape);
	if (!uris)
		return;
	s = str(L"a b/\x00fc\x20ac&c");
	out = NULL;
	hr = M(uris, 7, HSTRING, HSTRING *)(uris, s, &out);
	CHECK(hr == S_OK, "%#lx", hr);
	pWindowsDeleteString(s);
	s = out;
	CHECK(!lstrcmpiW(pWindowsGetStringRawBuffer(s, NULL), L"a%20b%2F%C3%BC%E2%82%AC%26c"), "%ls",
	      pWindowsGetStringRawBuffer(s, NULL));
	out = NULL;
	hr = M(uris, 6, HSTRING, HSTRING *)(uris, s, &out);
	CHECK(hr == S_OK && is(out, L"a b/\x00fc\x20ac&c"), "%#lx", hr);
	pWindowsDeleteString(s);
	uris->lpVtbl->Release(uris);
}

/* a handler that counts */
static LONG handler_refs = 1, handler_calls;
static HRESULT WINAPI handler_qi(obj o, REFIID iid, void **out)
{
	*out = o;
	InterlockedIncrement(&handler_refs);
	return S_OK;
}
static ULONG WINAPI handler_addref(obj o) { return InterlockedIncrement(&handler_refs); }
static ULONG WINAPI handler_release(obj o) { return InterlockedDecrement(&handler_refs); }
static HRESULT WINAPI handler_invoke(obj o) { InterlockedIncrement(&handler_calls); return S_OK; }
static void *handler_vtbl[] = { handler_qi, handler_addref, handler_release, handler_invoke };
static struct { void *vtbl; } handler = { handler_vtbl };

static void deferrals(void)
{
	obj deferrals = factory(L"Windows.Foundation.Deferral", &iid_deferral_factory), deferral = NULL, closable = NULL;
	HRESULT hr;

	if (!deferrals)
		return;
	hr = M(deferrals, 6, void *, obj *)(deferrals, &handler, &deferral);
	CHECK(hr == S_OK && deferral, "%#lx", hr);
	if (!deferral)
		return;
	CHECK(handler_calls == 0);
	hr = M(deferral, 6)(deferral);
	CHECK(hr == S_OK && handler_calls == 1, "%#lx %ld", hr, handler_calls);
	hr = deferral->lpVtbl->QueryInterface(deferral, &iid_closable, (void **)&closable);
	CHECK(hr == S_OK, "%#lx", hr);
	if (closable) {
		hr = M(closable, 6)(closable);
		CHECK(hr == S_OK && handler_calls == 1, "%#lx %ld", hr, handler_calls);
		closable->lpVtbl->Release(closable);
	}
	deferral->lpVtbl->Release(deferral);
	deferrals->lpVtbl->Release(deferrals);
	CHECK(handler_refs == 1, "%ld", handler_refs);
}

static void application(void)
{
	obj app = factory(L"Windows.ApplicationModel.Core.CoreApplication", &iid_core_app), props = NULL, view = NULL;
	HRESULT hr;

	if (!app)
		return;
	hr = M(app, 11, obj *)(app, &props);
	CHECK(hr == S_OK && props, "%#lx", hr);
	if (props)
		props->lpVtbl->Release(props);
	/* a desktop program has no view */
	hr = M(app, 12, obj *)(app, &view);
	CHECK(FAILED(hr) && !view, "%#lx %p", hr, view);
	app->lpVtbl->Release(app);
}

static void reports(void)
{
	HMODULE dll = GetModuleHandleW(L"kernel32.dll");
	HRESULT (WINAPI *add_block)(void *, DWORD) = (void *)GetProcAddress(dll, "WerRegisterMemoryBlock");
	HRESULT (WINAPI *remove_block)(void *) = (void *)GetProcAddress(dll, "WerUnregisterMemoryBlock");
	HRESULT (WINAPI *add_file)(const WCHAR *, int, DWORD) = (void *)GetProcAddress(dll, "WerRegisterFile");
	HRESULT (WINAPI *remove_file)(const WCHAR *) = (void *)GetProcAddress(dll, "WerUnregisterFile");
	HRESULT (WINAPI *set_flags)(DWORD) = (void *)GetProcAddress(dll, "WerSetFlags");
	HRESULT (WINAPI *get_flags)(HANDLE, DWORD *) = (void *)GetProcAddress(dll, "WerGetFlags");
	const HRESULT not_found = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
	static char block[256];
	DWORD flags = 0;
	HRESULT hr;

	CHECK(add_block && remove_block && add_file && remove_file && set_flags && get_flags);
	if (!add_block || !remove_block || !add_file || !remove_file || !set_flags || !get_flags)
		return;
	hr = remove_block(block);
	CHECK(hr == not_found, "%#lx", hr);
	hr = add_block(block, sizeof(block));
	CHECK(hr == S_OK, "%#lx", hr);
	hr = remove_block(block);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = remove_block(block);
	CHECK(hr == not_found, "%#lx", hr);
	hr = add_block(block, 65537);
	CHECK(FAILED(hr), "%#lx", hr);
	hr = add_file(L"C:\\windows\\win.ini", 2, 0);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = remove_file(L"C:\\windows\\win.ini");
	CHECK(hr == S_OK, "%#lx", hr);
	hr = remove_file(L"C:\\windows\\win.ini");
	CHECK(hr == not_found, "%#lx", hr);
	hr = set_flags(4);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = get_flags(GetCurrentProcess(), &flags);
	CHECK(hr == S_OK && flags == 4, "%#lx %#lx", hr, flags);
}

/* an instance of a class that needs no parameters */
static obj instance(const WCHAR *class, const GUID *iid)
{
	static const GUID iid_activation = {0x35, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
	obj activation = factory(class, &iid_activation), inspectable = NULL, object = NULL;
	HRESULT hr;

	if (!activation)
		return NULL;
	hr = M(activation, 6, obj *)(activation, &inspectable);
	CHECK(hr == S_OK, "%#lx", hr);
	activation->lpVtbl->Release(activation);
	if (hr != S_OK)
		return NULL;
	hr = inspectable->lpVtbl->QueryInterface(inspectable, iid, (void **)&object);
	CHECK(hr == S_OK, "%#lx", hr);
	inspectable->lpVtbl->Release(inspectable);
	return object;
}

/* what is attached to the computer */
static void input_devices(void)
{
	obj object;
	INT32 value;

	if ((object = instance(L"Windows.Devices.Input.KeyboardCapabilities", &iid_keyboard))) {
		value = -1;
		CHECK(M(object, 6, INT32 *)(object, &value) == S_OK && (value == 0 || value == 1), "%d", value);
		object->lpVtbl->Release(object);
	}
	if ((object = instance(L"Windows.Devices.Input.MouseCapabilities", &iid_mouse))) {
		value = -1;
		CHECK(M(object, 6, INT32 *)(object, &value) == S_OK, "failed");
		CHECK(value == !!GetSystemMetrics(SM_MOUSEPRESENT), "%d", value);
		value = -1;
		CHECK(M(object, 7, INT32 *)(object, &value) == S_OK, "failed");
		CHECK(value == !!GetSystemMetrics(SM_MOUSEWHEELPRESENT), "%d", value);
		value = -1;
		CHECK(M(object, 9, INT32 *)(object, &value) == S_OK, "failed");
		CHECK(value == !!GetSystemMetrics(SM_SWAPBUTTON), "%d", value);
		value = -1;
		CHECK(M(object, 10, INT32 *)(object, &value) == S_OK, "failed");
		CHECK(value == GetSystemMetrics(SM_CMOUSEBUTTONS), "%d", value);
		object->lpVtbl->Release(object);
	}
	if ((object = instance(L"Windows.Devices.Input.TouchCapabilities", &iid_touch))) {
		value = -1;
		CHECK(M(object, 6, INT32 *)(object, &value) == S_OK && (value == 0 || value == 1), "%d", value);
		CHECK(M(object, 7, INT32 *)(object, &value) == S_OK, "failed");
		CHECK(value == GetSystemMetrics(SM_MAXIMUMTOUCHES), "%d", value);
		object->lpVtbl->Release(object);
	}
}

int main(void)
{
	load();
	if (!pWindowsCreateString || !pRoInitialize)
		return finish("winrt");
	pRoInitialize(1);
	RUN(errors);
	RUN(marshaler);
	RUN(addresses);
	RUN(deferrals);
	RUN(application);
	RUN(reports);
	RUN(input_devices);
	return finish("winrt");
}
