/*
 * Security descriptors of private objects: what a new object inherits from its parent, and what
 * changes when somebody sets a part of it. The results follow the documentation of
 * CreatePrivateObjectSecurityEx and "DACL for a New Object".
 */

#include <windows.h>
#include <sddl.h>
#include "wintest.h"

#ifndef SEF_DACL_AUTO_INHERIT
#define SEF_DACL_AUTO_INHERIT 0x01
#define SEF_SACL_AUTO_INHERIT 0x02
#define SEF_AVOID_PRIVILEGE_CHECK 0x08
#define SEF_AVOID_OWNER_CHECK 0x10
#define SEF_DEFAULT_OWNER_FROM_PARENT 0x20
#define SEF_DEFAULT_GROUP_FROM_PARENT 0x40
#endif
#ifndef SEF_MACL_NO_WRITE_UP
#define SEF_MACL_NO_WRITE_UP 0x100
#endif
#ifndef LABEL_SECURITY_INFORMATION
#define LABEL_SECURITY_INFORMATION 0x10
#endif

#define AVOID_CHECKS (SEF_AVOID_PRIVILEGE_CHECK | SEF_AVOID_OWNER_CHECK)
#define ALL_INFO (OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | SACL_SECURITY_INFORMATION)

static GENERIC_MAPPING mapping = { FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS };
static HANDLE token;

/* the ACEs of a directory of the usual kind */
static const char parent_sddl[] =
	"O:SYG:SYD:(A;OICI;GA;;;SY)(A;CI;FR;;;BU)(A;OI;FR;;;WD)(A;OICIIO;GA;;;CO)(A;OICINP;GR;;;AU)(A;;FA;;;BG)";

static PSECURITY_DESCRIPTOR make_sd(const char *sddl)
{
	PSECURITY_DESCRIPTOR sd = NULL;
	BOOL ret;

	if (!sddl)
		return NULL;
	ret = ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sd, NULL);
	CHECK(ret, "%s: error %lu", sddl, GetLastError());
	return sd;
}

static void check_sd(int line, PSECURITY_DESCRIPTOR sd, DWORD info, const char *expected)
{
	char *str = NULL;

	if (!ConvertSecurityDescriptorToStringSecurityDescriptorA(sd, SDDL_REVISION_1, info, &str, NULL))
		CHECK(0, "line %d: error %lu", line, GetLastError());
	else
		CHECK(!strcmp(str, expected), "line %d: got %s, expected %s", line, str, expected);
	LocalFree(str);
}

static void check_create(int line, const char *parent, const char *creator, BOOL container, DWORD flags,
			 DWORD info, const char *expected)
{
	PSECURITY_DESCRIPTOR parent_sd = make_sd(parent), creator_sd = make_sd(creator), sd = NULL;
	BOOL ret;

	ret = CreatePrivateObjectSecurityEx(parent_sd, creator_sd, &sd, NULL, container, flags | AVOID_CHECKS, token,
					    &mapping);
	CHECK(ret, "line %d: error %lu", line, GetLastError());
	if (ret) {
		SECURITY_DESCRIPTOR_CONTROL control = 0;
		DWORD revision;

		CHECK(IsValidSecurityDescriptor(sd), "line %d", line);
		CHECK(GetSecurityDescriptorControl(sd, &control, &revision) && (control & SE_SELF_RELATIVE),
		      "line %d: control %#x", line, control);
		check_sd(line, sd, info, expected);
		CHECK(DestroyPrivateObjectSecurity(&sd), "line %d: error %lu", line, GetLastError());
	}
	LocalFree(parent_sd);
	LocalFree(creator_sd);
}
#define check_dacl(parent, creator, container, flags, expected) \
	check_create(__LINE__, parent, creator, container, flags, DACL_SECURITY_INFORMATION, expected)

