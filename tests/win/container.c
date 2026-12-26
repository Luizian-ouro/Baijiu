// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * App containers: tokens with a container and capabilities, their names in the
 * registry, the separate directory for named objects, and programs in containers.
 */
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0a00
#include "wintest.h"
#include <sddl.h>
#include <userenv.h>

#define NAME L"LSW.Test.Container"

#ifndef PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES
#define PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES 0x20009
#endif
#ifndef PROC_THREAD_ATTRIBUTE_ALL_APPLICATION_PACKAGES_POLICY
#define PROC_THREAD_ATTRIBUTE_ALL_APPLICATION_PACKAGES_POLICY 0x2000f
#endif
/* a check that others depend on */
#define TRY(cond, ...) ({ BOOL ok = !!(cond); CHECK(ok, "" #cond ": " __VA_ARGS__); ok; })

#define TOKEN_IS_LESS_PRIVILEGED ((TOKEN_INFORMATION_CLASS)46)

struct caps {		/* SECURITY_CAPABILITIES */
	PSID sid;
	SID_AND_ATTRIBUTES *caps;
	DWORD count, reserved;
};

static HRESULT (WINAPI *pRegisterSid)(PSID, PCWSTR, PCWSTR);
static HRESULT (WINAPI *pUnregisterSid)(PSID);
static HRESULT (WINAPI *pLookupMoniker)(PSID, PWSTR *);
static void (WINAPI *pFreeMemory)(void *);
static BOOL (WINAPI *pCreateToken)(HANDLE, struct caps *, HANDLE *);
static BOOL (WINAPI *pGetObjectPath)(HANDLE, PSID, ULONG, WCHAR *, ULONG *);
static BOOL (WINAPI *pDeriveCapabilitySids)(PCWSTR, PSID **, DWORD *, PSID **, DWORD *);
static HRESULT (WINAPI *pCreateProfile)(PCWSTR, PCWSTR, PCWSTR, SID_AND_ATTRIBUTES *, DWORD, PSID *);
static HRESULT (WINAPI *pDeleteProfile)(PCWSTR);
static HRESULT (WINAPI *pDeriveSid)(PCWSTR, PSID *);
static HRESULT (WINAPI *pGetFolderPath)(PCWSTR, PWSTR *);
static HRESULT (WINAPI *pGetRegistryLocation)(REGSAM, HKEY *);
static NTSTATUS (WINAPI *pNtCreateLowBoxToken)(HANDLE *, HANDLE, ACCESS_MASK, OBJECT_ATTRIBUTES *, PSID, ULONG,
					       SID_AND_ATTRIBUTES *, ULONG, HANDLE *);

static DWORD token_dword(HANDLE token, TOKEN_INFORMATION_CLASS class)
{
	DWORD val = 0xdeadbeef, len = 0;

	CHECK(GetTokenInformation(token, class, &val, sizeof(val), &len), "class %d: %lu", class, GetLastError());
	CHECK(len == sizeof(val), "class %d: length %lu", class, len);
	return val;
}

static DWORD token_integrity(HANDLE token)
{
	union { TOKEN_MANDATORY_LABEL label; BYTE buf[128]; } u;
	DWORD len;

	if (!TRY(GetTokenInformation(token, TokenIntegrityLevel, &u, sizeof(u), &len), "integrity: %lu", GetLastError()))
		return 0;
	return *GetSidSubAuthority(u.label.Label.Sid, 0);
}

/* whether the container of the token is the given one */
static BOOL has_container(HANDLE token, PSID sid)
{
	union { TOKEN_APPCONTAINER_INFORMATION info; BYTE buf[256]; } u;
	DWORD len = 0;

	memset(&u, 0xcc, sizeof(u));
	if (!TRY(GetTokenInformation(token, TokenAppContainerSid, &u, sizeof(u), &len), "container: %lu", GetLastError()))
		return FALSE;
	if (!sid || !u.info.TokenAppContainer)
		return !sid && !u.info.TokenAppContainer;
	CHECK(len == sizeof(u.info) + GetLengthSid(sid), "length %lu", len);
	return EqualSid(u.info.TokenAppContainer, sid);
}

