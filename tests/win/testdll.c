// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A DLL to run directly, which writes what it was called with to a file, and with a COM class:
 * its objects only know the class that they were created as.
 */
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <stdio.h>

static int attached;

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *reserved)
{
	if (reason == DLL_PROCESS_ATTACH)
		attached = 1;
	return TRUE;
}

__declspec(dllexport) void CALLBACK Entry(HWND hwnd, HINSTANCE inst, LPSTR cmd, int show)
{
	printf("dll %d-bit attached=%d args=[%s]\n", (int)sizeof(void *) * 8, attached, cmd);
	fflush(stdout);
}

struct object {
	IPersist IPersist_iface;
	IClassFactory IClassFactory_iface;
	LONG refs;
	CLSID clsid;
};

static LONG objects;

static struct object *object_from_IPersist(IPersist *iface)
{
	return CONTAINING_RECORD(iface, struct object, IPersist_iface);
}

static HRESULT WINAPI persist_QueryInterface(IPersist *iface, REFIID riid, void **out)
{
	struct object *object = object_from_IPersist(iface);

	*out = NULL;
	if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IPersist))
		*out = &object->IPersist_iface;
	else if (IsEqualGUID(riid, &IID_IClassFactory))
		*out = &object->IClassFactory_iface;
	else
		return E_NOINTERFACE;
	InterlockedIncrement(&object->refs);
	return S_OK;
}

static ULONG WINAPI persist_AddRef(IPersist *iface)
{
	return InterlockedIncrement(&object_from_IPersist(iface)->refs);
}

static ULONG WINAPI persist_Release(IPersist *iface)
{
	struct object *object = object_from_IPersist(iface);
	LONG refs = InterlockedDecrement(&object->refs);

	if (!refs) {
		HeapFree(GetProcessHeap(), 0, object);
		InterlockedDecrement(&objects);
	}
	return refs;
}

static HRESULT WINAPI persist_GetClassID(IPersist *iface, CLSID *clsid)
{
	*clsid = object_from_IPersist(iface)->clsid;
	return S_OK;
}

static IPersistVtbl persist_vtbl = {
	persist_QueryInterface, persist_AddRef, persist_Release, persist_GetClassID
};

static struct object *object_from_IClassFactory(IClassFactory *iface)
{
	return CONTAINING_RECORD(iface, struct object, IClassFactory_iface);
}

static HRESULT WINAPI factory_QueryInterface(IClassFactory *iface, REFIID riid, void **out)
{
	return IPersist_QueryInterface(&object_from_IClassFactory(iface)->IPersist_iface, riid, out);
}

static ULONG WINAPI factory_AddRef(IClassFactory *iface)
{
	return IPersist_AddRef(&object_from_IClassFactory(iface)->IPersist_iface);
}

static ULONG WINAPI factory_Release(IClassFactory *iface)
{
	return IPersist_Release(&object_from_IClassFactory(iface)->IPersist_iface);
}

static HRESULT create_object(REFCLSID clsid, REFIID riid, void **out);

static HRESULT WINAPI factory_CreateInstance(IClassFactory *iface, IUnknown *outer, REFIID riid, void **out)
{
	*out = NULL;
	if (outer)
		return CLASS_E_NOAGGREGATION;
	return create_object(&object_from_IClassFactory(iface)->clsid, riid, out);
}

static HRESULT WINAPI factory_LockServer(IClassFactory *iface, BOOL lock)
{
	if (lock)
		InterlockedIncrement(&objects);
	else
		InterlockedDecrement(&objects);
	return S_OK;
}

static IClassFactoryVtbl factory_vtbl = {
	factory_QueryInterface, factory_AddRef, factory_Release, factory_CreateInstance, factory_LockServer
};

/* an object is its own class factory */
static HRESULT create_object(REFCLSID clsid, REFIID riid, void **out)
{
	struct object *object = HeapAlloc(GetProcessHeap(), 0, sizeof(*object));
	HRESULT hr;

	*out = NULL;
	if (!object)
		return E_OUTOFMEMORY;
	object->IPersist_iface.lpVtbl = &persist_vtbl;
	object->IClassFactory_iface.lpVtbl = &factory_vtbl;
	object->refs = 1;
	object->clsid = *clsid;
	InterlockedIncrement(&objects);
	hr = IPersist_QueryInterface(&object->IPersist_iface, riid, out);
	IPersist_Release(&object->IPersist_iface);
	return hr;
}

__declspec(dllexport) HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void **out)
{
	return create_object(clsid, riid, out);
}

__declspec(dllexport) HRESULT WINAPI DllCanUnloadNow(void)
{
	return objects ? S_FALSE : S_OK;
}
