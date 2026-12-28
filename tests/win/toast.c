// SPDX-License-Identifier: LGPL-2.1-or-later
/* Toast notifications of the Windows Runtime.
 *
 *   toast64.exe service    with notifyd.c as the notification service of the desktop
 *   toast64.exe popup      without one: LSW shows them itself
 *   toast64.exe show <xml>...
 *                          shows these for ten seconds and prints what the user does */
#define COBJMACROS
#define INITGUID
#include "wintest.h"
#include <wchar.h>
#include <objbase.h>
#include <roapi.h>
#include <winstring.h>
#define WINDOWS_FOUNDATION_UNIVERSALAPICONTRACT_VERSION 0x130000
#define WIDL_using_Windows_Foundation
#define WIDL_using_Windows_Foundation_Collections
#include <windows.foundation.h>
#define WIDL_using_Windows_Data_Xml_Dom
#include <windows.data.xml.dom.h>
#define WIDL_using_Windows_UI_Notifications
#include <windows.ui.notifications.h>
#include <notificationactivationcallback.h>

#ifndef E_BOUNDS
#define E_BOUNDS ((HRESULT)0x8000000b)
#endif

#define APP L"LSW.Test.Toast"
#define KEY L"Software\\Classes\\AppUserModelId\\" APP

static BOOL service;
static IToastNotificationManagerStatics *manager;
static IToastNotificationFactory *factory;
static IToastNotifier *notifier;
static HANDLE event;

static HSTRING str(const WCHAR *text)
{
	HSTRING ret;

	WindowsCreateString(text, wcslen(text), &ret);
	return ret;
}

static const WCHAR *raw(HSTRING string)
{
	return WindowsGetStringRawBuffer(string, NULL);
}

static void *get_factory(const WCHAR *name, REFIID iid)
{
	void *ret = NULL;
	HSTRING class = str(name);
	HRESULT hr = RoGetActivationFactory(class, iid, &ret);

	CHECK(hr == S_OK, "%ls %#lx", name, hr);
	WindowsDeleteString(class);
	return ret;
}

static IXmlDocument *document(const WCHAR *xml)
{
	HSTRING class = str(L"Windows.Data.Xml.Dom.XmlDocument"), text = str(xml);
	IInspectable *object;
	IXmlDocumentIO *io;
	IXmlDocument *ret;
	HRESULT hr;

	hr = RoActivateInstance(class, &object);
	CHECK(hr == S_OK, "%#lx", hr);
	IInspectable_QueryInterface(object, &IID_IXmlDocumentIO, (void **)&io);
	hr = IXmlDocumentIO_LoadXml(io, text);
	CHECK(hr == S_OK, "%#lx", hr);
	IXmlDocumentIO_Release(io);
	IInspectable_QueryInterface(object, &IID_IXmlDocument, (void **)&ret);
	IInspectable_Release(object);
	WindowsDeleteString(class);
	WindowsDeleteString(text);
	return ret;
}

/* what happened to a notification */

static struct {
	int activated, dismissed, failed, called;
	WCHAR arguments[1000];
	WCHAR input[2000];
	WCHAR other[100];
	ToastDismissalReason reason;
	HRESULT error;
	APTTYPE apartment;
} result;

static void reset(void)
{
	ResetEvent(event);
	memset(&result, 0, sizeof(result));
}

static HRESULT WINAPI handler_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
	*out = iface;
	return S_OK;
}

static ULONG WINAPI handler_AddRef(IUnknown *iface)
{
	return 2;
}

static ULONG WINAPI handler_Release(IUnknown *iface)
{
	return 1;
}

static void get_input(IPropertySet *set, const WCHAR *name, WCHAR *buf, int size)
{
	IMap_HSTRING_IInspectable *map;
	IInspectable *object;
	HSTRING key = str(name), value;
	IPropertyValue *property;

	if (FAILED(IPropertySet_QueryInterface(set, &IID_IMap_HSTRING_IInspectable, (void **)&map)))
		return;
	if (SUCCEEDED(IMap_HSTRING_IInspectable_Lookup(map, key, &object))) {
		IInspectable_QueryInterface(object, &IID_IPropertyValue, (void **)&property);
		if (SUCCEEDED(IPropertyValue_GetString(property, &value))) {
			lstrcpynW(buf, raw(value), size);
			WindowsDeleteString(value);
		}
		IPropertyValue_Release(property);
		IInspectable_Release(object);
	}
	IMap_HSTRING_IInspectable_Release(map);
	WindowsDeleteString(key);
}