static void check_capabilities(HANDLE token, SID_AND_ATTRIBUTES *caps, DWORD count)
{
	union { TOKEN_GROUPS groups; BYTE buf[1024]; } u;
	DWORD i, len;

	if (!TRY(GetTokenInformation(token, TokenCapabilities, &u, sizeof(u), &len), "capabilities: %lu", GetLastError()))
		return;
	if (!TRY(u.groups.GroupCount == count, "%lu capabilities", u.groups.GroupCount))
		return;
	for (i = 0; i < count; i++) {
		CHECK(EqualSid(u.groups.Groups[i].Sid, caps[i].Sid), "capability %lu", i);
		CHECK(u.groups.Groups[i].Attributes == caps[i].Attributes, "attributes %#lx", u.groups.Groups[i].Attributes);
	}
}

/* runs in the container */
static int child(const char *sid_str, const char *event_str, int less_privileged)
{
	HANDLE event, token = NULL, outer = (HANDLE)(ULONG_PTR)strtoul(event_str, NULL, 16);
	WCHAR *moniker, path[512];
	ULONG len;
	HKEY key;
	PSID sid;

	CHECK(ConvertStringSidToSidA(sid_str, &sid), "sid %s: %lu", sid_str, GetLastError());
	CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token), "token: %lu", GetLastError());
	CHECK(token_dword(token, TokenIsAppContainer) == 1, "not in a container");
	CHECK(token_dword(token, TOKEN_IS_LESS_PRIVILEGED) == less_privileged, "less privileged");
	CHECK(token_integrity(token) == SECURITY_MANDATORY_LOW_RID, "integrity %#lx", token_integrity(token));
	CHECK(has_container(token, sid), "wrong container");
	CloseHandle(token);

	/* names of others are not visible */
	event = OpenEventA(EVENT_ALL_ACCESS, FALSE, "lsw_container_outer");
	CHECK(!event && GetLastError() == ERROR_FILE_NOT_FOUND, "event %p, %lu", event, GetLastError());
	event = OpenEventA(EVENT_ALL_ACCESS, FALSE, "Global\\lsw_container_global");
	CHECK(event != NULL, "global event: %lu", GetLastError());
	CloseHandle(event);
	event = OpenEventA(EVENT_ALL_ACCESS, FALSE, "Local\\lsw_container_inner");
	CHECK(event != NULL, "inner event: %lu", GetLastError());
	CHECK(SetEvent(event), "inner event: %lu", GetLastError());
	CloseHandle(event);
	CHECK(SetEvent(outer), "inherited event: %lu", GetLastError());

	CHECK(pGetObjectPath(NULL, NULL, 512, path, &len), "path: %lu", GetLastError());
	CHECK(len == lstrlenW(path) + 1u, "length %lu of %ls", len, path);
	CHECK(!pLookupMoniker(sid, &moniker) && !lstrcmpW(moniker, NAME), "moniker");
	pFreeMemory(moniker);
	CHECK(!pGetRegistryLocation(KEY_ALL_ACCESS, &key), "registry location");
	RegCloseKey(key);
	return failures != 0;
}

