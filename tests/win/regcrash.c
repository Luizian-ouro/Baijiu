/* What's left of the registry when the server gets killed: tests/regcrash.sh runs this.
 *
 *   regcrash write [steps]	change a key and print the number of each step that has been done
 *   regcrash check N		all steps up to N, and perhaps some more, must be there
 */
#include <windows.h>
#include <sddl.h>
#include <ktmw32.h>
#include <stdio.h>
#include "wintest.h"

#define ROOT L"Software\\LSW registry crash"
#define KEYS 40

/* what a key looks like after some steps; its history only depends on the numbers */
struct state {
	int exists, renamed, has_class, security;
	DWORD value, extra;	/* 0 if there is none */
};

static struct state states[KEYS];
static HKEY root;
static const WCHAR *const dacls[] = { L"", L"D:(A;CI;KA;;;WD)", L"D:(A;;KR;;;WD)(A;;KA;;;BA)" };

static void set_security(HKEY key, int index)
{
	PSECURITY_DESCRIPTOR sd;

	CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(dacls[index], SDDL_REVISION_1, &sd, NULL));
	CHECK(!RegSetKeySecurity(key, DACL_SECURITY_INFORMATION, sd));
	LocalFree(sd);
}

static void check_security(HKEY key, int i, int index)
{
	DWORD sd[256], size = sizeof(sd);
	WCHAR *str = NULL;

	if (!index)
		return;
	CHECK(!RegGetKeySecurity(key, DACL_SECURITY_INFORMATION, sd, &size));
	CHECK(ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &str, NULL));
	CHECK(str && !wcscmp(str, dacls[index]), "key %d: %ls, not %ls", i, str ? str : L"", dacls[index]);
	LocalFree(str);
}

static void key_name(WCHAR *name, int i, int renamed)
{
	swprintf(name, 60, renamed ? L"renamed %d" : L"\x4e2d key %d", i);
}

static HANDLE transaction;	/* what the current step belongs to, if anything */

/* some steps and the number that tells that they are done are one transaction (which can't rename a key) */
static int in_transaction(DWORD n)
{
	return n % 5 == 3 && n % 6 != 4;
}

static LONG open_key(const WCHAR *name, HKEY *key)
{
	if (transaction)
		return RegOpenKeyTransactedW(root, name, 0, KEY_ALL_ACCESS, key, transaction, NULL);
	return RegOpenKeyExW(root, name, 0, KEY_ALL_ACCESS, key);
}

static LONG create_key(const WCHAR *name, WCHAR *class, HKEY *key)
{
	if (transaction)
		return RegCreateKeyTransactedW(root, name, 0, class, 0, KEY_ALL_ACCESS, NULL, key, NULL, transaction, NULL);
	return RegCreateKeyExW(root, name, 0, class, 0, KEY_ALL_ACCESS, NULL, key, NULL);
}

static LONG delete_key(const WCHAR *name)
{
	if (transaction)
		return RegDeleteKeyTransactedW(root, name, 0, 0, transaction, NULL);
	return RegDeleteKeyW(root, name);
}

/* apply a step to the expected state and, if do_it is set, to the registry */
static void step(DWORD n, int do_it)
{
	int i = (n * 7) % KEYS;
	struct state *s = &states[i];
	WCHAR name[60], other[60], class[] = L"class";
	HKEY key = 0;

	key_name(name, i, s->renamed);
	if (!s->exists) {
		s->exists = 1;
		s->renamed = 0;
		s->has_class = n & 1;
		s->value = n;
		s->extra = 0;
		s->security = 0;
		if (!do_it)
			return;
		key_name(name, i, 0);
		CHECK(!create_key(name, s->has_class ? class : NULL, &key));
		CHECK(!RegSetValueExW(key, L"value", 0, REG_DWORD, (BYTE *)&n, sizeof(n)));
		RegCloseKey(key);
		return;
	}
	if (do_it)
		CHECK(!open_key(name, &key));
	switch (n % 6) {
	case 0:
		s->security = 1 + n / 6 % 2;
		if (do_it)
			set_security(key, s->security);
		break;
	case 1:
		s->value = n;
		if (do_it)
			CHECK(!RegSetValueExW(key, L"value", 0, REG_DWORD, (BYTE *)&n, sizeof(n)));
		break;
	case 2:
	case 3:
		if (s->extra) {
			s->extra = 0;
			if (do_it)
				CHECK(!RegDeleteValueW(key, L"extra"));
		} else {
			DWORD data[500];
			int j;

			for (j = 0; j < 500; j++)
				data[j] = n + j;
			s->extra = n;
			if (do_it)
				CHECK(!RegSetValueExW(key, L"extra", 0, REG_BINARY, (BYTE *)data, sizeof(data)));
		}
		break;
	case 4:
		s->renamed = !s->renamed;
		key_name(other, i, s->renamed);
		if (do_it)
			CHECK(!RegRenameKey(key, NULL, other));
		break;
	case 5:
		s->exists = 0;
		if (do_it)
			CHECK(!delete_key(name));
		break;
	}
	if (do_it)
		RegCloseKey(key);
}