static HRESULT WINAPI on_activated(IUnknown *iface, IToastNotification *sender, IInspectable *object)
{
	IToastActivatedEventArgs2 *args2;
	APTTYPEQUALIFIER qualifier;
	IToastActivatedEventArgs *args;
	IPropertySet *input = NULL;
	HSTRING text;

	CoGetApartmentType(&result.apartment, &qualifier);
	CHECK(IInspectable_QueryInterface(object, &IID_IToastActivatedEventArgs, (void **)&args) == S_OK, "");
	CHECK(IToastActivatedEventArgs_get_Arguments(args, &text) == S_OK, "");
	lstrcpynW(result.arguments, raw(text), 1000);
	WindowsDeleteString(text);
	CHECK(IToastActivatedEventArgs_QueryInterface(args, &IID_IToastActivatedEventArgs2, (void **)&args2) == S_OK, "");
	CHECK(IToastActivatedEventArgs2_get_UserInput(args2, &input) == S_OK && input, "");
	if (input) {
		CHECK(IPropertySet_GetRuntimeClassName(input, &text) == S_OK, "");
		CHECK(!wcscmp(raw(text), L"Windows.Foundation.Collections.ValueSet"), "%ls", raw(text));
		WindowsDeleteString(text);
		get_input(input, L"answer", result.input, 2000);
		get_input(input, L"when", result.other, 100);
		IPropertySet_Release(input);
	}
	IToastActivatedEventArgs2_Release(args2);
	IToastActivatedEventArgs_Release(args);
	result.activated++;
	SetEvent(event);
	return S_OK;
}

static HRESULT WINAPI on_dismissed(IUnknown *iface, IToastNotification *sender, IToastDismissedEventArgs *args)
{
	CHECK(IToastDismissedEventArgs_get_Reason(args, &result.reason) == S_OK, "");
	result.dismissed++;
	SetEvent(event);
	return S_OK;
}

static HRESULT WINAPI on_failed(IUnknown *iface, IToastNotification *sender, IToastFailedEventArgs *args)
{
	CHECK(IToastFailedEventArgs_get_ErrorCode(args, &result.error) == S_OK, "");
	result.failed++;
	SetEvent(event);
	return S_OK;
}

static void *activated_vtbl[] = { handler_QueryInterface, handler_AddRef, handler_Release, on_activated };
static void *dismissed_vtbl[] = { handler_QueryInterface, handler_AddRef, handler_Release, on_dismissed };
static void *failed_vtbl[] = { handler_QueryInterface, handler_AddRef, handler_Release, on_failed };
static struct { void *vtbl; } activated = { activated_vtbl }, dismissed = { dismissed_vtbl }, failed = { failed_vtbl };

static IToastNotification *create(const WCHAR *xml, const WCHAR *tag, const WCHAR *group, BOOL handlers)
{
	IXmlDocument *doc = document(xml);
	IToastNotification *ret = NULL;
	IToastNotification2 *ret2;
	EventRegistrationToken token;
	HSTRING string;
	HRESULT hr;

	hr = IToastNotificationFactory_CreateToastNotification(factory, doc, &ret);
	CHECK(hr == S_OK, "%#lx", hr);
	IXmlDocument_Release(doc);
	IToastNotification_QueryInterface(ret, &IID_IToastNotification2, (void **)&ret2);
	if (tag) {
		IToastNotification2_put_Tag(ret2, (string = str(tag)));
		WindowsDeleteString(string);
	}
	if (group) {
		IToastNotification2_put_Group(ret2, (string = str(group)));
		WindowsDeleteString(string);
	}
	IToastNotification2_Release(ret2);
	IToastNotification_add_Dismissed(ret, (void *)&dismissed, &token);
	IToastNotification_add_Failed(ret, (void *)&failed, &token);
	if (handlers) {
		hr = IToastNotification_add_Activated(ret, (void *)&activated, &token);
		CHECK(hr == S_OK && token.value, "%#lx", hr);
	}
	return ret;
}

static void show(IToastNotification *toast)
{
	HRESULT hr;

	reset();
	hr = IToastNotifier_Show(notifier, toast);
	CHECK(hr == S_OK, "%#lx", hr);
}

static BOOL happens(void)
{
	BOOL ret = !WaitForSingleObject(event, 10000);

	Sleep(100);
	return ret;
}

/* windows of our own */

static HWND find_popup(const WCHAR *title)
{
	int i;

	for (i = 0; i < 100; i++) {
		HWND hwnd = FindWindowW(L"WineToastPopup", title);

		if (hwnd && IsWindowVisible(hwnd))
			return hwnd;
		Sleep(100);
	}
	CHECK(0, "no window %ls", title);
	return NULL;
}

enum { CLICK_BODY = -1, CLICK_CLOSE = -2 };