static void run_child(const char *exe, struct caps *caps, HANDLE token, BOOL less_privileged)
{
	char cmd[1024], buf[256], *sid_str;
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	STARTUPINFOEXA si = { { sizeof(si) } };
	PROCESS_INFORMATION pi;
	HANDLE outer, global, inner;
	WCHAR path[512];
	char inner_name[600];
	DWORD len, code = ~0u, policy = 1;
	SIZE_T size = sizeof(buf);
	BOOL ret;

	outer = CreateEventA(&sa, TRUE, FALSE, "lsw_container_outer");
	global = CreateEventA(NULL, TRUE, FALSE, "Global\\lsw_container_global");
	CHECK(outer && global, "events: %lu", GetLastError());

	/* the directory exists as long as the token */
	CHECK(pGetObjectPath(NULL, caps->sid, 512, path, &len), "path: %lu", GetLastError());
	snprintf(inner_name, sizeof(inner_name), "%ls\\lsw_container_inner", path);
	inner = CreateEventA(NULL, TRUE, FALSE, inner_name);
	CHECK(inner != NULL, "%s: %lu", inner_name, GetLastError());

	ConvertSidToStringSidA(caps->sid, &sid_str);
	snprintf(cmd, sizeof(cmd), "\"%s\" child %s %x %d", exe, sid_str, (unsigned int)(ULONG_PTR)outer, less_privileged);
	if (token) {
		ret = CreateProcessAsUserA(token, NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si.StartupInfo, &pi);
	} else {
		si.lpAttributeList = (void *)buf;
		CHECK(InitializeProcThreadAttributeList(si.lpAttributeList, 2, 0, &size), "list: %lu", GetLastError());
		CHECK(!UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
						 caps, sizeof(*caps) - 1, NULL, NULL) &&
		      GetLastError() == ERROR_BAD_LENGTH, "wrong size: %lu", GetLastError());
		CHECK(UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
						caps, sizeof(*caps), NULL, NULL), "attribute: %lu", GetLastError());
		if (less_privileged)
			CHECK(UpdateProcThreadAttribute(si.lpAttributeList, 0,
							PROC_THREAD_ATTRIBUTE_ALL_APPLICATION_PACKAGES_POLICY,
							&policy, sizeof(policy), NULL, NULL), "policy: %lu", GetLastError());
		ret = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
				     &si.StartupInfo, &pi);
	}
	if (TRY(ret, "CreateProcess: %lu", GetLastError())) {
		CHECK(!WaitForSingleObject(pi.hProcess, 60000), "timeout");
		GetExitCodeProcess(pi.hProcess, &code);
		CHECK(!code, "exit code %lu", code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	}
	CHECK(!WaitForSingleObject(outer, 0), "outer event");
	CHECK(!WaitForSingleObject(inner, 0), "inner event");
	CloseHandle(outer);
	CloseHandle(global);
	CloseHandle(inner);
	LocalFree(sid_str);
}

static void test_names(PSID sid)
{
	WCHAR *moniker;
	HRESULT hr;

	pUnregisterSid(sid);
	hr = pLookupMoniker(sid, &moniker);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND), "lookup: %#lx", hr);
	hr = pRegisterSid(sid, NAME, L"Display");
	CHECK(hr == S_OK, "register: %#lx", hr);
	hr = pRegisterSid(sid, NAME, L"Display");
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), "register again: %#lx", hr);
	hr = pLookupMoniker(sid, &moniker);
	CHECK(hr == S_OK && !lstrcmpW(moniker, NAME), "lookup: %#lx", hr);
	pFreeMemory(moniker);
	hr = pUnregisterSid(sid);
	CHECK(hr == S_OK, "unregister: %#lx", hr);
}

static void test_profile(PSID sid)
{
	WCHAR *path, *str;
	PSID sid2 = NULL;
	HRESULT hr;

	pDeleteProfile(NAME);
	hr = pCreateProfile(L"bad/name", L"Display", L"", NULL, 0, &sid2);
	CHECK(hr == E_INVALIDARG && !sid2, "bad name: %#lx", hr);
	hr = pCreateProfile(NAME, L"Display", L"Description", NULL, 0, &sid2);
	CHECK(hr == S_OK && sid2 && EqualSid(sid, sid2), "create: %#lx", hr);
	if (sid2)
		FreeSid(sid2);
	hr = pCreateProfile(NAME, L"Display", L"Description", NULL, 0, &sid2);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS) && !sid2, "create again: %#lx", hr);

	ConvertSidToStringSidW(sid, &str);
	hr = pGetFolderPath(str, &path);
	if (TRY(hr == S_OK, "folder: %#lx", hr)) {
		CHECK(wcsstr(path, L"\\Packages\\" NAME L"\\AC") != NULL, "folder %ls", path);
		CHECK(GetFileAttributesW(path) == FILE_ATTRIBUTE_DIRECTORY, "folder %ls missing", path);
		CoTaskMemFree(path);
	}
	LocalFree(str);
}

