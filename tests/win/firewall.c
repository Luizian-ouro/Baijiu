/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * The objects for the firewall: rules and what the older interfaces make of them.  They only keep what the
 * programs want, Linux's own firewall is the one that filters.
 */
#define COBJMACROS
#define INITGUID
#include <winsock2.h>
#include <windows.h>
#include <netfw.h>
#include <stdio.h>
#include <stdlib.h>
#include "wintest.h"

#define KEY "SYSTEM\\CurrentControlSet\\Services\\SharedAccess\\Parameters\\FirewallPolicy"
#define NOT_FOUND HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)

static INetFwPolicy2 *policy;
static INetFwRules *rules;
static WCHAR program[MAX_PATH];

static BSTR str(const WCHAR *s)
{
	return SysAllocString(s);	/* never mind the memory */
}

/* does the text have this field? */
static int has(const WCHAR *text, const WCHAR *field)
{
	WCHAR buf[200];

	swprintf(buf, 200, L"|%ls|", field);
	return wcsstr(text, buf) != NULL;
}

/* the text of the first rule with a name in the registry */
static int stored(const WCHAR *name, WCHAR *text, DWORD size)
{
	WCHAR value[256], field[256];
	DWORD i, len, bytes, type;
	int found = 0;
	HKEY key;

	swprintf(field, 256, L"Name=%ls", name);
	*text = 0;
	if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, KEY "\\FirewallRules", 0, KEY_READ | KEY_WOW64_64KEY, &key))
		return 0;
	for (i = 0; !found; i++) {
		len = 256;
		bytes = size;
		if (RegEnumValueW(key, i, value, &len, NULL, &type, (BYTE *)text, &bytes))
			break;
		found = type == REG_SZ && has(text, field);
	}
	RegCloseKey(key);
	return found;
}

static INetFwRule *new_rule(const WCHAR *name)
{
	INetFwRule *rule = NULL;
	HRESULT hr;

	hr = CoCreateInstance(&CLSID_NetFwRule, NULL, CLSCTX_INPROC_SERVER, &IID_INetFwRule, (void **)&rule);
	CHECK(hr == S_OK, "%#lx", hr);
	if (name)
		CHECK((hr = INetFwRule_put_Name(rule, str(name))) == S_OK, "%#lx", hr);
	return rule;
}

static int same(const WCHAR *a, const WCHAR *b)
{
	return a && b ? !wcscmp(a, b) : a == b;
}

#define STRING(rule, prop, expected) do { \
	BSTR value = NULL; \
	HRESULT hr = INetFwRule_get_##prop(rule, &value); \
	CHECK(hr == S_OK && same(value, expected), #prop ": %#lx %ls", hr, value ? value : L"(none)"); \
	SysFreeString(value); \
} while (0)

#define NUMBER(rule, type, prop, expected) do { \
	type value = 0x55; \
	HRESULT hr = INetFwRule_get_##prop(rule, &value); \
	CHECK(hr == S_OK && value == (expected), #prop ": %#lx %#lx", hr, (long)value); \
} while (0)

#define PUT(rule, prop, value, expected) do { \
	HRESULT hr = INetFwRule_put_##prop(rule, value); \
	CHECK(hr == (expected), #prop ": %#lx", hr); \
} while (0)

static void test_defaults(void)
{
	INetFwRule *rule = new_rule(NULL);
	INetFwRule3 *rule3;
	HRESULT hr;
	VARIANT var;

	STRING(rule, Name, NULL);
	STRING(rule, Description, NULL);
	STRING(rule, ApplicationName, NULL);
	STRING(rule, ServiceName, NULL);
	STRING(rule, Grouping, NULL);
	STRING(rule, LocalAddresses, L"*");
	STRING(rule, RemoteAddresses, L"*");
	STRING(rule, InterfaceTypes, L"All");
	NUMBER(rule, LONG, Protocol, 256);
	NUMBER(rule, NET_FW_RULE_DIRECTION, Direction, NET_FW_RULE_DIR_IN);
	NUMBER(rule, NET_FW_ACTION, Action, NET_FW_ACTION_ALLOW);
	NUMBER(rule, LONG, Profiles, NET_FW_PROFILE2_ALL);
	NUMBER(rule, VARIANT_BOOL, Enabled, VARIANT_FALSE);
	NUMBER(rule, VARIANT_BOOL, EdgeTraversal, VARIANT_FALSE);
	VariantInit(&var);
	CHECK((hr = INetFwRule_get_Interfaces(rule, &var)) == S_OK && V_VT(&var) == VT_EMPTY, "%#lx %d", hr, V_VT(&var));

	hr = INetFwRule_QueryInterface(rule, &IID_INetFwRule3, (void **)&rule3);
	CHECK(hr == S_OK, "%#lx", hr);
	INetFwRule3_Release(rule3);

	/* no name */
	CHECK((hr = INetFwRules_Add(rules, rule)) == E_INVALIDARG, "%#lx", hr);
	INetFwRule_Release(rule);
}

