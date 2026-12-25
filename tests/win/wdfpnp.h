/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What the programs that install testwdfpnp.sys have in common. */
#ifndef WDFPNP_H
#define WDFPNP_H

#include "wintest.h"
#include <winioctl.h>
#include <initguid.h>
#include <winsvc.h>
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>
#include "testwdf.h"

DEFINE_GUID(bus_interface, 0x3b5a52a1, 0x6d41, 0x4e4a, 0x9c, 0x59, 0x0e, 0x1d, 0x3a, 0x2b, 0x77, 0x01);
DEFINE_GUID(test_class, 0x3b5a52a1, 0x6d41, 0x4e4a, 0x9c, 0x59, 0x0e, 0x1d, 0x3a, 0x2b, 0x77, 0x04);

/* the paths of the devices that have an interface now; returns their number */
static int find(const GUID *guid, char paths[][200], int max)
{
	struct { SP_DEVICE_INTERFACE_DETAIL_DATA_A data; char space[300]; } detail;
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	HDEVINFO set = SetupDiGetClassDevsA(guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	int n;

	for (n = 0; SetupDiEnumDeviceInterfaces(set, NULL, guid, n, &iface); n++) {
		if (n >= max)
			continue;
		detail.data.cbSize = sizeof(detail.data);
		if (!SetupDiGetDeviceInterfaceDetailA(set, &iface, &detail.data, sizeof(detail), NULL, NULL))
			printf("no name (error %lu)\n", GetLastError());
		snprintf(paths[n], sizeof(paths[n]), "%s", detail.data.DevicePath);
	}
	SetupDiDestroyDeviceInfoList(set);
	return n;
}

/* plugging and unplugging does not happen at once */
static int wait_for(const GUID *guid, char paths[][200], int max, int count)
{
	int i, n = -1;

	for (i = 0; i < 100; i++) {
		if ((n = find(guid, paths, max)) == count)
			break;
		Sleep(100);
	}
	return n;
}

static HANDLE open_path(const char *path, DWORD flags)
{
	return CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
			   OPEN_EXISTING, flags, NULL);
}

#endif
