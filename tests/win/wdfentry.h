/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * The part that Microsoft's linker puts in front of a driver for the framework
 * (WdfDriverEntry.lib): it binds the driver to the framework.  The driver has
 * its DriverEntry, as usual.  Those that need an extension of the framework
 * define CLASS_BIND_INFO, a pointer to what they say about it.
 */
#include <ntifs.h>
#include <ntddk.h>
#include <ntstrsafe.h>
#include "annotations.h"
#include <wdf.h>
#include "testwdf.h"

typedef struct {
	ULONG size;
	const WCHAR *component;
	ULONG major, minor, build;
	ULONG count;
	void *table;
	void *module;
#if KMDF_VERSION_MINOR >= 25	/* what the driver finds out from a framework that is older than it */
	ULONG *minimum_version;
	BOOLEAN *client_is_newer;
	ULONG *function_count, *structure_count;
	WDF_STRUCT_INFO *structures;
#endif
} BIND_INFO;

#ifndef BIND_VERSION_MINOR
#define BIND_VERSION_MINOR KMDF_VERSION_MINOR
#endif

NTSTATUS NTAPI WdfVersionBind(DRIVER_OBJECT *, UNICODE_STRING *, BIND_INFO *, WDF_DRIVER_GLOBALS **);
NTSTATUS NTAPI WdfVersionUnbind(UNICODE_STRING *, BIND_INFO *, WDF_DRIVER_GLOBALS *);
NTSTATUS NTAPI WdfVersionBindClass(BIND_INFO *, WDF_DRIVER_GLOBALS *, void *);
void NTAPI WdfVersionUnbindClass(BIND_INFO *, WDF_DRIVER_GLOBALS *, void *);
NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path);

const WDFFUNC *WdfFunctions;
WDF_DRIVER_GLOBALS *WdfDriverGlobals;
#if KMDF_VERSION_MINOR < 25
const ULONG WdfMinimumVersionRequired = KMDF_VERSION_MINOR;
#else
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfFunctionCount, WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
#endif

static BIND_INFO bind_info = {
	sizeof(bind_info), L"KmdfLibrary", KMDF_VERSION_MAJOR, BIND_VERSION_MINOR, 0,
	WdfFunctionTableNumEntries + BIND_VERSION_MINOR - KMDF_VERSION_MINOR, &WdfFunctions, NULL,
#if KMDF_VERSION_MINOR >= 25
	&WdfMinimumVersionRequired, &WdfClientVersionHigherThanFramework,
	&WdfFunctionCount, &WdfStructureCount, &WdfStructures
#endif
};
static WCHAR registry_path_buffer[260];
static UNICODE_STRING registry_path = { 0, sizeof(registry_path_buffer), registry_path_buffer };
static PDRIVER_UNLOAD driver_unload;

static void unbind(void)
{
#ifdef CLASS_BIND_INFO
	WdfVersionUnbindClass(&bind_info, WdfDriverGlobals, CLASS_BIND_INFO);
#endif
	WdfVersionUnbind(&registry_path, &bind_info, WdfDriverGlobals);
}

static void NTAPI wdf_unload(DRIVER_OBJECT *driver)
{
	if (driver_unload)
		driver_unload(driver);
	unbind();
}

NTSTATUS NTAPI WdfDriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	NTSTATUS status;

	RtlCopyUnicodeString(&registry_path, path);
	status = WdfVersionBind(driver, &registry_path, &bind_info, &WdfDriverGlobals);
	if (status)
		return status;
#ifdef CLASS_BIND_INFO
	status = WdfVersionBindClass(&bind_info, WdfDriverGlobals, CLASS_BIND_INFO);
	if (!NT_SUCCESS(status)) {
		WdfVersionUnbind(&registry_path, &bind_info, WdfDriverGlobals);
		return status;
	}
#endif
	status = DriverEntry(driver, path);
	if (!NT_SUCCESS(status)) {
		unbind();
		return status;
	}
	if (WdfDriverGlobals->DisplaceDriverUnload) {
		driver_unload = driver->DriverUnload;
		driver->DriverUnload = wdf_unload;
	}
	return status;
}

/* what a driver finds out about itself */
static struct report *report;

static void check(int ok, int line, const char *what, NTSTATUS status)
{
	size_t len;

	report->checks++;
	if (ok)
		return;
	report->failures++;
	len = strlen(report->text);
	RtlStringCbPrintfA(report->text + len, sizeof(report->text) - len, "%d: %s (%#x)\n", line, what, status);
}
#define CHECK(cond) check(!!(cond), __LINE__, #cond, status)