static void click(const WCHAR *title, int button, int buttons)
{
	HWND hwnd = find_popup(title);
	int x, y;
	RECT r;

	GetClientRect(hwnd, &r);
	if (button == CLICK_BODY) {
		x = r.right / 2;
		y = 40;
	} else if (button == CLICK_CLOSE) {
		x = r.right - 20;
		y = 20;
	} else {
		x = 12 + (r.right - 24) * (2 * button + 1) / (2 * buttons);
		y = r.bottom - 24;
	}
	PostMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(x, y));
	PostMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
	PostMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
}

static void test_template(void)
{
	static const int texts[] = { 1, 2, 2, 3 };
	int type;

	for (type = 0; type < 8; type++) {
		IXmlDocument *doc;
		IXmlNodeList *list;
		UINT32 count;
		HSTRING name;
		HRESULT hr;

		hr = IToastNotificationManagerStatics_GetTemplateContent(manager, type, &doc);
		CHECK(hr == S_OK, "%#lx", hr);
		IXmlDocument_GetElementsByTagName(doc, (name = str(L"text")), &list);
		WindowsDeleteString(name);
		IXmlNodeList_get_Length(list, &count);
		CHECK(count == texts[type % 4], "%d: %u", type, count);
		IXmlNodeList_Release(list);
		IXmlDocument_GetElementsByTagName(doc, (name = str(L"image")), &list);
		WindowsDeleteString(name);
		IXmlNodeList_get_Length(list, &count);
		CHECK(count == (type < 4), "%d: %u", type, count);
		IXmlNodeList_Release(list);
		IXmlDocument_Release(doc);
	}
}

static void test_properties(void)
{
	WCHAR text[70];
	IToastNotification *toast = create(L"<toast/>", L"tag", L"group", FALSE);
	IToastNotification4 *toast4;
	IToastNotification2 *toast2;
	NotificationSetting setting = 77;
	INotificationData *data;
	IXmlDocument *doc;
	HSTRING string;
	boolean value;
	HRESULT hr;

	IToastNotification_QueryInterface(toast, &IID_IToastNotification2, (void **)&toast2);
	IToastNotification2_get_Tag(toast2, &string);
	CHECK(!wcscmp(raw(string), L"tag"), "%ls", raw(string));
	WindowsDeleteString(string);
	IToastNotification2_get_Group(toast2, &string);
	CHECK(!wcscmp(raw(string), L"group"), "%ls", raw(string));
	WindowsDeleteString(string);
	wmemset(text, 'a', 65);
	text[65] = 0;
	hr = IToastNotification2_put_Tag(toast2, (string = str(text)));
	CHECK(FAILED(hr), "%#lx", hr);
	WindowsDeleteString(string);
	IToastNotification2_get_SuppressPopup(toast2, &value);
	CHECK(!value, "");
	IToastNotification2_Release(toast2);

	IToastNotification_QueryInterface(toast, &IID_IToastNotification4, (void **)&toast4);
	CHECK(IToastNotification4_get_Data(toast4, &data) == S_OK && !data, "");
	IToastNotification4_Release(toast4);
	CHECK(IToastNotification_get_Content(toast, &doc) == S_OK && doc, "");
	IXmlDocument_Release(doc);
	IToastNotification_GetRuntimeClassName(toast, &string);
	CHECK(!wcscmp(raw(string), L"Windows.UI.Notifications.ToastNotification"), "%ls", raw(string));
	WindowsDeleteString(string);
	IToastNotification_Release(toast);

	toast = (void *)1;
	hr = IToastNotificationFactory_CreateToastNotification(factory, NULL, &toast);
	CHECK(FAILED(hr), "%#lx", hr);
	CHECK(IToastNotifier_get_Setting(notifier, &setting) == S_OK && setting == NotificationSetting_Enabled, "%d", setting);
}

#define ACTIONS L"<actions><input id='answer' type='text' placeHolderContent='Write &amp; send' defaultInput='nothing'/>" \
	L"<input id='when' type='selection'><selection id='15' content='In 15 minutes'/><selection id='60' content='In an hour'/></input>" \
	L"<action content='Send' arguments='send' hint-inputId='answer'/><action content='Two' arguments='two=2' activationType='background'/>" \
	L"<action activationType='system' arguments='dismiss' content=''/></actions>"
#define BUTTONS L"<actions><action content='One' arguments='1st'/><action content='Two' arguments='two=2' activationType='background'/>" \
	L"<action activationType='system' arguments='dismiss' content=''/></actions>"
#define TOAST(title, more) L"<toast launch='the launch'><visual><binding template='ToastGeneric'><text>" title L"</text><text>Some text</text>" \
	L"</binding></visual>" more L"</toast>"

