// SPDX-License-Identifier: LGPL-2.1-or-later
/* How long operations on the registry take: regbench [seconds for each]
 * Microseconds, the best of several rounds. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static double freq;
static double seconds = 0.3;

static double now(void)
{
	LARGE_INTEGER t;

	QueryPerformanceCounter(&t);
	return t.QuadPart / freq;
}

#define BENCH(name, op) do {						\
	double best = 1e9, end = now() + seconds;			\
	do {								\
		double start = now();					\
		int i;							\
		for (i = 0; i < 200; i++) { op; }			\
		start = (now() - start) / 200;				\
		if (start < best)					\
			best = start;					\
	} while (now() < end);						\
	printf("%9.2f  %s\n", best * 1e6, name);			\
	fflush(stdout);							\
} while (0)

#define ONCE(name, count, op) do {					\
	double start = now();						\
	int i;								\
	for (i = 0; i < (count); i++) { op; }				\
	start = (now() - start) / (count);				\
	printf("%9.2f  %s\n", start * 1e6, name);			\
	fflush(stdout);							\
} while (0)

#define MANY 10000

int main(int argc, char **argv)
{
	HKEY key, key2, big;
	WCHAR name[64], buf[260];
	BYTE data[4096];
	LARGE_INTEGER f;
	DWORD n, n2, type, count, len;
	int c = 0;

	if (argc > 1)
		seconds = atof(argv[1]);
	QueryPerformanceFrequency(&f);
	freq = f.QuadPart;

	BENCH("open and close HKLM\\Software\\Microsoft",
	      if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft", 0, KEY_READ, &key))
		      RegCloseKey(key));
	BENCH("open and close a key in HKCR",
	      if (!RegOpenKeyExW(HKEY_CLASSES_ROOT, L"CLSID\\{00021401-0000-0000-C000-000000000046}\\InProcServer32", 0, KEY_READ, &key))
		      RegCloseKey(key));
	BENCH("open a key that isn't there",
	      if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\NotThere\\Either", 0, KEY_READ, &key))
		      RegCloseKey(key));
	RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ, &key);
	BENCH("query a string",
	      n = sizeof(buf); RegQueryValueExW(key, L"ProductName", NULL, &type, (BYTE *)buf, &n));
	BENCH("query the size of a string",
	      n = 0; RegQueryValueExW(key, L"ProductName", NULL, &type, NULL, &n));
	BENCH("query a value that isn't there",
	      n = sizeof(buf); RegQueryValueExW(key, L"NotThere", NULL, &type, (BYTE *)buf, &n));
	BENCH("query a string with RegQueryValueExA",
	      n = sizeof(buf); RegQueryValueExA(key, "ProductName", NULL, &type, (BYTE *)buf, &n));
	BENCH("RegGetValue with a path",
	      n = sizeof(buf); RegGetValueW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows NT\\CurrentVersion",
					    L"ProductName", RRF_RT_REG_SZ, &type, buf, &n));
	BENCH("RegQueryInfoKey",
	      RegQueryInfoKeyW(key, NULL, NULL, NULL, &count, &len, NULL, &n, NULL, NULL, NULL, NULL));
	BENCH("enumerate the first subkey",
	      n = 64; RegEnumKeyExW(key, 0, name, &n, NULL, NULL, NULL, NULL));
	BENCH("enumerate the first value",
	      n = 64; n2 = sizeof(data); RegEnumValueW(key, 0, name, &n, NULL, &type, data, &n2));
	RegCloseKey(key);

	if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Classes\\CLSID", 0, KEY_READ, &key)) {
		double start = now();

		for (count = 0; n = 64, !RegEnumKeyExW(key, count, name, &n, NULL, NULL, NULL, NULL); count++)
			;
		printf("%9.2f  per subkey, enumerate the %lu classes\n", (now() - start) * 1e6 / count, count);
		RegCloseKey(key);
	}

	RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\LSW bench", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, NULL);
	BENCH("set a DWORD", c++; RegSetValueExW(key, L"number", 0, REG_DWORD, (BYTE *)&c, 4));
	BENCH("set a DWORD to what it is", RegSetValueExW(key, L"number", 0, REG_DWORD, (BYTE *)&c, 4));
	memset(data, 1, sizeof(data));
	BENCH("set 4096 bytes", data[0]++; RegSetValueExW(key, L"data", 0, REG_BINARY, data, sizeof(data)));
	BENCH("query 4096 bytes", n = sizeof(data); RegQueryValueExW(key, L"data", NULL, &type, data, &n));
	BENCH("create and delete a key",
	      if (!RegCreateKeyExW(key, L"sub", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key2, NULL))
		      RegCloseKey(key2);
	      RegDeleteKeyW(key, L"sub"));
	ONCE("RegFlushKey after a change", 20,
	     c++; RegSetValueExW(key, L"number", 0, REG_DWORD, (BYTE *)&c, 4); RegFlushKey(key));

	RegCreateKeyExW(key, L"big", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &big, NULL);
	ONCE("create one of 10000 subkeys", MANY,
	     swprintf(name, 64, L"key %d", (i * 7919) % MANY);
	     if (!RegCreateKeyExW(big, name, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key2, NULL)) RegCloseKey(key2));
	ONCE("set one of 10000 values", MANY,
	     swprintf(name, 64, L"value %d", (i * 7919) % MANY); RegSetValueExW(big, name, 0, REG_DWORD, (BYTE *)&i, 4));
	BENCH("open one of 10000 subkeys", c++; swprintf(name, 64, L"key %d", (unsigned)(c * 7919) % MANY);
	      if (!RegOpenKeyExW(big, name, 0, KEY_READ, &key2)) RegCloseKey(key2));
	BENCH("query one of 10000 values", c++; swprintf(name, 64, L"value %d", (unsigned)(c * 7919) % MANY);
	      n = 4; RegQueryValueExW(big, name, NULL, &type, data, &n));
	BENCH("RegQueryInfoKey of the key with 10000",
	      RegQueryInfoKeyW(big, NULL, NULL, NULL, &count, &len, NULL, &n, NULL, NULL, NULL, NULL));
	ONCE("enumerate one of 10000 subkeys", MANY, n = 64; RegEnumKeyExW(big, i, name, &n, NULL, NULL, NULL, NULL));
	ONCE("enumerate one of 10000 values", MANY, n = 64; n2 = 4; RegEnumValueW(big, i, name, &n, NULL, &type, data, &n2));
	ONCE("delete one of 10000 values", MANY, swprintf(name, 64, L"value %d", i); RegDeleteValueW(big, name));
	ONCE("delete one of 10000 subkeys", MANY, swprintf(name, 64, L"key %d", i); RegDeleteKeyW(big, name));
	RegCloseKey(big);
	RegDeleteKeyW(key, L"big");
	RegCloseKey(key);
	RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\LSW bench");
	return 0;
}