static void test_explicit(void)
{
	/* generic rights and the creator are replaced */
	check_create(__LINE__, NULL, "O:BAG:SYD:P(A;;GA;;;SY)(D;;GW;;;BG)(A;;GR;;;CO)(A;;GX;;;CG)", FALSE, 0,
		     OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
		     "O:BAG:SYD:P(A;;FA;;;SY)(D;;FW;;;BG)(A;;FR;;;BA)(A;;FX;;;SY)");
	/* the inheritable ones of a directory need both forms */
	check_dacl(NULL, "O:BAG:SYD:(A;OICI;GA;;;SY)(A;OICI;FR;;;WD)(A;CI;FR;;;CO)(A;OIIO;GR;;;BU)", TRUE, 0,
		   "D:(A;;FA;;;SY)(A;OICIIO;GA;;;SY)(A;OICI;FR;;;WD)(A;;FR;;;BA)(A;CIIO;FR;;;CO)(A;OIIO;GR;;;BU)");
	/* and files have none */
	check_dacl(NULL, "O:BAG:SYD:(A;OICI;GA;;;SY)(A;OICI;FR;;;WD)(A;OIIO;GR;;;BU)", FALSE, 0,
		   "D:(A;;FA;;;SY)(A;;FR;;;WD)");
	/* without automatic inheritance the parent doesn't matter */
	check_dacl(parent_sddl, "O:BAG:SYD:(A;;GA;;;SY)", TRUE, 0, "D:(A;;FA;;;SY)");
	/* everybody has access, or nobody */
	check_dacl(parent_sddl, "O:BAG:SYD:", TRUE, 0, "D:");
	check_dacl(parent_sddl, "O:BAG:SYD:NO_ACCESS_CONTROL", TRUE, 0, "D:NO_ACCESS_CONTROL");
}

static void test_inherited(void)
{
	check_dacl(parent_sddl, "O:BAG:SY", TRUE, 0,
		   "D:(A;;FA;;;SY)(A;OICIIO;GA;;;SY)(A;CI;FR;;;BU)(A;OIIO;FR;;;WD)(A;;FA;;;BA)(A;OICIIO;GA;;;CO)"
		   "(A;;FR;;;AU)");
	check_dacl(parent_sddl, "O:BAG:SY", FALSE, 0, "D:(A;;FA;;;SY)(A;;FR;;;WD)(A;;FA;;;BA)(A;;FR;;;AU)");
	check_dacl(parent_sddl, "O:BAG:SY", TRUE, SEF_DACL_AUTO_INHERIT,
		   "D:AI(A;ID;FA;;;SY)(A;OICIIOID;GA;;;SY)(A;CIID;FR;;;BU)(A;OIIOID;FR;;;WD)(A;ID;FA;;;BA)"
		   "(A;OICIIOID;GA;;;CO)(A;ID;FR;;;AU)");
	check_dacl(parent_sddl, "O:BAG:SY", FALSE, SEF_DACL_AUTO_INHERIT,
		   "D:AI(A;ID;FA;;;SY)(A;ID;FR;;;WD)(A;ID;FA;;;BA)(A;ID;FR;;;AU)");

	/* what the creator wants comes first */
	check_dacl(parent_sddl, "O:BAG:SYD:(D;;GW;;;BG)(A;ID;GA;;;WD)", FALSE, SEF_DACL_AUTO_INHERIT,
		   "D:AI(D;;FW;;;BG)(A;ID;FA;;;SY)(A;ID;FR;;;WD)(A;ID;FA;;;BA)(A;ID;FR;;;AU)");
	check_dacl(parent_sddl, "O:BAG:SYD:P(D;;GW;;;BG)", FALSE, SEF_DACL_AUTO_INHERIT, "D:PAI(D;;FW;;;BG)");

	/* the owner and the group of the parent */
	check_create(__LINE__, "O:WDG:BUD:(A;OI;GA;;;CO)(A;OI;GR;;;CG)", NULL, FALSE,
		     SEF_DEFAULT_OWNER_FROM_PARENT | SEF_DEFAULT_GROUP_FROM_PARENT,
		     OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
		     "O:WDG:BUD:(A;;FA;;;WD)(A;;FR;;;BU)");
}

/* ACEs for a type of objects apply only to these */
static void test_object_types(void)
{
	static const char *parent = "O:SYG:SYD:(OA;CI;GR;;12345678-1234-1234-1234-123456789abc;WD)(A;CI;GR;;;SY)";
	GUID type = { 0x12345678, 0x1234, 0x1234, { 0x12, 0x34, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc } };
	GUID other = { 0x12345679, 0x1234, 0x1234, { 0x12, 0x34, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc } };
	PSECURITY_DESCRIPTOR parent_sd = make_sd(parent), sd = NULL;
	GUID *types[2] = { &other, &type };
	ACL_SIZE_INFORMATION size;
	BOOL ret, present, defaulted;
	ACL *dacl;
	int i;

	for (i = 0; i < 3; i++) {
		if (i < 2)
			ret = CreatePrivateObjectSecurityEx(parent_sd, NULL, &sd, types[i], TRUE, AVOID_CHECKS, token,
							    &mapping);
		else
			ret = CreatePrivateObjectSecurityWithMultipleInheritance(parent_sd, NULL, &sd, types, 2, TRUE,
										 AVOID_CHECKS, token, &mapping);
		CHECK(ret, "%d: error %lu", i, GetLastError());
		if (!ret)
			continue;
		CHECK(GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present && dacl, "%d", i);
		CHECK(GetAclInformation(dacl, &size, sizeof(size), AclSizeInformation), "%d", i);
		/* the effective one and the one to inherit, for each */
		CHECK(size.AceCount == (i ? 4 : 3), "%d: %lu entries", i, size.AceCount);
		DestroyPrivateObjectSecurity(&sd);
	}
	LocalFree(parent_sd);
}