static void test_events(void)
{
	IToastNotification *toast;

	/* a click on the notification itself */
	show(toast = create(TOAST(L"click", L""), NULL, NULL, TRUE));
	if (!service)
		click(L"click", CLICK_BODY, 0);
	CHECK(happens() && result.activated == 1 && !result.dismissed && !result.failed, "%d %d %d %#lx", result.activated,
	      result.dismissed, result.failed, result.error);
	CHECK(!wcscmp(result.arguments, L"the launch"), "%ls", result.arguments);
	CHECK(result.apartment == APTTYPE_MTA, "%d", result.apartment);

	/* and once more */
	show(toast);
	if (!service)
		click(L"click", CLICK_BODY, 0);
	CHECK(happens() && result.activated == 1, "%d", result.activated);
	IToastNotification_Release(toast);

	/* buttons */
	show(toast = create(TOAST(L"button 1", BUTTONS), NULL, NULL, TRUE));
	if (!service)
		click(L"button 1", 1, 3);
	CHECK(happens() && result.activated == 1 && !result.dismissed, "%d %d", result.activated, result.dismissed);
	CHECK(!wcscmp(result.arguments, L"two=2"), "%ls", result.arguments);
	IToastNotification_Release(toast);
	show(toast = create(TOAST(L"button 2", BUTTONS), NULL, NULL, TRUE));
	if (!service)
		click(L"button 2", 2, 3);
	CHECK(happens() && !result.activated && result.dismissed == 1, "%d %d", result.activated, result.dismissed);
	CHECK(result.reason == ToastDismissalReason_UserCanceled, "%d", result.reason);
	IToastNotification_Release(toast);

	/* the user closes it */
	show(toast = create(TOAST(L"dismiss", L""), NULL, NULL, TRUE));
	if (!service)
		click(L"dismiss", CLICK_CLOSE, 0);
	CHECK(happens() && !result.activated && result.dismissed == 1, "%d %d", result.activated, result.dismissed);
	CHECK(result.reason == ToastDismissalReason_UserCanceled, "%d", result.reason);
	IToastNotification_Release(toast);

	/* nobody cares */
	show(toast = create(TOAST(L"expire", L""), NULL, NULL, TRUE));
	CHECK(happens() && !result.activated && result.dismissed == 1, "%d %d", result.activated, result.dismissed);
	CHECK(result.reason == ToastDismissalReason_TimedOut, "%d", result.reason);
	IToastNotification_Release(toast);

	/* the program closes it */
	show(toast = create(TOAST(L"stay", L""), NULL, NULL, TRUE));
	Sleep(500);
	CHECK(!result.activated && !result.dismissed && !result.failed, "%d %d %d", result.activated, result.dismissed, result.failed);
	CHECK(IToastNotifier_Hide(notifier, toast) == S_OK, "");
	CHECK(happens() && !result.activated && result.dismissed == 1, "%d %d", result.activated, result.dismissed);
	CHECK(result.reason == ToastDismissalReason_ApplicationHidden, "%d", result.reason);
	IToastNotification_Release(toast);
}

static void test_input(void)
{
	IToastNotification *toast;
	HWND hwnd, edit;
	int i;

	show(toast = create(TOAST(L"reply h\u00e4llo &amp; &lt;you&gt;", ACTIONS), NULL, NULL, TRUE));
	if (!service) {
		hwnd = find_popup(L"reply h\u00e4llo & <you>");
		edit = FindWindowExW(hwnd, NULL, L"Edit", NULL);
		CHECK(!!edit, "no field");
		SendMessageW(edit, EM_SETSEL, 0, -1);
		for (i = 0; i < 13; i++)
			PostMessageW(edit, WM_CHAR, L"h\u00e4llo & <you>"[i], 0);
		PostMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
	}
	CHECK(happens() && result.activated == 1, "%d", result.activated);
	CHECK(!wcscmp(result.arguments, L"send"), "%ls", result.arguments);
	CHECK(!wcscmp(result.input, L"h\u00e4llo & <you>"), "%ls", result.input);
	CHECK(!wcscmp(result.other, L"15"), "%ls", result.other);
	IToastNotification_Release(toast);

	/* without an answer the program gets what it wrote into the field */
	show(toast = create(TOAST(L"button 1", ACTIONS), NULL, NULL, TRUE));
	if (!service)
		click(L"button 1", 1, 3);
	CHECK(happens() && result.activated == 1, "%d", result.activated);
	CHECK(!wcscmp(result.input, L"nothing"), "%ls", result.input);
	IToastNotification_Release(toast);
}