static int write_steps(DWORD steps)
{
	DWORD n, first = 0, size = sizeof(first);

	if (!RegGetValueW(root, NULL, L"step", RRF_RT_DWORD, NULL, &first, &size))
		for (n = 1; n <= first; n++)
			step(n, 0);
	for (n = first + 1; !steps || n <= first + steps; n++) {
		HKEY key;

		transaction = in_transaction(n) ? CreateTransaction(NULL, NULL, 0, 0, 0, 0, NULL) : NULL;
		step(n, 1);
		CHECK(!open_key(L"", &key));
		CHECK(!RegSetValueExW(key, L"step", 0, REG_DWORD, (BYTE *)&n, sizeof(n)));
		RegCloseKey(key);
		if (transaction) {
			CHECK(CommitTransaction(transaction));
			CloseHandle(transaction);
		}
		if (failures)
			return 1;
		printf("%lu\n", n);
		fflush(stdout);
	}
	return 0;
}

static void check_key(int i, const struct state *s)
{
	WCHAR name[60], class[20] = L"";
	DWORD value = 0, size = sizeof(value), data[500], j, len = 20;
	HKEY key;
	LONG ret;

	key_name(name, i, !s->renamed);
	CHECK(RegOpenKeyW(root, name, &key) == ERROR_FILE_NOT_FOUND, "key %d", i);
	key_name(name, i, s->renamed);
	ret = RegOpenKeyExW(root, name, 0, KEY_READ, &key);
	CHECK(ret == (s->exists ? 0 : ERROR_FILE_NOT_FOUND), "key %d: %ld", i, ret);
	if (ret)
		return;
	ret = RegGetValueW(key, NULL, L"value", RRF_RT_DWORD, NULL, &value, &size);
	CHECK(!ret && value == s->value, "key %d: %ld, %lu, not %lu", i, ret, value, s->value);
	size = sizeof(data);
	ret = RegGetValueW(key, NULL, L"extra", RRF_RT_REG_BINARY, NULL, data, &size);
	CHECK(ret == (s->extra ? 0 : ERROR_FILE_NOT_FOUND), "key %d: %ld", i, ret);
	if (!ret) {
		for (j = 0; j < 500 && data[j] == s->extra + j; j++) ;
		CHECK(size == sizeof(data) && j == 500, "key %d: %lu", i, j);
	}
	CHECK(!RegQueryInfoKeyW(key, class, &len, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL));
	check_security(key, i, s->security);
	CHECK(!wcscmp(class, s->has_class ? L"class" : L""), "key %d", i);
	RegCloseKey(key);
}

static void check_steps(DWORD last)
{
	DWORD n, done = 0, size = sizeof(done), keys = 0, count = 0;
	int i, unsure;

	RegGetValueW(root, NULL, L"step", RRF_RT_DWORD, NULL, &done, &size);
	CHECK(done >= last, "%lu steps left, %lu were done", done, last);
	for (n = 1; n <= done; n++)
		step(n, 0);
	unsure = ((done + 1) * 7) % KEYS;	/* the next step may have begun */
	if (in_transaction(done + 1))
		unsure = -1;
	for (i = 0; i < KEYS; i++) {
		if (i == unsure)
			continue;
		check_key(i, &states[i]);
		count += states[i].exists;
	}
	CHECK(!RegQueryInfoKeyW(root, NULL, NULL, NULL, &keys, NULL, NULL, NULL, NULL, NULL, NULL, NULL));
	CHECK(keys == count || (unsure >= 0 && keys == count + 1), "%lu keys, not %lu", keys, count);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		printf("regcrash: run by tests/regcrash.sh\n");
		return 0;
	}
	if (!strcmp(argv[1], "clean"))
		return RegDeleteTreeW(HKEY_CURRENT_USER, ROOT);
	CHECK(!RegCreateKeyW(HKEY_CURRENT_USER, ROOT, &root));
	if (!strcmp(argv[1], "write"))
		return write_steps(argc > 2 ? atoi(argv[2]) : 0);
	check_steps(argc > 2 ? atoi(argv[2]) : 0);
	return finish("regcrash");
}
