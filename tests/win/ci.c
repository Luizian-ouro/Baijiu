// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Drivers that check the signatures of files, with ci.dll.  The files are made
 * by cifiles.py; testci.sys looks at them.
 *
 * ci64.exe [32|64] [file...]: which driver to use; with files, only show what
 * it says about these; with @list, about those in a list
 */
#include "wintest.h"
#include <winioctl.h>
#include <winsvc.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include "testci.h"

static SC_HANDLE service;
static HANDLE device;
static char dir[MAX_PATH];

static void start_driver(int bits)
{
	char path[MAX_PATH];
	SERVICE_STATUS status;
	SC_HANDLE manager;

	GetModuleFileNameA(NULL, path, sizeof(path));
	sprintf(strrchr(path, '\\') + 1, "testci%d.sys", bits);
	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	CHECK(manager != NULL);
	/* left over from a run that crashed */
	if ((service = OpenServiceA(manager, TESTCI_NAME, SERVICE_ALL_ACCESS))) {
		ControlService(service, SERVICE_CONTROL_STOP, &status);
		DeleteService(service);
		CloseServiceHandle(service);
	}
	service = CreateServiceA(manager, TESTCI_NAME, TESTCI_NAME, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	CloseServiceHandle(manager);
	CHECK(StartServiceA(service, 0, NULL));
	device = CreateFileA("\\\\.\\" TESTCI_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(device != INVALID_HANDLE_VALUE);
}

static void stop_driver(void)
{
	SERVICE_STATUS status;

	CloseHandle(device);
	CHECK(ControlService(service, SERVICE_CONTROL_STOP, &status));
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
}

static HANDLE open_file(const char *name)
{
	char path[MAX_PATH * 2];
	HANDLE file;

	sprintf(path, "%s\\%s", dir, name);
	file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE, "%s", name);
	return file;
}

static BYTE *read_file(const char *name, DWORD *size)
{
	HANDLE file = open_file(name);
	BYTE *data;

	*size = GetFileSize(file, NULL);
	data = calloc(1, *size + 1);
	CHECK(ReadFile(file, data, *size, size, NULL));
	CloseHandle(file);
	return data;
}

static void validate(HANDLE file, struct ci_result *result)
{
	ULONG64 handle = (ULONG_PTR)file;
	DWORD size;

	memset(result, 0, sizeof(*result));
	CHECK(DeviceIoControl(device, IOCTL_CI_VALIDATE, &handle, sizeof(handle), result, sizeof(*result), &size, NULL));
	CHECK(!result->wrong, "line %lu of the driver", result->wrong);
}

static LONG validate_name(const char *name)
{
	struct ci_result result;
	HANDLE file = open_file(name);

	validate(file, &result);
	CloseHandle(file);
	return result.status;
}

/* the same with the digest and the table */
static void check_table(const BYTE *data, const struct ci_result *expected, const char *name)
{
	const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(data + ((const IMAGE_DOS_HEADER *)data)->e_lfanew);
	const IMAGE_DATA_DIRECTORY *table = nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC ?
		&((const IMAGE_NT_HEADERS32 *)nt)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_SECURITY] :
		&nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_SECURITY];
	DWORD size = FIELD_OFFSET(struct ci_check, table) + table->Size, ret_size;
	struct ci_check *check = calloc(1, size);
	struct ci_result result = { 0 };

	check->digest_size = expected->digest_size;
	check->algorithm = expected->algorithm;
	memcpy(check->digest, expected->digest, 64);
	memcpy(check->table, data + table->VirtualAddress, table->Size);
	CHECK(DeviceIoControl(device, IOCTL_CI_CHECK, check, size, &result, sizeof(result), &ret_size, NULL));
	CHECK(!result.wrong, "%s: line %lu of the driver", name, result.wrong);
	CHECK(result.status == expected->status, "%s: %lx, not %lx", name, result.status, expected->status);
	CHECK(result.signer_status == result.status && result.signer_size, "%s: %lx", name, result.signer_status);
	CHECK(result.time == expected->time && result.members == expected->members, "%s", name);
	CHECK(!strcmp(result.subject, expected->subject) && !strcmp(result.stamp_subject, expected->stamp_subject), "%s", name);

	check->digest[7] ^= 1;
	CHECK(DeviceIoControl(device, IOCTL_CI_CHECK, check, size, &result, sizeof(result), &ret_size, NULL));
	CHECK((ULONG)result.status == 0xc0000428, "%s: %lx", name, result.status);
	CHECK(!result.members && !result.time && result.signer_status == result.status, "%s", name);
	check->digest[7] ^= 1;
	check->digest_size--;
	CHECK(DeviceIoControl(device, IOCTL_CI_CHECK, check, size, &result, sizeof(result), &ret_size, NULL));
	CHECK((ULONG)result.status == 0xc000000d, "%s: %lx", name, result.status);
	check->digest_size++;
	/* a table that ends too early, or an entry that says that it is longer */
	CHECK(DeviceIoControl(device, IOCTL_CI_CHECK, check, size - table->Size + 4, &result, sizeof(result), &ret_size, NULL));
	CHECK(result.status < 0, "%s: %lx", name, result.status);
	CHECK(DeviceIoControl(device, IOCTL_CI_CHECK, check, size - 9, &result, sizeof(result), &ret_size, NULL));
	CHECK(result.status < 0 || strcmp(name, "good.exe"), "%s: %lx", name, result.status);
	*(DWORD *)check->table = 4;
	CHECK(DeviceIoControl(device, IOCTL_CI_CHECK, check, size, &result, sizeof(result), &ret_size, NULL));
	CHECK(result.status < 0, "%s: %lx", name, result.status);
	free(check);
}