/* what the notification service gets */
static void test_service(void)
{
	IToastNotification *toast;
	const WCHAR *want;

	show(toast = create(TOAST(L"echo", ACTIONS), NULL, NULL, TRUE));
	CHECK(happens() && result.activated == 1, "%d", result.activated);
	want = L"LSW toasts|new|Some text|actions,default,,inline-reply,Send,1,Two,2,Dismiss|x-kde-reply-placeholder-text=Write & send|timeout=7000";
	CHECK(!wcscmp(result.input, want), "%ls", result.input);
	IToastNotification_Release(toast);

	show(toast = create(L"<toast duration='long' scenario='urgent'><visual><binding template='ToastGeneric'><text>echo</text>"
			    L"<text>&lt;b&gt; &amp; c</text><text placement='attribution'>via test</text>"
			    L"<progress title='Copy' value='0.255' status='Busy'/></binding></visual><audio silent='true'/>"
			    L"<actions><input id='answer' type='text'/></actions></toast>", NULL, NULL, TRUE));
	CHECK(happens() && result.activated == 1, "%d", result.activated);
	want = L"LSW toasts|new|&lt;b&gt; &amp; c\nCopy\n26%\nBusy\nvia test|actions,default,|urgency=2|suppress-sound=1|value=26|timeout=25000";
	CHECK(!wcscmp(result.input, want), "%ls", result.input);
	IToastNotification_Release(toast);
}

static UINT32 history_count(IToastNotificationHistory2 *history)
{
	IVectorView_ToastNotification *list = NULL;
	UINT32 count = ~0u;
	HSTRING app = str(APP);
	HRESULT hr;

	hr = IToastNotificationHistory2_GetHistoryWithId(history, app, &list);
	CHECK(hr == S_OK, "%#lx", hr);
	if (list) {
		IVectorView_ToastNotification_get_Size(list, &count);
		IVectorView_ToastNotification_Release(list);
	}
	WindowsDeleteString(app);
	return count;
}

static void test_history(void)
{
	IToastNotificationManagerStatics2 *manager2;
	IToastNotificationHistory2 *history2;
	IToastNotificationHistory *history;
	IToastNotification *a, *b, *c, *d;
	HSTRING app = str(APP), tag = str(L"b"), group = str(L"g");
	HRESULT hr;

	IToastNotificationManagerStatics_QueryInterface(manager, &IID_IToastNotificationManagerStatics2, (void **)&manager2);
	hr = IToastNotificationManagerStatics2_get_History(manager2, &history);
	CHECK(hr == S_OK, "%#lx", hr);
	IToastNotificationManagerStatics2_Release(manager2);
	IToastNotificationHistory_QueryInterface(history, &IID_IToastNotificationHistory2, (void **)&history2);

	CHECK(history_count(history2) == 0, "%u", history_count(history2));
	show(a = create(TOAST(L"a", L""), L"a", L"g", TRUE));
	show(b = create(TOAST(L"b", L""), L"b", L"g", TRUE));
	show(c = create(TOAST(L"c", L""), L"b", L"h", TRUE));
	CHECK(history_count(history2) == 3, "%u", history_count(history2));

	/* one with the same names takes the place of the old one; the program hears nothing of that */
	show(d = create(TOAST(L"d", L""), L"b", L"h", TRUE));
	Sleep(500);
	CHECK(history_count(history2) == 3, "%u", history_count(history2));
	CHECK(!result.dismissed && !result.activated && !result.failed, "%d %d %d", result.dismissed, result.activated, result.failed);

	hr = IToastNotificationHistory_RemoveGroupedTagWithId(history, tag, group, app);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(happens() && result.dismissed == 1, "%d", result.dismissed);
	CHECK(history_count(history2) == 2, "%u", history_count(history2));
	hr = IToastNotificationHistory_RemoveGroupWithId(history, group, app);
	CHECK(hr == S_OK, "%#lx", hr);
	Sleep(500);
	CHECK(history_count(history2) == 1, "%u", history_count(history2));
	hr = IToastNotificationHistory_ClearWithId(history, app);
	CHECK(hr == S_OK, "%#lx", hr);
	Sleep(500);
	CHECK(history_count(history2) == 0, "%u", history_count(history2));
	CHECK(result.dismissed == 3, "%d", result.dismissed);

	IToastNotification_Release(a);
	IToastNotification_Release(b);
	IToastNotification_Release(c);
	IToastNotification_Release(d);
	IToastNotificationHistory2_Release(history2);
	IToastNotificationHistory_Release(history);
	WindowsDeleteString(app);
	WindowsDeleteString(tag);
	WindowsDeleteString(group);
}

static void set_value(INotificationData *data, const WCHAR *name, const WCHAR *text)
{
	HSTRING key = str(name), value = str(text);
	IMap_HSTRING_HSTRING *map;
	boolean replaced;

	INotificationData_get_Values(data, &map);
	CHECK(IMap_HSTRING_HSTRING_Insert(map, key, value, &replaced) == S_OK, "");
	IMap_HSTRING_HSTRING_Release(map);
	WindowsDeleteString(key);
	WindowsDeleteString(value);
}