static void test_tokens(const char *exe, PSID sid)
{
	SID_AND_ATTRIBUTES caps[2];
	PSID *groups, *sids, bad;
	struct caps sc = { sid, caps, 2 };
	OBJECT_ATTRIBUTES attr = { sizeof(attr) };
	HANDLE token, token2, dup;
	DWORD i, count, count2, number;
	NTSTATUS status;
	TOKEN_TYPE type;
	WCHAR path[512];
	BYTE wks[SECURITY_MAX_SID_SIZE];
	DWORD len;
	union { SID sid; BYTE buf[SECURITY_MAX_SID_SIZE]; } label;
	TOKEN_MANDATORY_LABEL tml = { { &label, SE_GROUP_INTEGRITY } };
	ULONG size;

	OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &token);
	CHECK(token_dword(token, TokenIsAppContainer) == 0, "in a container");
	CHECK(token_dword(token, TokenAppContainerNumber) == 0, "container number");
	CHECK(has_container(token, NULL), "container");
	check_capabilities(token, NULL, 0);

	for (i = 0; i < 2; i++) {
		CHECK(pDeriveCapabilitySids(i ? L"registryRead" : L"internetClientX", &groups, &count, &sids, &count2),
		      "capability: %lu", GetLastError());
		caps[i].Sid = sids[0];
		caps[i].Attributes = SE_GROUP_ENABLED;
	}

	CHECK(pCreateToken(token, &sc, &token2), "container token: %lu", GetLastError());
	CHECK(token_dword(token2, TokenIsAppContainer) == 1, "no container");
	CHECK(token_dword(token2, TOKEN_IS_LESS_PRIVILEGED) == 0, "less privileged");
	number = token_dword(token2, TokenAppContainerNumber);
	CHECK(number != 0, "no number");
	CHECK(token_integrity(token2) == SECURITY_MANDATORY_LOW_RID, "integrity %#lx", token_integrity(token2));
	GetTokenInformation(token2, TokenType, &type, sizeof(type), &len);
	CHECK(type == TokenPrimary, "type %d", type);
	CHECK(has_container(token2, sid), "wrong container");
	check_capabilities(token2, caps, 2);

	CHECK(pGetObjectPath(token2, NULL, 512, path, &size), "path: %lu", GetLastError());
	CHECK(!wcsncmp(path, L"AppContainerNamedObjects\\S-1-15-2-", 34), "path %ls", path);
	CHECK(!pGetObjectPath(token2, NULL, 10, path, &size) && GetLastError() == ERROR_INSUFFICIENT_BUFFER, "small buffer");
	CHECK(!pGetObjectPath(token, NULL, 512, path, &size), "path without a container");

	/* the container stays with copies */
	CHECK(DuplicateTokenEx(token2, TOKEN_ALL_ACCESS, NULL, SecurityImpersonation, TokenImpersonation, &dup),
	      "duplicate: %lu", GetLastError());
	CHECK(has_container(dup, sid), "wrong container");
	CHECK(token_dword(dup, TokenAppContainerNumber) == number, "container number");
	CHECK(token_integrity(dup) == SECURITY_MANDATORY_LOW_RID, "integrity %#lx", token_integrity(dup));
	check_capabilities(dup, caps, 2);
	CloseHandle(dup);
	CHECK(CreateRestrictedToken(token2, 0, 0, NULL, 0, NULL, 0, NULL, &dup), "restrict: %lu", GetLastError());
	CHECK(has_container(dup, sid), "wrong container");
	CloseHandle(dup);

	run_child(exe, &sc, token2, 0);
	CloseHandle(token2);

	/* the native function */
	status = pNtCreateLowBoxToken(&token2, token, TOKEN_ALL_ACCESS, &attr, sid, 0, NULL, 0, NULL);
	CHECK(!status, "NtCreateLowBoxToken: %#lx", status);
	CHECK(has_container(token2, sid), "wrong container");
	check_capabilities(token2, NULL, 0);
	CloseHandle(token2);
	len = sizeof(wks);
	CHECK(CreateWellKnownSid(WinWorldSid, NULL, wks, &len), "sid: %lu", GetLastError());
	bad = wks;
	status = pNtCreateLowBoxToken(&token2, token, TOKEN_ALL_ACCESS, &attr, bad, 0, NULL, 0, NULL);
	CHECK(status == (NTSTATUS)0xc000000d, "wrong kind of sid: %#lx", status);

	/* integrity levels */
	CHECK(DuplicateTokenEx(token, TOKEN_ALL_ACCESS, NULL, SecurityImpersonation, TokenPrimary, &dup),
	      "duplicate: %lu", GetLastError());
	len = sizeof(label);
	CreateWellKnownSid(WinMediumLabelSid, NULL, &label, &len);
	CHECK(SetTokenInformation(dup, TokenIntegrityLevel, &tml, sizeof(tml) + len), "integrity: %lu", GetLastError());
	CHECK(token_integrity(dup) == SECURITY_MANDATORY_MEDIUM_RID, "integrity %#lx", token_integrity(dup));
	CHECK(token_integrity(token) >= SECURITY_MANDATORY_MEDIUM_RID, "integrity %#lx", token_integrity(token));
	CloseHandle(dup);
	CloseHandle(token);
	for (i = 0; i < 2; i++)
		LocalFree(caps[i].Sid);
}