static void test_values(void)
{
	INetFwRule *rule = new_rule(L"lsw values");

	/* ports only exist once the protocol is known */
	PUT(rule, LocalPorts, str(L"80"), E_INVALIDARG);
	PUT(rule, Protocol, 6, S_OK);
	STRING(rule, LocalPorts, L"*");
	PUT(rule, LocalPorts, str(L"80, 443,5000-5010"), S_OK);
	STRING(rule, LocalPorts, L"80,443,5000-5010");
	PUT(rule, LocalPorts, str(L"70000"), E_INVALIDARG);
	PUT(rule, LocalPorts, str(L"10-5"), E_INVALIDARG);
	PUT(rule, LocalPorts, str(L"http"), E_INVALIDARG);
	STRING(rule, LocalPorts, L"80,443,5000-5010");
	PUT(rule, LocalPorts, str(L"RPC"), S_OK);
	STRING(rule, LocalPorts, L"RPC");
	PUT(rule, RemotePorts, str(L"1024-65535"), S_OK);
	PUT(rule, IcmpTypesAndCodes, str(L"8:*"), E_INVALIDARG);

	PUT(rule, Protocol, 1, S_OK);
	STRING(rule, LocalPorts, NULL);
	PUT(rule, IcmpTypesAndCodes, str(L"8:*,3:4"), S_OK);
	STRING(rule, IcmpTypesAndCodes, L"8:*,3:4");
	PUT(rule, Protocol, 300, E_INVALIDARG);

	PUT(rule, RemoteAddresses, str(L"LocalSubnet,10.1.2.3,192.168.1.0/24,172.16.0.0/255.240.0.0,1.1.1.1-1.1.1.9"), S_OK);
	STRING(rule, RemoteAddresses, L"LocalSubnet,10.1.2.3/255.255.255.255,192.168.1.0/255.255.255.0,"
	       L"172.16.0.0/255.240.0.0,1.1.1.1-1.1.1.9");
	PUT(rule, RemoteAddresses, str(L"fe80::/10,2001:db8::1"), S_OK);
	STRING(rule, RemoteAddresses, L"fe80::/10,2001:db8::1/128");
	PUT(rule, RemoteAddresses, str(L"300.1.2.3"), E_INVALIDARG);
	PUT(rule, RemoteAddresses, str(L"1.2.3.4/33"), E_INVALIDARG);
	PUT(rule, RemoteAddresses, str(L"*"), S_OK);
	STRING(rule, RemoteAddresses, L"*");

	PUT(rule, InterfaceTypes, str(L"Lan,Wireless"), S_OK);
	STRING(rule, InterfaceTypes, L"Lan,Wireless");
	PUT(rule, InterfaceTypes, str(L"Tunnel"), E_INVALIDARG);
	PUT(rule, Name, str(L"a|b"), E_INVALIDARG);
	PUT(rule, Direction, 3, E_INVALIDARG);
	PUT(rule, Action, 2, E_INVALIDARG);
	INetFwRule_Release(rule);
}

static LONG count_rules(void)
{
	LONG count = -1;
	HRESULT hr = INetFwRules_get_Count(rules, &count);

	CHECK(hr == S_OK && count >= 0, "%#lx %ld", hr, count);
	return count;
}

/* a new collection for each look */
static INetFwRule *find(const WCHAR *name, HRESULT expected)
{
	INetFwPolicy2 *other;
	INetFwRules *list;
	INetFwRule *rule = NULL;
	HRESULT hr;

	CoCreateInstance(&CLSID_NetFwPolicy2, NULL, CLSCTX_INPROC_SERVER, &IID_INetFwPolicy2, (void **)&other);
	INetFwPolicy2_get_Rules(other, &list);
	hr = INetFwRules_Item(list, str(name), &rule);
	CHECK(hr == expected && (hr == S_OK) == (rule != NULL), "%#lx %p", hr, rule);
	INetFwRules_Release(list);
	INetFwPolicy2_Release(other);
	return rule;
}

static int enumerate(IUnknown *unk, const WCHAR *name)
{
	IEnumVARIANT *list;
	int found = 0;
	VARIANT var;
	ULONG n;

	CHECK(IUnknown_QueryInterface(unk, &IID_IEnumVARIANT, (void **)&list) == S_OK);
	IUnknown_Release(unk);
	while (IEnumVARIANT_Next(list, 1, &var, &n) == S_OK) {
		INetFwRule *rule;
		BSTR str = NULL;

		CHECK(n == 1 && V_VT(&var) == VT_DISPATCH, "%lu %d", n, V_VT(&var));
		IDispatch_QueryInterface(V_DISPATCH(&var), &IID_INetFwRule, (void **)&rule);
		INetFwRule_get_Name(rule, &str);
		found += str && !wcscmp(str, name);
		SysFreeString(str);
		INetFwRule_Release(rule);
		VariantClear(&var);
	}
	IEnumVARIANT_Release(list);
	return found;
}