static INotificationData *create_data(void)
{
	HSTRING class = str(L"Windows.UI.Notifications.NotificationData");
	INotificationData *data = NULL;
	IInspectable *object;

	CHECK(RoActivateInstance(class, &object) == S_OK, "");
	IInspectable_QueryInterface(object, &IID_INotificationData, (void **)&data);
	IInspectable_Release(object);
	WindowsDeleteString(class);
	return data;
}

static void test_data(void)
{
	IIterable_IKeyValuePair_HSTRING_HSTRING *iterable;
	HSTRING tag = str(L"data"), other = str(L"other"), group = str(L"");
	NotificationUpdateResult update;
	IMapView_HSTRING_HSTRING *view;
	IToastNotification4 *toast4;
	IMap_HSTRING_HSTRING *map;
	INotificationData *data;
	IToastNotifier2 *notifier2;
	IToastNotification *toast;
	boolean found;
	UINT32 count;
	HRESULT hr;

	data = create_data();
	set_value(data, L"name", L"The file");
	set_value(data, L"part", L"0.5");
	set_value(data, L"part", L"0.1");
	INotificationData_get_Values(data, &map);
	IMap_HSTRING_HSTRING_get_Size(map, &count);
	CHECK(count == 2, "%u", count);
	CHECK(IMap_HSTRING_HSTRING_HasKey(map, tag, &found) == S_OK && !found, "");
	CHECK(IMap_HSTRING_HSTRING_Remove(map, tag) == E_BOUNDS, "");
	CHECK(IMap_HSTRING_HSTRING_GetView(map, &view) == S_OK, "");
	IMapView_HSTRING_HSTRING_get_Size(view, &count);
	CHECK(count == 2, "%u", count);
	IMapView_HSTRING_HSTRING_Release(view);
	CHECK(IMap_HSTRING_HSTRING_QueryInterface(map, &IID_IIterable_IKeyValuePair_HSTRING_HSTRING, (void **)&iterable) == S_OK, "");
	IIterable_IKeyValuePair_HSTRING_HSTRING_Release(iterable);
	IMap_HSTRING_HSTRING_Release(map);

	IToastNotifier_QueryInterface(notifier, &IID_IToastNotifier2, (void **)&notifier2);
	hr = IToastNotifier2_UpdateWithTag(notifier2, data, other, &update);
	CHECK(hr == S_OK && update == NotificationUpdateResult_NotificationNotFound, "%#lx %d", hr, update);

	toast = create(L"<toast><visual><binding template='ToastGeneric'><text>{name}</text><progress value='{part}' status='{state}'/>"
		       L"</binding></visual><actions><input id='answer' type='text'/></actions></toast>", L"data", NULL, TRUE);
	IToastNotification_QueryInterface(toast, &IID_IToastNotification4, (void **)&toast4);
	IToastNotification4_put_Data(toast4, data);
	IToastNotification4_Release(toast4);
	INotificationData_Release(data);
	show(toast);
	Sleep(500);
	CHECK(!result.dismissed && !result.activated && !result.failed, "%d %d %d", result.dismissed, result.activated, result.failed);

	data = create_data();
	if (service)
		set_value(data, L"name", L"echo");
	set_value(data, L"part", L"0.75");
	set_value(data, L"state", L"Nearly there");
	hr = IToastNotifier2_UpdateWithTagAndGroup(notifier2, data, tag, group, &update);
	CHECK(hr == S_OK && update == NotificationUpdateResult_Succeeded, "%#lx %d", hr, update);
	if (service) {
		CHECK(happens() && result.activated == 1, "%d", result.activated);
		CHECK(!wcscmp(result.input, L"LSW toasts|replaces|75%\nNearly there|actions,default,|value=75|timeout=7000"), "%ls", result.input);
	} else {
		find_popup(L"The file");
		IToastNotifier_Hide(notifier, toast);
		CHECK(happens() && result.dismissed == 1, "%d", result.dismissed);
	}
	INotificationData_Release(data);
	IToastNotification_Release(toast);
	IToastNotifier2_Release(notifier2);
	WindowsDeleteString(tag);
	WindowsDeleteString(other);
	WindowsDeleteString(group);
}

/* the COM server of a program */

static const GUID CLSID_Activator = { 0x5d2a2ed1, 0x6a3f, 0x4a0e, { 0x9c, 0x2f, 0x4c, 0x53, 0x57, 0x74, 0x6f, 0x31 } };

static HRESULT WINAPI callback_QueryInterface(INotificationActivationCallback *iface, REFIID iid, void **out)
{
	if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_INotificationActivationCallback)) {
		*out = NULL;
		return E_NOINTERFACE;
	}
	*out = iface;
	return S_OK;
}

static ULONG WINAPI callback_AddRef(INotificationActivationCallback *iface)
{
	return 2;
}

static ULONG WINAPI callback_Release(INotificationActivationCallback *iface)
{
	return 1;
}

