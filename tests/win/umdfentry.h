/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * The part that Microsoft's linker puts in front of a driver for version 2 of
 * the User-Mode Driver Framework (WdfDriverStubUm.lib): the host of the driver
 * calls FxDriverEntryUm(), which binds the driver to the framework and calls
 * its DriverEntry.
 *
 * The version that it says to need can be set in the registry, to try others
 * with the same driver.
 */
#define _Enum_is_bitflag_
#define __analysis_noreturn
#define __control_entrypoint(x)
#define CFORCEINLINE FORCEINLINE
#include <windows.h>
#include <devpropdef.h>
#include <stddef.h>
#include <stdio.h>
#include "annotations.h"
#define _MSC_FULL_VER 140030222	/* no assembler code of older compilers */
#define FxDriverEntryUm FxDriverEntryUm_without_convention
#include <wdf.h>
#undef FxDriverEntryUm
#undef _MSC_FULL_VER
#include "testumdf.h"

typedef struct {
	ULONG size;
	const WCHAR *component;
	ULONG major, minor, build;
	ULONG count;
	void *table;
	void *module;
	/* since version 2.25, what the driver finds out from a framework that is older than it */
	ULONG *minimum_version;
	BOOLEAN *client_is_newer;
	ULONG *function_count, *structure_count;
	size_t **structures;
} BIND_INFO;

typedef struct {
	ULONG size;
	NTSTATUS (NTAPI *bind)(void *context, BIND_INFO *info, WDF_DRIVER_GLOBALS **globals);
	NTSTATUS (NTAPI *unbind)(void *context, BIND_INFO *info, WDF_DRIVER_GLOBALS *globals);
	NTSTATUS (NTAPI *bind_class)(void *context, BIND_INFO *info, WDF_DRIVER_GLOBALS *globals, void *class_info);
	void (NTAPI *unbind_class)(void *context, BIND_INFO *info, WDF_DRIVER_GLOBALS *globals, void *class_info);
	void *unknown[2];
} LOADER_INTERFACE;

const WDFFUNC *WdfFunctions;
WDF_DRIVER_GLOBALS *WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfFunctionCount, WdfStructureCount;
size_t *WdfStructures;

static WDFFUNC first_functions[WdfFunctionTableNumEntries];	/* version 2.0 gets a copy */
static ULONG minimum_version = 15;
static BIND_INFO bind_info = {
	0, L"WUDFx02000", UMDF_VERSION_MAJOR, UMDF_VERSION_MINOR, 0, WdfFunctionTableNumEntries,
	&WdfFunctions, NULL, &minimum_version, &WdfClientVersionHigherThanFramework,
	&WdfFunctionCount, &WdfStructureCount, &WdfStructures
};
static BIND_INFO original_info;

DRIVER_INITIALIZE DriverEntry;

static ULONG function_count(ULONG minor)
{
	static const struct { ULONG minor, count; } versions[] = {
		{ 0, 248 }, { 15, 257 }, { 17, 260 }, { 19, 261 }, { 21, 261 }, { 23, 265 }, { 25, 268 },
		{ 27, 269 }, { 29, 269 }, { 31, 273 }, { 33, 274 }
	};
	int i;

	for (i = 0; i < ARRAYSIZE(versions); i++)
		if (versions[i].minor == minor)
			return versions[i].count;
	return 300;	/* there may be more some day */
}

static ULONG get_value(const UNICODE_STRING *path, const WCHAR *name, ULONG value)
{
	WCHAR key[MAX_PATH];
	DWORD size = sizeof(value);

	/* without \Registry\Machine\ */
	_snwprintf(key, MAX_PATH, L"%.*ls\\Parameters", (int)(path->Length / sizeof(WCHAR)) - 18, path->Buffer + 18);
	RegGetValueW(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_DWORD, NULL, &value, &size);
	return value;
}

#ifdef __i386__
/* the name has an underscore if Microsoft's tools export it */
__asm__(".section .drectve\n\t.ascii \" -export:\\\"_FxDriverEntryUm@16\\\"=FxDriverEntryUm@16\"\n\t.text");
#else
__declspec(dllexport)
#endif
NTSTATUS NTAPI FxDriverEntryUm(void *loader_interface, void *context, void *driver, UNICODE_STRING *path)
{
	LOADER_INTERFACE *loader = loader_interface;
	NTSTATUS status;

	/* Microsoft's code checks this, too */
	if (!loader || loader->size < sizeof(*loader) || !context || !driver || !path)
		return STATUS_INVALID_PARAMETER;
	bind_info.minor = get_value(path, L"TestVersion", UMDF_VERSION_MINOR);
	bind_info.major = get_value(path, L"TestMajorVersion", UMDF_VERSION_MAJOR);
	minimum_version = get_value(path, L"TestMinimumVersion", minimum_version);
	bind_info.size = get_value(path, L"TestShortInfo", bind_info.minor < 25) ?
			 offsetof(BIND_INFO, minimum_version) : sizeof(bind_info);
	bind_info.count = function_count(bind_info.minor);
	if (bind_info.minor < 15) {
		bind_info.table = first_functions;
		WdfFunctions = first_functions;
	}
	original_info = bind_info;
	status = loader->bind(context, &bind_info, &WdfDriverGlobals);
#ifdef CLASS_BIND_INFO	/* of the class extension that the driver uses */
	if (NT_SUCCESS(status))
		status = loader->bind_class(context, &bind_info, WdfDriverGlobals, CLASS_BIND_INFO);
#endif
	return NT_SUCCESS(status) ? DriverEntry(driver, path) : status;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
	return TRUE;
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
	snprintf(report->text + len, sizeof(report->text) - len, "%d: %s (%#lx)\n", line, what, status);
}
#define CHECK(cond) check(!!(cond), __LINE__, #cond, status)
