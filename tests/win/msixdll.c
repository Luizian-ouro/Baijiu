/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* The DLL in the framework packages of the test "msix" */
#include <windows.h>

__declspec(dllexport) int WINAPI msix_answer(void)
{
	return 42;
}