static HRESULT WINAPI callback_Activate(INotificationActivationCallback *iface, LPCWSTR app, LPCWSTR args,
					const NOTIFICATION_USER_INPUT_DATA *data, ULONG count)
{
	CHECK(!wcscmp(app, APP), "%ls", app);
	lstrcpynW(result.arguments, args, 1000);
	CHECK(count == 2, "%lu", count);
	if (count == 2) {
		CHECK(!wcscmp(data[0].Key, L"answer") && !wcscmp(data[0].Value, L"nothing"), "%ls %ls", data[0].Key, data[0].Value);
		CHECK(!wcscmp(data[1].Key, L"when") && !wcscmp(data[1].Value, L"15"), "%ls %ls", data[1].Key, data[1].Value);
	}
	result.called++;
	SetEvent(event);
	return S_OK;
}

static const INotificationActivationCallbackVtbl callback_vtbl =
{
	callback_QueryInterface, callback_AddRef, callback_Release, callback_Activate
};
static INotificationActivationCallback callback = { (void *)&callback_vtbl };

static HRESULT WINAPI class_QueryInterface(IClassFactory *iface, REFIID iid, void **out)
{
	if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_IClassFactory)) {
		*out = NULL;
		return E_NOINTERFACE;
	}
	*out = iface;
	return S_OK;
}

static ULONG WINAPI class_AddRef(IClassFactory *iface)
{
	return 2;
}

static ULONG WINAPI class_Release(IClassFactory *iface)
{
	return 1;
}

static HRESULT WINAPI class_CreateInstance(IClassFactory *iface, IUnknown *outer, REFIID iid, void **out)
{
	return INotificationActivationCallback_QueryInterface(&callback, iid, out);
}

static HRESULT WINAPI class_LockServer(IClassFactory *iface, BOOL lock)
{
	return S_OK;
}

static const IClassFactoryVtbl class_vtbl =
{
	class_QueryInterface, class_AddRef, class_Release, class_CreateInstance, class_LockServer
};
static IClassFactory class = { (void *)&class_vtbl };

static void test_activator(void)
{
	IToastNotification *toast;
	DWORD cookie;
	HRESULT hr;

	hr = CoRegisterClassObject(&CLSID_Activator, (IUnknown *)&class, CLSCTX_LOCAL_SERVER, REGCLS_MULTIPLEUSE, &cookie);
	CHECK(hr == S_OK, "%#lx", hr);
	show(toast = create(TOAST(L"button 1", ACTIONS), NULL, NULL, FALSE));
	if (!service)
		click(L"button 1", 1, 3);
	CHECK(happens() && result.called == 1 && !result.activated, "%d %d", result.called, result.activated);
	CHECK(!wcscmp(result.arguments, L"two=2"), "%ls", result.arguments);
	IToastNotification_Release(toast);
	CoRevokeClassObject(cookie);
}