int main(int argc, char **argv)
{
	HMODULE kernelbase = GetModuleHandleA("kernelbase.dll"), userenv = LoadLibraryA("userenv.dll");
	struct caps sc = { 0 };
	HRESULT hr;
	PSID sid;

	setvbuf(stdout, NULL, _IONBF, 0);
#define GET(m, p, n) CHECK((p = (void *)GetProcAddress(m, n)) != NULL, "%s is missing", n)
	GET(kernelbase, pRegisterSid, "AppContainerRegisterSid");
	GET(kernelbase, pUnregisterSid, "AppContainerUnregisterSid");
	GET(kernelbase, pLookupMoniker, "AppContainerLookupMoniker");
	GET(kernelbase, pFreeMemory, "AppContainerFreeMemory");
	GET(kernelbase, pCreateToken, "CreateAppContainerToken");
	GET(kernelbase, pGetObjectPath, "GetAppContainerNamedObjectPath");
	GET(kernelbase, pDeriveCapabilitySids, "DeriveCapabilitySidsFromName");
	GET(userenv, pCreateProfile, "CreateAppContainerProfile");
	GET(userenv, pDeleteProfile, "DeleteAppContainerProfile");
	GET(userenv, pDeriveSid, "DeriveAppContainerSidFromAppContainerName");
	GET(userenv, pGetFolderPath, "GetAppContainerFolderPath");
	GET(userenv, pGetRegistryLocation, "GetAppContainerRegistryLocation");
	GET(GetModuleHandleA("ntdll.dll"), pNtCreateLowBoxToken, "NtCreateLowBoxToken");
	if (failures)
		return 1;
	if (argc == 5 && !strcmp(argv[1], "child"))
		return child(argv[2], argv[3], atoi(argv[4]));

	hr = pDeriveSid(NAME, &sid);
	if (!TRY(hr == S_OK, "sid: %#lx", hr))
		return 1;
	test_names(sid);
	test_profile(sid);
	test_tokens(argv[0], sid);
	sc.sid = sid;
	/* keep the directory for the events alive */
	{
		HANDLE keep;

		CHECK(pCreateToken(NULL, &sc, &keep), "token: %lu", GetLastError());
		run_child(argv[0], &sc, NULL, 0);
		run_child(argv[0], &sc, NULL, 1);
		CloseHandle(keep);
	}
	hr = pDeleteProfile(NAME);
	CHECK(hr == S_OK, "delete: %#lx", hr);
	FreeSid(sid);
	return finish("container");
}