static void test_rules(void)
{
	LONG count = count_rules();
	INetFwRule *rule, *copy;
	WCHAR text[2000];
	VARIANT_BOOL enabled;
	IUnknown *unk;
	HRESULT hr;

	rule = new_rule(L"lsw rule");
	PUT(rule, Description, str(L"one of the test"), S_OK);
	PUT(rule, ApplicationName, str(program), S_OK);
	PUT(rule, Protocol, 17, S_OK);
	PUT(rule, LocalPorts, str(L"1194,2000-2010"), S_OK);
	PUT(rule, RemoteAddresses, str(L"LocalSubnet,10.0.0.0/8"), S_OK);
	PUT(rule, Profiles, NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_DOMAIN, S_OK);
	PUT(rule, Grouping, str(L"lsw group"), S_OK);
	PUT(rule, Action, NET_FW_ACTION_BLOCK, S_OK);
	PUT(rule, Enabled, VARIANT_TRUE, S_OK);
	CHECK(!stored(L"lsw rule", text, sizeof(text)));
	CHECK((hr = INetFwRules_Add(rules, rule)) == S_OK, "%#lx", hr);
	CHECK(count_rules() == count + 1);

	CHECK(stored(L"lsw rule", text, sizeof(text)));
	CHECK(!wcsncmp(text, L"v2.", 3) && has(text, L"Action=Block") && has(text, L"Active=TRUE") && has(text, L"Dir=In") &&
	      has(text, L"Protocol=17") && has(text, L"Profile=Domain") && has(text, L"Profile=Private") &&
	      !has(text, L"Profile=Public") && has(text, L"LPort=1194") && has(text, L"LPort2_10=2000-2010") &&
	      has(text, L"RA4=LocalSubnet") && has(text, L"RA6=LocalSubnet") && has(text, L"RA4=10.0.0.0/255.0.0.0") &&
	      has(text, L"Desc=one of the test") && has(text, L"EmbedCtxt=lsw group"), "%ls", text);

	if ((copy = find(L"LSW rule", S_OK))) {
		STRING(copy, Name, L"lsw rule");
		STRING(copy, Description, L"one of the test");
		STRING(copy, ApplicationName, program);
		STRING(copy, LocalPorts, L"1194,2000-2010");
		STRING(copy, RemoteAddresses, L"LocalSubnet,10.0.0.0/255.0.0.0");
		STRING(copy, Grouping, L"lsw group");
		NUMBER(copy, LONG, Protocol, 17);
		NUMBER(copy, LONG, Profiles, NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_DOMAIN);
		NUMBER(copy, NET_FW_ACTION, Action, NET_FW_ACTION_BLOCK);
		NUMBER(copy, VARIANT_BOOL, Enabled, VARIANT_TRUE);
		/* a rule that is in the list changes at once */
		PUT(copy, Enabled, VARIANT_FALSE, S_OK);
		PUT(copy, LocalPorts, str(L"5000"), S_OK);
		CHECK(stored(L"lsw rule", text, sizeof(text)) && has(text, L"Active=FALSE") && has(text, L"LPort=5000") &&
		      !has(text, L"LPort=1194"), "%ls", text);
		CHECK(count_rules() == count + 1);
		INetFwRule_Release(copy);
	}

	CHECK((hr = INetFwRules_get__NewEnum(rules, &unk)) == S_OK, "%#lx", hr);
	CHECK(enumerate(unk, L"lsw rule") == 1);

	/* groups */
	enabled = 1;
	hr = INetFwPolicy2_IsRuleGroupEnabled(policy, NET_FW_PROFILE2_PRIVATE, str(L"lsw group"), &enabled);
	CHECK(hr == S_OK && enabled == VARIANT_FALSE, "%#lx %d", hr, enabled);
	CHECK((hr = INetFwPolicy2_EnableRuleGroup(policy, NET_FW_PROFILE2_ALL, str(L"lsw group"), VARIANT_TRUE)) == S_OK, "%#lx", hr);
	hr = INetFwPolicy2_IsRuleGroupEnabled(policy, NET_FW_PROFILE2_PRIVATE, str(L"lsw group"), &enabled);
	CHECK(hr == S_OK && enabled == VARIANT_TRUE, "%#lx %d", hr, enabled);
	CHECK(stored(L"lsw rule", text, sizeof(text)) && has(text, L"Active=TRUE"), "%ls", text);

	/* names needn't be unique, and one goes at a time */
	copy = new_rule(L"lsw rule");
	CHECK((hr = INetFwRules_Add(rules, copy)) == S_OK, "%#lx", hr);
	INetFwRule_Release(copy);
	CHECK(count_rules() == count + 2);
	CHECK((hr = INetFwRules_Remove(rules, str(L"lsw rule"))) == S_OK, "%#lx", hr);
	CHECK(count_rules() == count + 1);
	CHECK((hr = INetFwRules_Remove(rules, str(L"lsw rule"))) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwRules_Remove(rules, str(L"lsw rule"))) == S_OK, "%#lx", hr);
	CHECK(count_rules() == count);
	find(L"lsw rule", NOT_FOUND);
	INetFwRule_Release(rule);
}