static void test_schedule(void)
{
	IScheduledToastNotificationFactory *scheduled_factory = get_factory(L"Windows.UI.Notifications.ScheduledToastNotification",
									     &IID_IScheduledToastNotificationFactory);
	IVectorView_ScheduledToastNotification *list;
	IScheduledToastNotification *a, *b;
	IXmlDocument *doc = document(TOAST(L"later", L""));
	IToastNotificationManagerStatics2 *manager2;
	IToastNotificationHistory2 *history2;
	IToastNotificationHistory *history;
	HSTRING app = str(APP);
	ULARGE_INTEGER now;
	DateTime when;
	UINT32 count;
	FILETIME ft;
	HRESULT hr;
	int i;

	GetSystemTimeAsFileTime(&ft);
	now.LowPart = ft.dwLowDateTime;
	now.HighPart = ft.dwHighDateTime;
	when.UniversalTime = now.QuadPart + 15000000;
	hr = IScheduledToastNotificationFactory_CreateScheduledToastNotification(scheduled_factory, doc, when, &a);
	CHECK(hr == S_OK, "%#lx", hr);
	when.UniversalTime = now.QuadPart + 6000000000ll;
	hr = IScheduledToastNotificationFactory_CreateScheduledToastNotification(scheduled_factory, doc, when, &b);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK((hr = IToastNotifier_AddToSchedule(notifier, a)) == S_OK, "%#lx", hr);
	CHECK((hr = IToastNotifier_AddToSchedule(notifier, b)) == S_OK, "%#lx", hr);
	CHECK((hr = IToastNotifier_GetScheduledToastNotifications(notifier, &list)) == S_OK, "%#lx", hr);
	IVectorView_ScheduledToastNotification_get_Size(list, &count);
	CHECK(count == 2, "%u", count);
	IVectorView_ScheduledToastNotification_Release(list);
	CHECK((hr = IToastNotifier_RemoveFromSchedule(notifier, b)) == S_OK, "%#lx", hr);
	CHECK(FAILED(hr = IToastNotifier_RemoveFromSchedule(notifier, b)), "%#lx", hr);

	IToastNotificationManagerStatics_QueryInterface(manager, &IID_IToastNotificationManagerStatics2, (void **)&manager2);
	IToastNotificationManagerStatics2_get_History(manager2, &history);
	IToastNotificationManagerStatics2_Release(manager2);
	IToastNotificationHistory_QueryInterface(history, &IID_IToastNotificationHistory2, (void **)&history2);
	CHECK(history_count(history2) == 0, "shown too early");
	for (i = 0; i < 100 && !history_count(history2); i++)
		Sleep(100);
	CHECK(history_count(history2) == 1, "not shown");
	if (!service)
		find_popup(L"later");
	CHECK((hr = IToastNotifier_GetScheduledToastNotifications(notifier, &list)) == S_OK, "%#lx", hr);
	IVectorView_ScheduledToastNotification_get_Size(list, &count);
	CHECK(count == 0, "%u", count);
	IVectorView_ScheduledToastNotification_Release(list);
	IToastNotificationHistory_ClearWithId(history, app);

	/* the time has passed */
	when.UniversalTime = now.QuadPart;
	IScheduledToastNotification_Release(b);
	IScheduledToastNotificationFactory_CreateScheduledToastNotification(scheduled_factory, doc, when, &b);
	CHECK(FAILED(hr = IToastNotifier_AddToSchedule(notifier, b)), "%#lx", hr);

	IScheduledToastNotification_Release(a);
	IScheduledToastNotification_Release(b);
	IToastNotificationHistory2_Release(history2);
	IToastNotificationHistory_Release(history);
	IScheduledToastNotificationFactory_Release(scheduled_factory);
	IXmlDocument_Release(doc);
	WindowsDeleteString(app);
}

static void show_all(void)
{
	IToastNotification *toasts[10];
	int count, i;
	WCHAR **args = CommandLineToArgvW(GetCommandLineW(), &count);

	count = count > 12 ? 10 : count - 2;
	for (i = 0; i < count; i++)
		IToastNotifier_Show(notifier, (toasts[i] = create(args[i + 2], NULL, NULL, TRUE)));
	for (i = 0; i < 100; i++) {
		if (WaitForSingleObject(event, 100))
			continue;
		if (result.activated)
			printf("activated: %ls, answer %ls, when %ls\n", result.arguments, result.input, result.other);
		if (result.dismissed)
			printf("dismissed: %d\n", result.reason);
		if (result.failed)
			printf("failed: %#lx\n", result.error);
		fflush(stdout);
		reset();
	}
	for (i = 0; i < count; i++)
		IToastNotification_Release(toasts[i]);
}

int main(int argc, char **argv)
{
	static const WCHAR name[] = L"LSW toasts";
	WCHAR clsid[40];
	HSTRING app;
	HRESULT hr;

	service = argc > 1 && !strcmp(argv[1], "service");
	event = CreateEventW(NULL, TRUE, FALSE, NULL);
	RoInitialize(RO_INIT_MULTITHREADED);
	StringFromGUID2(&CLSID_Activator, clsid, 40);
	RegSetKeyValueW(HKEY_CURRENT_USER, KEY, L"DisplayName", REG_SZ, name, sizeof(name));
	RegSetKeyValueW(HKEY_CURRENT_USER, KEY, L"CustomActivator", REG_SZ, clsid, (wcslen(clsid) + 1) * 2);

	manager = get_factory(L"Windows.UI.Notifications.ToastNotificationManager", &IID_IToastNotificationManagerStatics);
	factory = get_factory(L"Windows.UI.Notifications.ToastNotification", &IID_IToastNotificationFactory);
	if (!manager || !factory)
		return finish("toast");
	hr = IToastNotificationManagerStatics_CreateToastNotifier(manager, &notifier);
	CHECK(FAILED(hr), "%#lx", hr);
	hr = IToastNotificationManagerStatics_CreateToastNotifierWithId(manager, (app = str(APP)), &notifier);
	CHECK(hr == S_OK, "%#lx", hr);
	WindowsDeleteString(app);

	if (argc > 1 && !strcmp(argv[1], "show")) {
		show_all();
		return failures;
	}

	RUN(test_template);
	RUN(test_properties);
	RUN(test_events);
	RUN(test_input);
	if (service)
		RUN(test_service);
	RUN(test_history);
	RUN(test_data);
	RUN(test_activator);
	RUN(test_schedule);

	IToastNotifier_Release(notifier);
	RegDeleteTreeW(HKEY_CURRENT_USER, KEY);
	return finish("toast");
}