static LONG win_verify_trust(const char *name)
{
	GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
	WINTRUST_FILE_INFO file = { sizeof(file) };
	WINTRUST_DATA data = { sizeof(data) };
	WCHAR path[MAX_PATH * 2];
	LONG ret;

	if (strchr(name, ':'))
		swprintf(path, MAX_PATH * 2, L"%hs", name);
	else
		swprintf(path, MAX_PATH * 2, L"%hs\\%hs", dir, name);
	file.pcwszFilePath = path;
	data.dwUIChoice = WTD_UI_NONE;
	data.dwUnionChoice = WTD_CHOICE_FILE;
	data.dwStateAction = WTD_STATEACTION_VERIFY;
	data.pFile = &file;
	ret = WinVerifyTrust(INVALID_HANDLE_VALUE, &policy, &data);
	data.dwStateAction = WTD_STATEACTION_CLOSE;
	WinVerifyTrust(INVALID_HANDLE_VALUE, &policy, &data);
	return ret;
}

static HCERTSTORE open_store(DWORD where, const WCHAR *name)
{
	HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, where, name);

	CHECK(store != NULL);
	return store;
}

static const CERT_CONTEXT *add_certificate(DWORD where, const WCHAR *name, const char *file)
{
	HCERTSTORE store = open_store(where, name);
	const CERT_CONTEXT *cert = NULL;
	DWORD size;
	BYTE *data = read_file(file, &size);

	CHECK(CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, data, size, CERT_STORE_ADD_REPLACE_EXISTING, &cert));
	CertCloseStore(store, 0);
	free(data);
	return cert;
}

/* without the root certificate, nobody vouches for them */
static void test_no_root(void)
{
	const CERT_CONTEXT *cert;

	CHECK((ULONG)validate_name("good.exe") == 0xc0000428);
	/* a user can't change that for a driver */
	cert = add_certificate(CERT_SYSTEM_STORE_CURRENT_USER, L"Root", "test.cer");
	CHECK((ULONG)validate_name("good.exe") == 0xc0000428);
	CHECK(CertDeleteCertificateFromStore(cert));
}