/* all interface names of the system */
static void test_interfaces(void)
{
	INetFwRule *rule = new_rule(L"lsw interfaces");
	VARIANT var, item;
	SAFEARRAY *array;
	HRESULT hr;
	LONG i = 0;

	array = SafeArrayCreateVector(VT_VARIANT, 0, 1);
	V_VT(&item) = VT_BSTR;
	V_BSTR(&item) = str(L"no such interface");
	SafeArrayPutElement(array, &i, &item);
	V_VT(&var) = VT_ARRAY | VT_VARIANT;
	V_ARRAY(&var) = array;
	CHECK((hr = INetFwRule_put_Interfaces(rule, var)) == E_INVALIDARG, "%#lx", hr);
	VariantClear(&var);
	CHECK((hr = INetFwRule_put_Interfaces(rule, var)) == S_OK, "%#lx", hr);
	INetFwRule_Release(rule);
}

static void test_profiles(void)
{
	VARIANT_BOOL old, value = 1;
	NET_FW_MODIFY_STATE state = 9;
	INetFwServiceRestriction *restriction;
	INetFwRules *other;
	NET_FW_ACTION action = 9;
	LONG types = 0;
	HRESULT hr;

	hr = INetFwPolicy2_get_CurrentProfileTypes(policy, &types);
	CHECK(hr == S_OK && types && !(types & ~7), "%#lx %#lx", hr, types);
	CHECK((hr = INetFwPolicy2_get_LocalPolicyModifyState(policy, &state)) == S_OK && !state, "%#lx %d", hr, state);

	CHECK((hr = INetFwPolicy2_get_FirewallEnabled(policy, NET_FW_PROFILE2_DOMAIN, &old)) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwPolicy2_put_FirewallEnabled(policy, NET_FW_PROFILE2_DOMAIN, VARIANT_TRUE)) == S_OK, "%#lx", hr);
	hr = INetFwPolicy2_get_FirewallEnabled(policy, NET_FW_PROFILE2_DOMAIN, &value);
	CHECK(hr == S_OK && value == VARIANT_TRUE, "%#lx %d", hr, value);
	CHECK((hr = INetFwPolicy2_put_FirewallEnabled(policy, NET_FW_PROFILE2_DOMAIN, old)) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwPolicy2_get_FirewallEnabled(policy, NET_FW_PROFILE2_ALL, &value)) == E_INVALIDARG, "%#lx", hr);

	hr = INetFwPolicy2_get_DefaultInboundAction(policy, NET_FW_PROFILE2_PUBLIC, &action);
	/* "block" on Windows, but not here */
	CHECK(hr == S_OK && (action == NET_FW_ACTION_BLOCK || action == NET_FW_ACTION_ALLOW), "%#lx %d", hr, action);
	hr = INetFwPolicy2_get_DefaultOutboundAction(policy, NET_FW_PROFILE2_PUBLIC, &action);
	CHECK(hr == S_OK && action == NET_FW_ACTION_ALLOW, "%#lx %d", hr, action);
	hr = INetFwPolicy2_get_BlockAllInboundTraffic(policy, NET_FW_PROFILE2_PRIVATE, &value);
	CHECK(hr == S_OK && value == VARIANT_FALSE, "%#lx %d", hr, value);

	CHECK((hr = INetFwPolicy2_get_ServiceRestriction(policy, &restriction)) == S_OK, "%#lx", hr);
	hr = INetFwServiceRestriction_ServiceRestricted(restriction, str(L"Spooler"), str(L"spoolsv.exe"), &value);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK((hr = INetFwServiceRestriction_get_Rules(restriction, &other)) == S_OK && other != rules, "%#lx", hr);
	INetFwRules_Release(other);
	INetFwServiceRestriction_Release(restriction);
}