/* the token has values for everything that nobody specified */
static void test_token_defaults(void)
{
	char buffer[4096], owner[4096], group[4096];
	PSECURITY_DESCRIPTOR sd = NULL, parent_sd = make_sd("O:SYG:SYD:(A;;GA;;;WD)");
	SECURITY_DESCRIPTOR_CONTROL control;
	BOOL ret, present, defaulted;
	DWORD size, revision;
	ACL *dacl, *def;
	PSID sid;

	CHECK(GetTokenInformation(token, TokenDefaultDacl, buffer, sizeof(buffer), &size), "error %lu", GetLastError());
	CHECK(GetTokenInformation(token, TokenOwner, owner, sizeof(owner), &size), "error %lu", GetLastError());
	CHECK(GetTokenInformation(token, TokenPrimaryGroup, group, sizeof(group), &size), "error %lu", GetLastError());
	def = ((TOKEN_DEFAULT_DACL *)buffer)->DefaultDacl;

	ret = CreatePrivateObjectSecurity(parent_sd, NULL, &sd, FALSE, token, &mapping);
	CHECK(ret, "error %lu", GetLastError());
	if (!ret)
		goto done;
	CHECK(GetSecurityDescriptorOwner(sd, &sid, &defaulted) && EqualSid(sid, ((TOKEN_OWNER *)owner)->Owner), "");
	CHECK(GetSecurityDescriptorGroup(sd, &sid, &defaulted) &&
	      EqualSid(sid, ((TOKEN_PRIMARY_GROUP *)group)->PrimaryGroup), "");
	CHECK(GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present && dacl, "");
	CHECK(!dacl || dacl->AceCount == def->AceCount, "%d and %d entries", dacl->AceCount, def->AceCount);
	CHECK(GetSecurityDescriptorControl(sd, &control, &revision) && !(control & SE_SACL_PRESENT), "%#x", control);
	CHECK(DestroyPrivateObjectSecurity(&sd), "error %lu", GetLastError());

	/* that needs a token */
	SetLastError(0xdeadbeef);
	ret = CreatePrivateObjectSecurityEx(parent_sd, NULL, &sd, NULL, FALSE, AVOID_CHECKS, NULL, &mapping);
	CHECK(!ret && GetLastError() == ERROR_NO_TOKEN, "%d, error %lu", ret, GetLastError());
done:
	LocalFree(parent_sd);
}

static void test_labels(void)
{
	check_create(__LINE__, NULL, "O:BAG:SYS:(ML;;NW;;;LW)", FALSE, 0, LABEL_SECURITY_INFORMATION, "S:(ML;;NW;;;LW)");
	check_create(__LINE__, "O:SYG:SYS:(ML;OICI;NW;;;LW)", "O:BAG:SY", FALSE, 0, LABEL_SECURITY_INFORMATION,
		     "S:(ML;;NW;;;LW)");
	check_create(__LINE__, NULL, "O:BAG:SYS:(AU;SA;GA;;;WD)", FALSE, 0, SACL_SECURITY_INFORMATION,
		     "S:(AU;SA;FA;;;WD)");
}

static void check_set(int line, PSECURITY_DESCRIPTOR *sd, DWORD info, const char *new, DWORD flags, const char *expected)
{
	PSECURITY_DESCRIPTOR new_sd = make_sd(new);
	BOOL ret;

	if (flags)
		ret = SetPrivateObjectSecurityEx(info, new_sd, sd, flags | AVOID_CHECKS, &mapping, NULL);
	else
		ret = SetPrivateObjectSecurity(info, new_sd, sd, &mapping, NULL);
	CHECK(ret, "line %d: error %lu", line, GetLastError());
	check_sd(line, *sd, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, expected);
	LocalFree(new_sd);
}