static void test_files(void)
{
	DWORD size;
	char *list = (char *)read_file("expected.txt", &size), *line, *next;
	int count = 0;

	for (line = list; *line; line = next) {
		char *field[6] = { line }, *p;
		struct ci_result result;
		LONGLONG time;
		HANDLE file;
		ULONG status, algorithm;
		BYTE *data;
		int i = 1;

		next = strstr(line, "\r\n");
		*next = 0;
		next += 2;
		for (p = line; i < 6 && (p = strchr(p, ';')); i++) {
			*p++ = 0;
			field[i] = p;
		}
		status = strtoul(field[1], NULL, 16);
		algorithm = strtoul(field[2], NULL, 16);
		time = strtoull(field[4], NULL, 16);
		file = open_file(line);
		validate(file, &result);
		CloseHandle(file);
		CHECK((ULONG)result.status == status, "%s: %lx", line, result.status);
		CHECK(result.signer_status == result.status && result.signer_size, "%s: %lx", line, result.signer_status);
		CHECK(result.algorithm == algorithm, "%s: %lx", line, result.algorithm);
		CHECK(!strcmp(result.subject, field[3]), "%s: '%s'", line, result.subject);
		CHECK(result.time == time, "%s: %llx", line, result.time);
		CHECK(!strcmp(result.stamp_subject, field[5]), "%s: '%s'", line, result.stamp_subject);
		data = read_file(line, &size);
		if (*field[3]) {
			CHECK(result.not_before && result.not_after > result.not_before, "%s", line);
			CHECK(result.members == result.keys && result.members >= 1, "%s: %lu", line, result.members);
			CHECK(result.attributes > 40, "%s: %lu", line, result.attributes);
		}
		if (!result.status) {
			CHECK(result.members == 3 && !strcmp(result.root, "LSW Test Root"), "%s: %lu, '%s'", line, result.members,
			      result.root);
			CHECK(!strcmp(result.issuer, "LSW Test CA"), "%s: '%s'", line, result.issuer);
			CHECK(result.ekus == 1 && !memcmp(result.eku, "\x06\x08\x2b\x06\x01\x05\x05\x07\x03\x03", 10), "%s", line);
			CHECK(result.member_digest_algorithm == CALG_SHA_256 && result.member_digest_size == 32, "%s: %lx", line,
			      result.member_digest_algorithm);
			CHECK(result.stamp_members == (time ? 2 : 0), "%s: %lu", line, result.stamp_members);
			CHECK(!result.stamp_status || !time, "%s: %lx", line, result.stamp_status);
			check_table(data, &result, line);
		} else {
			/* what programs use to check a file must not believe these either */
			if (strstr("changed.exe swapped.exe broken.exe unsigned.exe", line))
				CHECK(win_verify_trust(line), "%s", line);
			if (algorithm)
				check_table(data, &result, line);
		}
		free(data);
		count++;
	}
	CHECK(count > 30, "%d", count);
	CHECK(!win_verify_trust("good.exe"), "%lx", win_verify_trust("good.exe"));
	free(list);
}

/* what an administrator doesn't want any more */
static void test_disallowed(void)
{
	const CERT_CONTEXT *cert;

	CHECK(!validate_name("half.exe"));
	cert = add_certificate(CERT_SYSTEM_STORE_LOCAL_MACHINE, L"Disallowed", "test.cer");
	CHECK((ULONG)validate_name("half.exe") == 0xc0000603);
	CHECK(CertDeleteCertificateFromStore(cert));
	CHECK(!validate_name("half.exe"));
}