/* what installers did before Windows Vista, and many still do */
static void test_old(void)
{
	INetFwAuthorizedApplications *apps;
	INetFwAuthorizedApplication *app;
	INetFwOpenPorts *ports;
	INetFwOpenPort *port;
	INetFwProfile *profile;
	INetFwPolicy *local;
	INetFwMgr *manager;
	NET_FW_PROFILE_TYPE type;
	NET_FW_SCOPE scope;
	NET_FW_IP_PROTOCOL protocol;
	VARIANT_BOOL enabled;
	WCHAR text[2000];
	LONG count, num, all = count_rules();
	IUnknown *unk;
	HRESULT hr;
	BSTR name;

	hr = CoCreateInstance(&CLSID_NetFwMgr, NULL, CLSCTX_INPROC_SERVER, &IID_INetFwMgr, (void **)&manager);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = INetFwMgr_get_CurrentProfileType(manager, &type);
	CHECK(hr == S_OK && type == NET_FW_PROFILE_STANDARD, "%#lx %d", hr, type);
	CHECK((hr = INetFwMgr_get_LocalPolicy(manager, &local)) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwPolicy_GetProfileByType(local, NET_FW_PROFILE_DOMAIN, &profile)) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwProfile_get_Type(profile, &type)) == S_OK && type == NET_FW_PROFILE_DOMAIN, "%#lx %d", hr, type);
	INetFwProfile_Release(profile);
	CHECK((hr = INetFwPolicy_get_CurrentProfile(local, &profile)) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwProfile_get_FirewallEnabled(profile, &enabled)) == S_OK, "%#lx", hr);

	/* programs */
	CHECK((hr = INetFwProfile_get_AuthorizedApplications(profile, &apps)) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwAuthorizedApplications_get_Count(apps, &count)) == S_OK, "%#lx", hr);
	app = (void *)1;
	hr = INetFwAuthorizedApplications_Item(apps, str(program), &app);
	CHECK(hr == NOT_FOUND && !app, "%#lx %p", hr, app);

	hr = CoCreateInstance(&CLSID_NetFwAuthorizedApplication, NULL, CLSCTX_INPROC_SERVER,
			      &IID_INetFwAuthorizedApplication, (void **)&app);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK((hr = INetFwAuthorizedApplications_Add(apps, app)) == E_INVALIDARG, "%#lx", hr);
	CHECK((hr = INetFwAuthorizedApplication_put_ProcessImageFileName(app, str(program))) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwAuthorizedApplication_put_Name(app, str(L"lsw program"))) == S_OK, "%#lx", hr);
	hr = INetFwAuthorizedApplication_get_Enabled(app, &enabled);
	CHECK(hr == S_OK && enabled == VARIANT_TRUE, "%#lx %d", hr, enabled);
	hr = INetFwAuthorizedApplication_get_Scope(app, &scope);
	CHECK(hr == S_OK && scope == NET_FW_SCOPE_ALL, "%#lx %d", hr, scope);
	CHECK((hr = INetFwAuthorizedApplication_put_Scope(app, NET_FW_SCOPE_LOCAL_SUBNET)) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwAuthorizedApplications_Add(apps, app)) == S_OK, "%#lx", hr);
	INetFwAuthorizedApplication_Release(app);
	CHECK((hr = INetFwAuthorizedApplications_get_Count(apps, &num)) == S_OK && num == count + 1, "%#lx %ld", hr, num);
	CHECK(count_rules() == all + 2);	/* TCP and UDP */
	CHECK(stored(L"lsw program", text, sizeof(text)) && has(text, L"RA4=LocalSubnet") && has(text, L"Active=TRUE") &&
	      has(text, L"Dir=In") && has(text, L"Action=Allow"), "%ls", text);

	if ((hr = INetFwAuthorizedApplications_Item(apps, str(program), &app)) == S_OK) {
		name = NULL;
		hr = INetFwAuthorizedApplication_get_Name(app, &name);
		CHECK(hr == S_OK && name && !wcscmp(name, L"lsw program"), "%#lx %ls", hr, name);
		SysFreeString(name);
		hr = INetFwAuthorizedApplication_get_Scope(app, &scope);
		CHECK(hr == S_OK && scope == NET_FW_SCOPE_LOCAL_SUBNET, "%#lx %d", hr, scope);
		CHECK((hr = INetFwAuthorizedApplication_put_Enabled(app, VARIANT_FALSE)) == S_OK, "%#lx", hr);
		CHECK(stored(L"lsw program", text, sizeof(text)) && has(text, L"Active=FALSE"), "%ls", text);
		CHECK(count_rules() == all + 2);
		INetFwAuthorizedApplication_Release(app);
	} else
		CHECK(0, "%#lx", hr);
	CHECK((hr = INetFwAuthorizedApplications_get__NewEnum(apps, &unk)) == S_OK, "%#lx", hr);
	IUnknown_Release(unk);
	CHECK((hr = INetFwAuthorizedApplications_Remove(apps, str(program))) == S_OK, "%#lx", hr);
	CHECK(count_rules() == all);
	INetFwAuthorizedApplications_Release(apps);

	/* ports */
	CHECK((hr = INetFwProfile_get_GloballyOpenPorts(profile, &ports)) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwOpenPorts_Item(ports, 47811, NET_FW_IP_PROTOCOL_UDP, &port)) == NOT_FOUND, "%#lx", hr);
	hr = CoCreateInstance(&CLSID_NetFwOpenPort, NULL, CLSCTX_INPROC_SERVER, &IID_INetFwOpenPort, (void **)&port);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK((hr = INetFwOpenPort_get_Protocol(port, &protocol)) == S_OK && protocol == NET_FW_IP_PROTOCOL_TCP, "%#lx %d", hr, protocol);
	CHECK((hr = INetFwOpenPort_put_Name(port, str(L"lsw port"))) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwOpenPort_put_Protocol(port, NET_FW_IP_PROTOCOL_UDP)) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwOpenPort_put_Port(port, 70000)) == E_INVALIDARG, "%#lx", hr);
	CHECK((hr = INetFwOpenPort_put_Port(port, 47811)) == S_OK, "%#lx", hr);
	CHECK((hr = INetFwOpenPorts_Add(ports, port)) == S_OK, "%#lx", hr);
	INetFwOpenPort_Release(port);
	CHECK(count_rules() == all + 1);
	CHECK(stored(L"lsw port", text, sizeof(text)) && has(text, L"Protocol=17") && has(text, L"LPort=47811"), "%ls", text);
	CHECK((hr = INetFwOpenPorts_Item(ports, 47811, NET_FW_IP_PROTOCOL_TCP, &port)) == NOT_FOUND, "%#lx", hr);
	if ((hr = INetFwOpenPorts_Item(ports, 47811, NET_FW_IP_PROTOCOL_UDP, &port)) == S_OK) {
		CHECK((hr = INetFwOpenPort_get_Port(port, &num)) == S_OK && num == 47811, "%#lx %ld", hr, num);
		INetFwOpenPort_Release(port);
	} else
		CHECK(0, "%#lx", hr);
	CHECK((hr = INetFwOpenPorts_Remove(ports, 47811, NET_FW_IP_PROTOCOL_UDP)) == S_OK, "%#lx", hr);
	CHECK(count_rules() == all);
	INetFwOpenPorts_Release(ports);
	INetFwProfile_Release(profile);
	INetFwPolicy_Release(local);
	INetFwMgr_Release(manager);
}