static void test_set(void)
{
	PSECURITY_DESCRIPTOR parent_sd = make_sd("O:SYG:SYD:(A;OICI;GA;;;SY)"), creator_sd = make_sd("O:BAG:BAD:(A;;GR;;;WD)");
	PSECURITY_DESCRIPTOR sd = NULL;
	char buffer[1024];
	DWORD size;
	BOOL ret;

	ret = CreatePrivateObjectSecurityEx(parent_sd, creator_sd, &sd, NULL, TRUE, AVOID_CHECKS | SEF_DACL_AUTO_INHERIT,
					    token, &mapping);
	CHECK(ret, "error %lu", GetLastError());
	if (!ret)
		return;

	check_set(__LINE__, &sd, OWNER_SECURITY_INFORMATION, "O:SYG:WDD:", 0,
		  "O:SYG:BAD:AI(A;;FR;;;WD)(A;ID;FA;;;SY)(A;OICIIOID;GA;;;SY)");
	check_set(__LINE__, &sd, GROUP_SECURITY_INFORMATION, "O:WDG:BUD:", 0,
		  "O:SYG:BUD:AI(A;;FR;;;WD)(A;ID;FA;;;SY)(A;OICIIOID;GA;;;SY)");
	/* the inherited ones stay */
	check_set(__LINE__, &sd, DACL_SECURITY_INFORMATION, "O:WDG:WDD:(A;;GW;;;BA)(A;;GX;;;CO)", SEF_DACL_AUTO_INHERIT,
		  "O:SYG:BUD:AI(A;;FW;;;BA)(A;;FX;;;SY)(A;ID;FA;;;SY)(A;OICIIOID;GA;;;SY)");
	/* or not */
	check_set(__LINE__, &sd, DACL_SECURITY_INFORMATION, "O:WDG:WDD:P(A;;GA;;;SY)(A;;GA;;;BA)", 0,
		  "O:SYG:BUD:P(A;;FA;;;SY)(A;;FA;;;BA)");

	SetLastError(0xdeadbeef);
	size = 0;
	ret = GetPrivateObjectSecurity(sd, ALL_INFO, buffer, 0, &size);
	CHECK(!ret && GetLastError() == ERROR_INSUFFICIENT_BUFFER && size && size <= sizeof(buffer), "%d, error %lu, size %lu",
	      ret, GetLastError(), size);
	ret = GetPrivateObjectSecurity(sd, ALL_INFO, buffer, sizeof(buffer), &size);
	CHECK(ret, "error %lu", GetLastError());
	check_sd(__LINE__, buffer, DACL_SECURITY_INFORMATION | OWNER_SECURITY_INFORMATION, "O:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)");

	DestroyPrivateObjectSecurity(&sd);
	LocalFree(parent_sd);
	LocalFree(creator_sd);
}

static void check_convert(int line, const char *parent, const char *current, BOOL container, const char *expected)
{
	PSECURITY_DESCRIPTOR parent_sd = make_sd(parent), current_sd = make_sd(current), sd = NULL;
	BOOL ret = ConvertToAutoInheritPrivateObjectSecurity(parent_sd, current_sd, &sd, NULL, container, &mapping);

	CHECK(ret, "line %d: error %lu", line, GetLastError());
	if (ret) {
		check_sd(line, sd, DACL_SECURITY_INFORMATION, expected);
		DestroyPrivateObjectSecurity(&sd);
	}
	LocalFree(parent_sd);
	LocalFree(current_sd);
}

static void test_convert(void)
{
	/* the entry from the parent gets to the end */
	check_convert(__LINE__, "O:SYG:SYD:(A;OICI;FA;;;SY)", "O:BAG:SYD:(A;;FA;;;SY)(A;;FR;;;WD)", FALSE,
		      "D:AI(A;;FR;;;WD)(A;ID;FA;;;SY)");
	/* nothing is from there */
	check_convert(__LINE__, "O:SYG:SYD:(A;OICI;FA;;;SY)", "O:BAG:SYD:(A;;FR;;;WD)", FALSE, "D:PAI(A;;FR;;;WD)");
	/* a different order would change the meaning */
	check_convert(__LINE__, "O:SYG:SYD:(A;OICI;FA;;;SY)", "O:BAG:SYD:(A;;FA;;;SY)(D;;FR;;;WD)", FALSE,
		      "D:PAI(A;;FA;;;SY)(D;;FR;;;WD)");
}

int main(void)
{
	BOOL ret = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &token);

	CHECK(ret, "error %lu", GetLastError());
	RUN(test_explicit);
	RUN(test_inherited);
	RUN(test_object_types);
	RUN(test_token_defaults);
	RUN(test_labels);
	RUN(test_set);
	RUN(test_convert);
	CloseHandle(token);
	return finish("objsec");
}