/* other ways to open a file */
static void test_handles(void)
{
	struct ci_result result, other;
	char path[MAX_PATH * 2];
	HANDLE file;
	BYTE buffer[100];
	DWORD size;
	int i;

	file = open_file("good.exe");
	CHECK(ReadFile(file, buffer, 100, &size, NULL));
	validate(file, &result);
	CHECK(!result.status, "%lx", result.status);
	CHECK(SetFilePointer(file, 0, NULL, FILE_CURRENT) == 100);
	CloseHandle(file);
	sprintf(path, "%s\\good.exe", dir);
	for (i = 0; i < 2; i++) {
		file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
				   i ? FILE_FLAG_NO_BUFFERING : FILE_FLAG_OVERLAPPED, NULL);
		CHECK(file != INVALID_HANDLE_VALUE);
		validate(file, &other);
		CHECK(!other.status && !memcmp(other.digest, result.digest, 64), "%d: %lx", i, other.status);
		CloseHandle(file);
	}
}

static struct thread_data {
	HANDLE thread;
	LONG done;
} threads[4];

static DWORD WINAPI validate_often(void *arg)
{
	static const char *const names[] = { "good.exe", "token.exe", "stamped.exe", "changed.exe" };
	struct thread_data *data = arg;
	int i;

	for (i = 0; i < 20; i++) {
		LONG status = validate_name(names[(data - threads + i) % 4]);

		CHECK(!status || (ULONG)status == 0xc0000428, "%lx", status);
		data->done++;
	}
	return 0;
}

static void test_threads(void)
{
	int i;

	for (i = 0; i < 4; i++)
		threads[i].thread = CreateThread(NULL, 0, validate_often, &threads[i], 0, NULL);
	for (i = 0; i < 4; i++) {
		CHECK(!WaitForSingleObject(threads[i].thread, 300000));
		CHECK(threads[i].done == 20);
		CloseHandle(threads[i].thread);
	}
}

static void show(const char *name)
{
	struct ci_result result;
	SYSTEMTIME st = { 0 };
	HANDLE file;
	ULONG i;

	file = CreateFileA(name, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE, "%s", name);
	validate(file, &result);
	CloseHandle(file);
	FileTimeToSystemTime((FILETIME *)&result.time, &st);
	printf("%s: %lx, %lx '%s' from '%s' root '%s' (%lu), %d-%02d-%02d by '%s' %lx, ", name, result.status, result.algorithm,
	       result.subject, result.issuer, result.root, result.members, st.wYear, st.wMonth, st.wDay, result.stamp_subject,
	       result.stamp_status);
	for (i = 0; i < result.digest_size; i++)
		printf("%02x", result.digest[i]);
	printf(", WinVerifyTrust %lx\n", strchr(name, ':') ? win_verify_trust(name) : 0);
	fflush(stdout);
}

static void show_list(const char *list)
{
	char line[MAX_PATH * 2];
	FILE *f = fopen(list, "r");

	CHECK(f != NULL, "%s", list);
	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		show(line);
	}
	if (f)
		fclose(f);
}

int main(int argc, char **argv)
{
	int bits = argc > 1 ? atoi(argv[1]) : (int)sizeof(void *) * 8, i;
	const CERT_CONTEXT *root;

	GetModuleFileNameA(NULL, dir, sizeof(dir));
	strcpy(strrchr(dir, '\\') + 1, "ci");
	start_driver(bits);
	if (argc > 2) {
		for (i = 2; i < argc; i++)
			if (*argv[i] == '@')
				show_list(argv[i] + 1);
			else
				show(argv[i]);
		stop_driver();
		return finish("ci");
	}
	RUN(test_no_root);
	root = add_certificate(CERT_SYSTEM_STORE_LOCAL_MACHINE, L"Root", "test.cer");
	CHECK(root != NULL);
	{
		/* the one that is banned, before the list of files says so */
		const CERT_CONTEXT *banned = add_certificate(CERT_SYSTEM_STORE_LOCAL_MACHINE, L"Disallowed", "test-banned.cer");

		RUN(test_files);
		CHECK(CertDeleteCertificateFromStore(banned));
	}
	RUN(test_disallowed);
	RUN(test_handles);
	RUN(test_threads);
	CHECK(CertDeleteCertificateFromStore(root));
	CHECK((ULONG)validate_name("good.exe") == 0xc0000428);
	stop_driver();
	return finish("ci");
}