/* names instead of functions, as scripts do it */
static const IID none;

static HRESULT call(IDispatch *disp, WORD flags, const WCHAR *name, VARIANT *arg, VARIANT *result)
{
	DISPID id, put = DISPID_PROPERTYPUT;
	DISPPARAMS params = { arg, &put, arg != NULL, flags == DISPATCH_PROPERTYPUT };
	HRESULT hr;

	hr = IDispatch_GetIDsOfNames(disp, &none, (WCHAR **)&name, 1, LOCALE_USER_DEFAULT, &id);
	if (hr)
		return hr;
	return IDispatch_Invoke(disp, id, &none, LOCALE_USER_DEFAULT, flags, &params, result, NULL, NULL);
}

static void test_script(void)
{
	static const WCHAR *const names[] = { L"Name", L"Protocol", L"LocalPorts", L"Enabled", L"EdgeTraversalOptions" };
	VARIANT values[5], var, list;
	WCHAR text[2000];
	IDispatch *rule;
	HRESULT hr;
	CLSID clsid;
	int i;

	CHECK((hr = CLSIDFromProgID(L"HNetCfg.FWRule", &clsid)) == S_OK, "%#lx", hr);
	hr = CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &IID_IDispatch, (void **)&rule);
	CHECK(hr == S_OK, "%#lx", hr);
	V_VT(&values[0]) = VT_BSTR;
	V_BSTR(&values[0]) = str(L"lsw script");
	V_VT(&values[1]) = VT_I2;
	V_I2(&values[1]) = 6;
	V_VT(&values[2]) = VT_BSTR;
	V_BSTR(&values[2]) = str(L"8080");
	V_VT(&values[3]) = VT_BOOL;
	V_BOOL(&values[3]) = VARIANT_TRUE;
	V_VT(&values[4]) = VT_I2;
	V_I2(&values[4]) = 2;
	for (i = 0; i < 5; i++)
		CHECK((hr = call(rule, DISPATCH_PROPERTYPUT, names[i], &values[i], NULL)) == S_OK, "%ls: %#lx", names[i], hr);
	VariantInit(&var);
	hr = call(rule, DISPATCH_PROPERTYGET, L"LocalPorts", NULL, &var);
	CHECK(hr == S_OK && V_VT(&var) == VT_BSTR && !wcscmp(V_BSTR(&var), L"8080"), "%#lx %d", hr, V_VT(&var));

	VariantInit(&list);
	hr = call((IDispatch *)policy, DISPATCH_PROPERTYGET, L"Rules", NULL, &list);
	CHECK(hr == S_OK && V_VT(&list) == VT_DISPATCH, "%#lx %d", hr, V_VT(&list));
	V_VT(&var) = VT_DISPATCH;
	V_DISPATCH(&var) = rule;
	CHECK((hr = call(V_DISPATCH(&list), DISPATCH_METHOD, L"Add", &var, NULL)) == S_OK, "%#lx", hr);
	CHECK(stored(L"lsw script", text, sizeof(text)) && has(text, L"LPort=8080") && has(text, L"Defer=App"), "%ls", text);
	CHECK((hr = call(V_DISPATCH(&list), DISPATCH_METHOD, L"Remove", &values[0], NULL)) == S_OK, "%#lx", hr);
	CHECK(!stored(L"lsw script", text, sizeof(text)));
	VariantClear(&list);
	IDispatch_Release(rule);
}

