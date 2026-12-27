/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Types that the headers of drivers don't have in mingw-w64 */
#ifndef WFPCOMPAT_TYPES_H
#define WFPCOMPAT_TYPES_H

#ifndef CALLBACK
#define CALLBACK __stdcall
#endif
#ifndef WINAPI
#define WINAPI __stdcall
#endif
#ifndef WINAPIV
#define WINAPIV __cdecl
#endif

typedef unsigned int UINT;
typedef ULONG DWORD;
typedef unsigned char BYTE;
typedef struct _FILETIME {
	ULONG dwLowDateTime;
	ULONG dwHighDateTime;
} FILETIME;

#endif
