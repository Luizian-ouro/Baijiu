// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * The notify object of a network component, for netconfig.c: a DLL that is told
 * what happens to the component and to others, and passes it on to the program.
 */
#define COBJMACROS
#include <windows.h>
#include <stdio.h>
#include <initguid.h>
#include <netcfgx.h>
#include <netcfgn.h>
#include "testnotify.h"

static LONG objects;
static INetCfgComponent *own;
static HRESULT (*report)(const char *text);	/* in the program */
static void (*reconfigure)(INetCfgPnpReconfigCallback *callback);

static HRESULT tell(const char *format, ...)
{
	char text[600];
	va_list args;

	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	return report ? report(text) : S_OK;
}

static INetCfgComponentControl control;
static INetCfgComponentSetup setup;
static INetCfgComponentNotifyBinding notify_binding;
static INetCfgComponentNotifyGlobal notify_global;
static INetCfgComponentPropertyUi property_ui;

static HRESULT query(REFIID iid, void **ret)
{
	if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_INetCfgComponentControl))
		*ret = &control;
	else if (IsEqualGUID(iid, &IID_INetCfgComponentSetup))
		*ret = &setup;
	else if (IsEqualGUID(iid, &IID_INetCfgComponentNotifyBinding))
		*ret = &notify_binding;
	else if (IsEqualGUID(iid, &IID_INetCfgComponentNotifyGlobal))
		*ret = &notify_global;
	else if (IsEqualGUID(iid, &IID_INetCfgComponentPropertyUi))
		*ret = &property_ui;
	else {
		*ret = NULL;
		return E_NOINTERFACE;
	}
	InterlockedIncrement(&objects);
	return S_OK;
}

static ULONG release(void)
{
	ULONG ref = InterlockedDecrement(&objects);

	if (!ref) {
		if (own)
			INetCfgComponent_Release(own);
		own = NULL;
		tell("gone");
	}
	return ref;
}

/* there is only one object, so all interfaces share these */
#define UNKNOWN(type) \
static HRESULT WINAPI type##_query(type *iface, REFIID iid, void **ret) { return query(iid, ret); } \
static ULONG WINAPI type##_addref(type *iface) { return InterlockedIncrement(&objects); } \
static ULONG WINAPI type##_release(type *iface) { return release(); }

UNKNOWN(INetCfgComponentControl)
UNKNOWN(INetCfgComponentSetup)
UNKNOWN(INetCfgComponentNotifyBinding)
UNKNOWN(INetCfgComponentNotifyGlobal)
UNKNOWN(INetCfgComponentPropertyUi)

/* --- INetCfgComponentControl --- */

static HRESULT WINAPI control_Initialize(INetCfgComponentControl *iface, INetCfgComponent *component, INetCfg *config,
					 WINBOOL installing)
{
	WCHAR *id = NULL;

	INetCfgComponent_GetId(component, &id);
	tell("Initialize %ls %d", id, installing);
	CoTaskMemFree(id);
	own = component;
	INetCfgComponent_AddRef(own);
	return S_OK;
}

static HRESULT WINAPI control_ApplyRegistryChanges(INetCfgComponentControl *iface)
{
	return tell("ApplyRegistryChanges");
}

static HRESULT WINAPI control_ApplyPnpChanges(INetCfgComponentControl *iface, INetCfgPnpReconfigCallback *callback)
{
	HRESULT hr = tell("ApplyPnpChanges %s", callback ? "callback" : "nothing");

	if (callback && reconfigure)
		reconfigure(callback);
	return hr;
}

static HRESULT WINAPI control_CancelChanges(INetCfgComponentControl *iface)
{
	return tell("CancelChanges");
}

static INetCfgComponentControlVtbl control_vtbl = {
	INetCfgComponentControl_query, INetCfgComponentControl_addref, INetCfgComponentControl_release,
	control_Initialize, control_ApplyRegistryChanges, control_ApplyPnpChanges, control_CancelChanges,
};

/* --- INetCfgComponentSetup --- */

static HRESULT WINAPI setup_Install(INetCfgComponentSetup *iface, DWORD flags)
{
	return tell("Install %lx", flags);
}

static HRESULT WINAPI setup_Upgrade(INetCfgComponentSetup *iface, DWORD flags, DWORD build)
{
	return tell("Upgrade %lx %lu", flags, build);
}

static HRESULT WINAPI setup_ReadAnswerFile(INetCfgComponentSetup *iface, LPCWSTR file, LPCWSTR section)
{
	return tell("ReadAnswerFile %ls %ls", file, section);
}

static HRESULT WINAPI setup_Removing(INetCfgComponentSetup *iface)
{
	return tell("Removing");
}

static INetCfgComponentSetupVtbl setup_vtbl = {
	INetCfgComponentSetup_query, INetCfgComponentSetup_addref, INetCfgComponentSetup_release,
	setup_Install, setup_Upgrade, setup_ReadAnswerFile, setup_Removing,
};

/* --- bindings --- */

static HRESULT tell_path(const char *what, DWORD change, INetCfgBindingPath *path)
{
	WCHAR *token = NULL;
	HRESULT hr;

	INetCfgBindingPath_GetPathToken(path, &token);
	hr = tell("%s %lx %ls", what, change, token);
	CoTaskMemFree(token);
	return hr;
}

static HRESULT WINAPI binding_QueryBindingPath(INetCfgComponentNotifyBinding *iface, DWORD change, INetCfgBindingPath *path)
{
	return tell_path("QueryBindingPath", change, path);
}