/* what installers and VPN programs run */
static void test_netsh(void)
{
	LONG count = count_rules();
	WCHAR text[2000];
	int ret;

	ret = system("netsh advfirewall firewall add rule name=\"lsw netsh\" dir=in action=allow protocol=TCP "
		     "localport=8080,9000-9010 remoteip=10.0.0.0/8 profile=private,public > NUL");
	CHECK(!ret, "%d", ret);
	CHECK(stored(L"lsw netsh", text, sizeof(text)) && has(text, L"Active=TRUE") && has(text, L"Protocol=6") &&
	      has(text, L"LPort=8080") && has(text, L"LPort2_10=9000-9010") && has(text, L"RA4=10.0.0.0/255.0.0.0") &&
	      has(text, L"Profile=Private") && !has(text, L"Profile=Domain"), "%ls", text);
	ret = system("netsh advfirewall firewall add rule name=\"lsw netsh\" dir=out action=block program=C:\\x.exe > NUL");
	CHECK(!ret && count_rules() == count + 2, "%d", ret);
	ret = system("netsh advfirewall firewall show rule name=\"lsw netsh\" | findstr /c:\"9000-9010\" > NUL");
	CHECK(!ret, "%d", ret);
	ret = system("netsh advfirewall firewall set rule name=\"lsw netsh\" dir=in new enable=no > NUL");
	CHECK(!ret, "%d", ret);
	/* only the one with these parameters */
	ret = system("netsh advfirewall firewall delete rule name=\"lsw netsh\" dir=out > NUL");
	CHECK(!ret && count_rules() == count + 1, "%d", ret);
	CHECK(stored(L"lsw netsh", text, sizeof(text)) && has(text, L"Active=FALSE") && has(text, L"Dir=In"), "%ls", text);
	ret = system("netsh advfirewall firewall delete rule name=\"lsw netsh\" > NUL");
	CHECK(!ret && count_rules() == count, "%d", ret);
	ret = system("netsh advfirewall firewall delete rule name=\"lsw netsh\" > NUL");
	CHECK(ret == 1, "%d", ret);

	ret = system("netsh firewall add allowedprogram C:\\lsw\\app.exe \"lsw old\" ENABLE > NUL");
	CHECK(!ret && stored(L"lsw old", text, sizeof(text)) && has(text, L"App=C:\\lsw\\app.exe"), "%d %ls", ret, text);
	ret = system("netsh firewall delete allowedprogram C:\\lsw\\app.exe > NUL");
	CHECK(!ret && count_rules() == count, "%d", ret);
}

/* Is a connection to the other side of the network blocked?  Nothing answers there, and a test machine may
 * have no network at all. */
static int blocked(int port)
{
	SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
	SOCKADDR_IN addr = {AF_INET};
	u_long nonblock = 1;
	int ret, err;

	ioctlsocket(s, FIONBIO, &nonblock);
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = inet_addr("198.51.100.1");
	ret = connect(s, (SOCKADDR *)&addr, sizeof(addr));
	err = WSAGetLastError();
	CHECK(ret == -1 && (err == WSAEWOULDBLOCK || err == WSAENETUNREACH || err == WSAEACCES), "%d %d", ret, err);
	closesocket(s);
	return err == WSAEACCES;
}

/* the service needs a moment to see a change */
static int becomes(int port, int expected)
{
	DWORD start = GetTickCount();

	while (blocked(port) != expected) {
		if (GetTickCount() - start > 20000) return 0;
		Sleep(20);
	}
	return 1;
}

static void test_blocking(void)
{
	NET_FW_ACTION old = NET_FW_ACTION_ALLOW;
	SERVICE_STATUS status = {0};
	SC_HANDLE manager, service;
	INetFwRule *rule, *allow;
	char buf[10];
	SOCKET a, b;
	SOCKADDR_IN addr = {AF_INET};
	WSADATA data;
	HRESULT hr;
	int len = sizeof(addr), i;

	WSAStartup(0x202, &data);
	CHECK(!blocked(9), "blocked by another rule");

	rule = new_rule(L"lsw block");
	PUT(rule, Direction, NET_FW_RULE_DIR_OUT, S_OK);
	PUT(rule, Protocol, 6, S_OK);
	PUT(rule, RemotePorts, str(L"9,100-200"), S_OK);
	PUT(rule, Action, NET_FW_ACTION_BLOCK, S_OK);
	PUT(rule, Enabled, VARIANT_TRUE, S_OK);
	CHECK((hr = INetFwRules_Add(rules, rule)) == S_OK, "%#lx", hr);
	CHECK(becomes(9, 1), "not blocked");
	CHECK(blocked(100) && blocked(200) && !blocked(10) && !blocked(201), "wrong ports");
	manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
	service = OpenServiceW(manager, L"MpsSvc", SERVICE_QUERY_STATUS);
	CHECK(service && QueryServiceStatus(service, &status) && status.dwCurrentState == SERVICE_RUNNING, "%lu", status.dwCurrentState);
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
	INetFwRule_Release(rule);
	if (!(rule = find(L"lsw block", S_OK))) return;

	PUT(rule, Enabled, VARIANT_FALSE, S_OK);
	CHECK(becomes(9, 0), "still blocked");
	PUT(rule, Enabled, VARIANT_TRUE, S_OK);
	CHECK(becomes(9, 1), "not blocked");

	/* programs */
	PUT(rule, ApplicationName, str(L"%SystemRoot%\\system32\\cmd.exe"), S_OK);
	CHECK(becomes(9, 0), "still blocked");
	PUT(rule, ApplicationName, str(L"C:\\not there\\lsw.exe"), S_OK);
	PUT(rule, ApplicationName, str(program), S_OK);
	CHECK(becomes(9, 1), "not blocked");

	/* addresses */
	PUT(rule, RemoteAddresses, str(L"198.51.100.2-198.51.100.99"), S_OK);
	CHECK(becomes(9, 0), "still blocked");
	PUT(rule, RemoteAddresses, str(L"203.0.113.0/24,198.51.100.0/255.255.255.128"), S_OK);
	CHECK(becomes(9, 1), "not blocked");
	PUT(rule, RemoteAddresses, str(L"LocalSubnet"), S_OK);
	CHECK(becomes(9, 0), "still blocked");
	PUT(rule, RemoteAddresses, str(L"2001:db8::/32"), S_OK);
	PUT(rule, RemotePorts, str(L"9"), S_OK);
	CHECK(!blocked(9), "blocked");
	PUT(rule, RemoteAddresses, str(L"*"), S_OK);
	CHECK(becomes(9, 1), "not blocked");
	CHECK(!blocked(100), "blocked");

	/* it is no business of the firewall what a computer sends to itself */
	PUT(rule, RemotePorts, str(L"*"), S_OK);
	PUT(rule, Protocol, 256, S_OK);
	CHECK(becomes(100, 1), "not blocked");
	a = socket(AF_INET, SOCK_DGRAM, 0);
	b = socket(AF_INET, SOCK_DGRAM, 0);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	bind(a, (SOCKADDR *)&addr, sizeof(addr));
	getsockname(a, (SOCKADDR *)&addr, &len);
	CHECK(sendto(b, "x", 1, 0, (SOCKADDR *)&addr, sizeof(addr)) == 1, "%d", WSAGetLastError());
	CHECK(recv(a, buf, sizeof(buf), 0) == 1, "%d", WSAGetLastError());
	addr.sin_addr.s_addr = inet_addr("198.51.100.1");
	/* the service can still be at the change before the last one */
	for (i = 0; i < 100 && sendto(b, "x", 1, 0, (SOCKADDR *)&addr, sizeof(addr)) != -1; i++)
		Sleep(20);
	/* a computer without a network finds no route before it comes to the firewall */
	CHECK(i < 100 && (WSAGetLastError() == WSAEACCES || WSAGetLastError() == WSAENETUNREACH), "%d", WSAGetLastError());
	closesocket(a);
	closesocket(b);

	/* a rule that blocks counts more than one that allows */
	allow = new_rule(L"lsw allow");
	PUT(allow, Direction, NET_FW_RULE_DIR_OUT, S_OK);
	PUT(allow, Protocol, 6, S_OK);
	PUT(allow, RemotePorts, str(L"9"), S_OK);
	PUT(allow, Enabled, VARIANT_TRUE, S_OK);
	CHECK((hr = INetFwRules_Add(rules, allow)) == S_OK, "%#lx", hr);
	INetFwRule_Release(allow);
	Sleep(500);
	CHECK(blocked(9), "not blocked");
	INetFwRule_Release(rule);
	CHECK((hr = INetFwRules_Remove(rules, str(L"lsw block"))) == S_OK, "%#lx", hr);
	CHECK(becomes(100, 0), "still blocked");
	CHECK(!blocked(9), "blocked");

	/* block everything else */
	CHECK((hr = INetFwPolicy2_get_DefaultOutboundAction(policy, NET_FW_PROFILE2_PUBLIC, &old)) == S_OK, "%#lx", hr);
	hr = INetFwPolicy2_put_DefaultOutboundAction(policy, NET_FW_PROFILE2_PUBLIC, NET_FW_ACTION_BLOCK);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(becomes(100, 1), "not blocked");
	CHECK(!blocked(9), "blocked");
	hr = INetFwPolicy2_put_DefaultOutboundAction(policy, NET_FW_PROFILE2_PUBLIC, old);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(becomes(100, 0), "still blocked");
	CHECK((hr = INetFwRules_Remove(rules, str(L"lsw allow"))) == S_OK, "%#lx", hr);
}

int main(void)
{
	HRESULT hr;

	CoInitialize(NULL);
	GetModuleFileNameW(NULL, program, MAX_PATH);
	hr = CoCreateInstance(&CLSID_NetFwPolicy2, NULL, CLSCTX_INPROC_SERVER, &IID_INetFwPolicy2, (void **)&policy);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr == S_OK) {
		CHECK((hr = INetFwPolicy2_get_Rules(policy, &rules)) == S_OK, "%#lx", hr);
		RUN(test_defaults);
		RUN(test_values);
		RUN(test_rules);
		RUN(test_interfaces);
		RUN(test_profiles);
		RUN(test_old);
		RUN(test_script);
		RUN(test_netsh);
		RUN(test_blocking);
		INetFwRules_Release(rules);
		INetFwPolicy2_Release(policy);
	}
	return finish("firewall");
}