static HRESULT WINAPI binding_NotifyBindingPath(INetCfgComponentNotifyBinding *iface, DWORD change, INetCfgBindingPath *path)
{
	return tell_path("NotifyBindingPath", change, path);
}

static INetCfgComponentNotifyBindingVtbl notify_binding_vtbl = {
	INetCfgComponentNotifyBinding_query, INetCfgComponentNotifyBinding_addref, INetCfgComponentNotifyBinding_release,
	binding_QueryBindingPath, binding_NotifyBindingPath,
};

static HRESULT WINAPI global_GetSupportedNotifications(INetCfgComponentNotifyGlobal *iface, DWORD *flags)
{
	*flags = NCN_NETSERVICE | NCN_BINDING_PATH;
	return S_OK;
}

static HRESULT WINAPI global_SysQueryBindingPath(INetCfgComponentNotifyGlobal *iface, DWORD change, INetCfgBindingPath *path)
{
	return tell_path("SysQueryBindingPath", change, path);
}

static HRESULT WINAPI global_SysNotifyBindingPath(INetCfgComponentNotifyGlobal *iface, DWORD change, INetCfgBindingPath *path)
{
	return tell_path("SysNotifyBindingPath", change, path);
}

static HRESULT WINAPI global_SysNotifyComponent(INetCfgComponentNotifyGlobal *iface, DWORD change, INetCfgComponent *component)
{
	WCHAR *id = NULL;
	HRESULT hr;

	INetCfgComponent_GetId(component, &id);
	hr = tell("SysNotifyComponent %lx %ls", change, id);
	CoTaskMemFree(id);
	return hr;
}

static INetCfgComponentNotifyGlobalVtbl notify_global_vtbl = {
	INetCfgComponentNotifyGlobal_query, INetCfgComponentNotifyGlobal_addref, INetCfgComponentNotifyGlobal_release,
	global_GetSupportedNotifications, global_SysQueryBindingPath, global_SysNotifyBindingPath, global_SysNotifyComponent,
};

/* --- INetCfgComponentPropertyUi --- */

static HRESULT WINAPI ui_QueryPropertyUi(INetCfgComponentPropertyUi *iface, IUnknown *context)
{
	return tell("QueryPropertyUi");
}

static HRESULT WINAPI ui_SetContext(INetCfgComponentPropertyUi *iface, IUnknown *context)
{
	return tell("SetContext");
}

static HRESULT WINAPI ui_MergePropPages(INetCfgComponentPropertyUi *iface, DWORD *defaults, BYTE **pages, UINT *count,
					HWND parent, LPCWSTR *start)
{
	*pages = NULL;
	*count = 0;
	return tell("MergePropPages");
}

static HRESULT WINAPI ui_ValidateProperties(INetCfgComponentPropertyUi *iface, HWND parent)
{
	return tell("ValidateProperties");
}

static HRESULT WINAPI ui_ApplyProperties(INetCfgComponentPropertyUi *iface)
{
	return tell("ApplyProperties");
}

static HRESULT WINAPI ui_CancelProperties(INetCfgComponentPropertyUi *iface)
{
	return tell("CancelProperties");
}

static INetCfgComponentPropertyUiVtbl property_ui_vtbl = {
	INetCfgComponentPropertyUi_query, INetCfgComponentPropertyUi_addref, INetCfgComponentPropertyUi_release,
	ui_QueryPropertyUi, ui_SetContext, ui_MergePropPages, ui_ValidateProperties, ui_ApplyProperties, ui_CancelProperties,
};

static INetCfgComponentControl control = { &control_vtbl };
static INetCfgComponentSetup setup = { &setup_vtbl };
static INetCfgComponentNotifyBinding notify_binding = { &notify_binding_vtbl };
static INetCfgComponentNotifyGlobal notify_global = { &notify_global_vtbl };
static INetCfgComponentPropertyUi property_ui = { &property_ui_vtbl };

/* --- the class --- */

static HRESULT WINAPI factory_QueryInterface(IClassFactory *iface, REFIID iid, void **ret)
{
	if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IClassFactory)) {
		*ret = iface;
		return S_OK;
	}
	*ret = NULL;
	return E_NOINTERFACE;
}

static ULONG WINAPI factory_AddRef(IClassFactory *iface)
{
	return 2;
}

static ULONG WINAPI factory_Release(IClassFactory *iface)
{
	return 1;
}

static HRESULT WINAPI factory_CreateInstance(IClassFactory *iface, IUnknown *outer, REFIID iid, void **ret)
{
	report = (void *)GetProcAddress(GetModuleHandleA(NULL), "notify_call");
	reconfigure = (void *)GetProcAddress(GetModuleHandleA(NULL), "notify_reconfigure");
	tell("created");
	return query(iid, ret);
}

static HRESULT WINAPI factory_LockServer(IClassFactory *iface, WINBOOL lock)
{
	return S_OK;
}

static IClassFactoryVtbl factory_vtbl = {
	factory_QueryInterface, factory_AddRef, factory_Release, factory_CreateInstance, factory_LockServer,
};
static IClassFactory factory = { &factory_vtbl };

__declspec(dllexport) HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void **ret)
{
	static const CLSID own_clsid = TESTNOTIFY_CLSID;

	if (!IsEqualGUID(clsid, &own_clsid)) {
		*ret = NULL;
		return CLASS_E_CLASSNOTAVAILABLE;
	}
	return factory_QueryInterface(&factory, iid, ret);
}

__declspec(dllexport) HRESULT WINAPI DllCanUnloadNow(void)
{
	return objects ? S_FALSE : S_OK;
}
