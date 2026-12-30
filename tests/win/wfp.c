/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * The Windows Filtering Platform: sessions, transactions and objects of the filter engine, and what
 * filters do with the sockets of programs.
 */
#define INITGUID
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <fwpmu.h>
#include <aclapi.h>
#include <sddl.h>
#include <mswsock.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <stdio.h>
#include <stdlib.h>
#include "wintest.h"

static const GUID none;
static HANDLE engine;
static const GUID prov = {0x6c737701, 1, 1, {1, 2, 3, 4, 5, 6, 7, 8}};
static const GUID sub = {0x6c737701, 2, 1, {1, 2, 3, 4, 5, 6, 7, 8}};
static const GUID callout = {0x6c737701, 3, 1, {1, 2, 3, 4, 5, 6, 7, 8}};
static const GUID context = {0x6c737701, 4, 1, {1, 2, 3, 4, 5, 6, 7, 8}};
static const GUID other = {0x6c737701, 5, 1, {1, 2, 3, 4, 5, 6, 7, 8}};

#define EXPECT(call, err) do { \
	DWORD r_ = (call); \
	CHECK(r_ == (DWORD)(err), "%#lx", r_); \
} while (0)

static HANDLE open_flags(UINT32 flags)
{
	FWPM_SESSION0 session = {{0}};
	HANDLE handle = NULL;

	session.displayData.name = (WCHAR *)L"lsw test";
	session.flags = flags;
	session.txnWaitTimeoutInMSec = 300;
	EXPECT(FwpmEngineOpen0(NULL, RPC_C_AUTHN_WINNT, NULL, &session, &handle), 0);
	return handle;
}

static DWORD add_provider(HANDLE h, const GUID *key, UINT32 flags)
{
	FWPM_PROVIDER0 p = {{0}};

	p.providerKey = *key;
	p.displayData.name = (WCHAR *)L"provider";
	p.flags = flags;
	return FwpmProviderAdd0(h, &p, NULL);
}

static DWORD add_sublayer(HANDLE h, const GUID *key, const GUID *provider, UINT32 flags)
{
	FWPM_SUBLAYER0 s = {{0}};

	s.subLayerKey = *key;
	s.displayData.name = (WCHAR *)L"sublayer";
	s.displayData.description = (WCHAR *)L"text";
	s.flags = flags;
	s.providerKey = (GUID *)provider;
	s.weight = 0x1234;
	return FwpmSubLayerAdd0(h, &s, NULL);
}

static void init_filter(FWPM_FILTER0 *f, const GUID *layer, UINT32 action)
{
	memset(f, 0, sizeof(*f));
	f->displayData.name = (WCHAR *)L"filter";
	f->layerKey = *layer;
	f->action.type = action;
}

static void test_open(void)
{
	FWPM_SESSION0 session = {{0}}, **sessions = NULL;
	HANDLE h = NULL, enumeration = NULL;
	UINT32 i, count = 0, found = 0;
	double start = seconds();

	EXPECT(FwpmEngineOpen0(NULL, RPC_C_AUTHN_WINNT, NULL, NULL, &engine), 0);
	printf("     the engine was there after %.2f s\n", seconds() - start);
	EXPECT(FwpmEngineOpen0(L"server", RPC_C_AUTHN_WINNT, NULL, NULL, &h), ERROR_NOT_SUPPORTED);
	EXPECT(FwpmEngineOpen0(NULL, 77, NULL, NULL, &h), ERROR_NOT_SUPPORTED);
	session.flags = 0x80;
	EXPECT(FwpmEngineOpen0(NULL, RPC_C_AUTHN_DEFAULT, NULL, &session, &h), FWP_E_INVALID_FLAGS);
	EXPECT(FwpmEngineClose0(NULL), ERROR_INVALID_HANDLE);

	h = open_flags(FWPM_SESSION_FLAG_DYNAMIC);
	EXPECT(FwpmSessionCreateEnumHandle0(engine, NULL, &enumeration), 0);
	EXPECT(FwpmSessionEnum0(engine, enumeration, 1000, &sessions, &count), 0);
	CHECK(count >= 2, "%u sessions", count);
	for (i = 0; i < count; i++) {
		if (sessions[i]->processId != GetCurrentProcessId())
			continue;
		found++;
		CHECK(sessions[i]->sid && IsValidSid(sessions[i]->sid), "no sid");
		CHECK(sessions[i]->username && wcschr(sessions[i]->username, '\\'), "name %ls", sessions[i]->username);
		CHECK(!sessions[i]->kernelMode, "kernel");
		CHECK(memcmp(&sessions[i]->sessionKey, &none, sizeof(none)), "no key");
		if (sessions[i]->flags) {
			CHECK(sessions[i]->flags == FWPM_SESSION_FLAG_DYNAMIC, "flags %#x", sessions[i]->flags);
			CHECK(!wcscmp(sessions[i]->displayData.name, L"lsw test"), "%ls", sessions[i]->displayData.name);
			CHECK(sessions[i]->txnWaitTimeoutInMSec == 300, "%u", sessions[i]->txnWaitTimeoutInMSec);
		}
	}
	CHECK(found == 2, "%u", found);
	FwpmFreeMemory0((void **)&sessions);
	CHECK(!sessions, "not cleared");
	EXPECT(FwpmSessionEnum0(engine, enumeration, 1000, &sessions, &count), 0);
	CHECK(count == 0 && sessions, "%u", count);
	FwpmFreeMemory0((void **)&sessions);
	EXPECT(FwpmSessionDestroyEnumHandle0(engine, enumeration), 0);
	EXPECT(FwpmEngineClose0(h), 0);
}

static void test_layers(void)
{
	FWPM_LAYER0 **layers = NULL, *layer = NULL, *again = NULL;
	HANDLE enumeration = NULL;
	UINT32 i, j, count = 0;

	EXPECT(FwpmLayerCreateEnumHandle0(engine, NULL, &enumeration), 0);
	EXPECT(FwpmLayerEnum0(engine, enumeration, 0xffffffff, &layers, &count), 0);
	CHECK(count > 90, "%u layers", count);
	for (i = 0; i < count; i++)
		CHECK(layers[i]->displayData.name && (layers[i]->flags & FWPM_LAYER_FLAG_BUILTIN), "%u", i);
	FwpmFreeMemory0((void **)&layers);
	FwpmLayerDestroyEnumHandle0(engine, enumeration);

	EXPECT(FwpmLayerGetByKey0(engine, &FWPM_LAYER_ALE_AUTH_CONNECT_V4, &layer), 0);
	if (!layer)
		return;
	CHECK(layer->flags & FWPM_LAYER_FLAG_KERNEL, "%#x", layer->flags);
	CHECK(layer->layerId == 48, "id %u", layer->layerId);
	CHECK(IsEqualGUID(&layer->defaultSubLayerKey, &FWPM_SUBLAYER_UNIVERSAL), "sublayer");
	for (i = j = 0; i < layer->numFields; i++) {
		if (IsEqualGUID(layer->field[i].fieldKey, &FWPM_CONDITION_IP_REMOTE_ADDRESS)) {
			CHECK(layer->field[i].type == FWPM_FIELD_IP_ADDRESS && layer->field[i].dataType == FWP_UINT32,
			      "%u %u", layer->field[i].type, layer->field[i].dataType);
			j++;
		} else if (IsEqualGUID(layer->field[i].fieldKey, &FWPM_CONDITION_ALE_APP_ID)) {
			CHECK(layer->field[i].dataType == FWP_BYTE_BLOB_TYPE, "%u", layer->field[i].dataType);
			j++;
		} else if (IsEqualGUID(layer->field[i].fieldKey, &FWPM_CONDITION_IP_PROTOCOL)) {
			CHECK(layer->field[i].dataType == FWP_UINT8, "%u", layer->field[i].dataType);
			j++;
		}
	}
	CHECK(j == 3, "%u of %u fields", j, layer->numFields);
	EXPECT(FwpmLayerGetById0(engine, layer->layerId, &again), 0);
	CHECK(again && IsEqualGUID(&again->layerKey, &layer->layerKey), "other layer");
	FwpmFreeMemory0((void **)&again);
	FwpmFreeMemory0((void **)&layer);
	EXPECT(FwpmLayerGetByKey0(engine, &none, &layer), FWP_E_LAYER_NOT_FOUND);
	CHECK(!layer, "%p", layer);
}

static void test_objects(void)
{
	FWPM_PROVIDER0 *p = NULL, q = {{0}};
	FWPM_SUBLAYER0 *s = NULL;
	FWPM_CALLOUT0 c = {{0}}, *d = NULL;
	FWPM_PROVIDER_CONTEXT0 x = {{0}}, *y = NULL;
	FWPM_FILTER0 f, *g = NULL;
	HANDLE h = open_flags(FWPM_SESSION_FLAG_DYNAMIC), h2;
	FWP_BYTE_BLOB blob = {5, (UINT8 *)"data"};
	UINT32 id = 0;
	UINT64 id64 = 0, fid = 0;

	EXPECT(FwpmProviderAdd0(h, &q, NULL), FWP_E_NULL_DISPLAY_NAME);
	EXPECT(FwpmProviderAdd0(h, NULL, NULL), FWP_E_NULL_POINTER);
	EXPECT(add_provider(h, &prov, 0x100), FWP_E_INVALID_FLAGS);
	EXPECT(add_provider(h, &prov, 0), 0);
	EXPECT(add_provider(h, &prov, 0), FWP_E_ALREADY_EXISTS);
	EXPECT(add_provider(engine, &prov, 0), FWP_E_ALREADY_EXISTS);
	EXPECT(FwpmProviderGetByKey0(engine, &prov, &p), 0);
	CHECK(p && IsEqualGUID(&p->providerKey, &prov) && !wcscmp(p->displayData.name, L"provider"), "%p", p);
	CHECK(p && !p->displayData.description && !p->serviceName && !p->providerData.size, "too much");
	FwpmFreeMemory0((void **)&p);

	EXPECT(add_sublayer(h, &sub, &other, 0), FWP_E_PROVIDER_NOT_FOUND);
	EXPECT(add_sublayer(engine, &sub, &prov, 0), FWP_E_LIFETIME_MISMATCH);
	EXPECT(add_sublayer(h, &sub, &prov, 0), 0);
	EXPECT(FwpmSubLayerGetByKey0(engine, &sub, &s), 0);
	CHECK(s && s->weight == 0x1234 && s->providerKey && IsEqualGUID(s->providerKey, &prov) &&
	      !wcscmp(s->displayData.description, L"text"), "sublayer");
	FwpmFreeMemory0((void **)&s);
	EXPECT(FwpmProviderDeleteByKey0(h, &prov), FWP_E_IN_USE);
	EXPECT(FwpmSubLayerDeleteByKey0(engine, &sub), FWP_E_WRONG_SESSION);
	EXPECT(FwpmSubLayerDeleteByKey0(engine, &FWPM_SUBLAYER_UNIVERSAL), FWP_E_BUILTIN_OBJECT);

	c.calloutKey = callout;
	c.displayData.name = (WCHAR *)L"callout";
	c.applicableLayer = other;
	EXPECT(FwpmCalloutAdd0(h, &c, NULL, &id), FWP_E_LAYER_NOT_FOUND);
	c.applicableLayer = FWPM_LAYER_INBOUND_IPPACKET_V4;
	EXPECT(FwpmCalloutAdd0(h, &c, NULL, &id), 0);
	CHECK(id, "no id");
	EXPECT(FwpmCalloutGetById0(engine, id, &d), 0);
	CHECK(d && d->calloutId == id && IsEqualGUID(&d->calloutKey, &callout) &&
	      !(d->flags & FWPM_CALLOUT_FLAG_REGISTERED), "callout");
	FwpmFreeMemory0((void **)&d);

	x.providerContextKey = context;
	x.displayData.name = (WCHAR *)L"context";
	x.type = FWPM_GENERAL_CONTEXT;
	EXPECT(FwpmProviderContextAdd0(h, &x, NULL, &id64), FWP_E_NULL_POINTER);
	x.dataBuffer = &blob;
	x.providerData = blob;
	EXPECT(FwpmProviderContextAdd0(h, &x, NULL, &id64), 0);
	EXPECT(FwpmProviderContextGetById0(engine, id64, &y), 0);
	CHECK(y && y->type == FWPM_GENERAL_CONTEXT && y->dataBuffer->size == 5 && !strcmp((char *)y->dataBuffer->data, "data") &&
	      y->providerData.size == 5 && y->providerContextId == id64, "context");
	FwpmFreeMemory0((void **)&y);

	/* filters and what they refer to */
	init_filter(&f, &other, FWP_ACTION_BLOCK);
	EXPECT(FwpmFilterAdd0(h, &f, NULL, &fid), FWP_E_LAYER_NOT_FOUND);
	init_filter(&f, &FWPM_LAYER_INBOUND_IPPACKET_V4, 0x77);
	EXPECT(FwpmFilterAdd0(h, &f, NULL, &fid), FWP_E_INVALID_ACTION_TYPE);
	f.action.type = FWP_ACTION_CALLOUT_TERMINATING;
	EXPECT(FwpmFilterAdd0(h, &f, NULL, &fid), FWP_E_CALLOUT_NOT_FOUND);
	f.action.calloutKey = callout;
	f.subLayerKey = other;
	EXPECT(FwpmFilterAdd0(h, &f, NULL, &fid), FWP_E_SUBLAYER_NOT_FOUND);
	f.subLayerKey = sub;
	f.flags = FWPM_FILTER_FLAG_HAS_PROVIDER_CONTEXT;
	EXPECT(FwpmFilterAdd0(h, &f, NULL, &fid), FWP_E_PROVIDER_CONTEXT_NOT_FOUND);
	f.providerContextKey = context;
	f.layerKey = FWPM_LAYER_OUTBOUND_IPPACKET_V4;
	EXPECT(FwpmFilterAdd0(h, &f, NULL, &fid), FWP_E_INCOMPATIBLE_LAYER);
	f.layerKey = FWPM_LAYER_INBOUND_IPPACKET_V4;
	f.flags |= FWPM_FILTER_FLAG_PERSISTENT;
	EXPECT(FwpmFilterAdd0(h, &f, NULL, &fid), FWP_E_DYNAMIC_SESSION_IN_PROGRESS);
	f.flags &= ~FWPM_FILTER_FLAG_PERSISTENT;
	EXPECT(FwpmFilterAdd0(engine, &f, NULL, &fid), FWP_E_LIFETIME_MISMATCH);
	EXPECT(FwpmFilterAdd0(h, &f, NULL, &fid), 0);
	CHECK(fid, "no id");
	EXPECT(FwpmFilterGetById0(engine, fid, &g), 0);
	CHECK(g && g->filterId == fid && memcmp(&g->filterKey, &none, sizeof(none)) &&
	      IsEqualGUID(&g->providerContextKey, &context) && IsEqualGUID(&g->action.calloutKey, &callout) &&
	      g->effectiveWeight.type == FWP_UINT64 && g->effectiveWeight.uint64, "filter");
	EXPECT(FwpmCalloutDeleteByKey0(h, &callout), FWP_E_IN_USE);
	EXPECT(FwpmCalloutDeleteById0(h, id), FWP_E_IN_USE);
	EXPECT(FwpmProviderContextDeleteByKey0(h, &context), FWP_E_IN_USE);
	EXPECT(FwpmSubLayerDeleteByKey0(h, &sub), FWP_E_IN_USE);
	EXPECT(FwpmFilterDeleteByKey0(h, &g->filterKey), 0);
	EXPECT(FwpmFilterDeleteById0(h, fid), FWP_E_FILTER_NOT_FOUND);
	FwpmFreeMemory0((void **)&g);
	EXPECT(FwpmFilterAdd0(h, &f, NULL, NULL), 0);

	/* everything goes with the session */
	EXPECT(FwpmEngineClose0(h), 0);
	EXPECT(FwpmProviderGetByKey0(engine, &prov, &p), FWP_E_PROVIDER_NOT_FOUND);
	EXPECT(FwpmSubLayerGetByKey0(engine, &sub, &s), FWP_E_SUBLAYER_NOT_FOUND);
	EXPECT(FwpmCalloutGetByKey0(engine, &callout, &d), FWP_E_CALLOUT_NOT_FOUND);
	EXPECT(FwpmProviderContextGetByKey0(engine, &context, &y), FWP_E_PROVIDER_CONTEXT_NOT_FOUND);

	/* but not what a session that isn't dynamic added */
	h2 = open_flags(0);
	EXPECT(add_provider(h2, &prov, 0), 0);
	EXPECT(FwpmEngineClose0(h2), 0);
	EXPECT(FwpmProviderGetByKey0(engine, &prov, &p), 0);
	FwpmFreeMemory0((void **)&p);
	h = open_flags(FWPM_SESSION_FLAG_DYNAMIC);
	EXPECT(FwpmProviderDeleteByKey0(h, &prov), FWP_E_DYNAMIC_SESSION_IN_PROGRESS);
	EXPECT(FwpmEngineClose0(h), 0);
	EXPECT(FwpmProviderDeleteByKey0(engine, &prov), 0);
}

static DWORD try_condition(const GUID *layer, const GUID *field, FWP_MATCH_TYPE match, FWP_DATA_TYPE type, void *data,
			   UINT64 *weight)
{
	FWPM_FILTER_CONDITION0 cond = {{0}};
	FWPM_FILTER0 f, *g = NULL;
	UINT64 id = 0;
	DWORD ret;

	cond.fieldKey = *field;
	cond.matchType = match;
	cond.conditionValue.type = type;
	if (type == FWP_UINT8)
		cond.conditionValue.uint8 = (ULONG_PTR)data;
	else if (type == FWP_UINT16)
		cond.conditionValue.uint16 = (ULONG_PTR)data;
	else if (type == FWP_UINT32)
		cond.conditionValue.uint32 = (ULONG_PTR)data;
	else
		cond.conditionValue.byteBlob = data;
	init_filter(&f, layer, FWP_ACTION_PERMIT);
	f.numFilterConditions = 1;
	f.filterCondition = &cond;
	if ((ret = FwpmFilterAdd0(engine, &f, NULL, &id)))
		return ret;
	EXPECT(FwpmFilterGetById0(engine, id, &g), 0);
	if (g) {
		CHECK(g->numFilterConditions == 1 && g->filterCondition[0].matchType == match &&
		      g->filterCondition[0].conditionValue.type == type, "condition changed");
		if (weight)
			*weight = *g->effectiveWeight.uint64;
		FwpmFreeMemory0((void **)&g);
	}
	EXPECT(FwpmFilterDeleteById0(engine, id), 0);
	return 0;
}

static void test_conditions(void)
{
	static const GUID *v4 = &FWPM_LAYER_ALE_AUTH_CONNECT_V4, *v6 = &FWPM_LAYER_ALE_AUTH_CONNECT_V6;
	static const GUID *addr = &FWPM_CONDITION_IP_REMOTE_ADDRESS, *port = &FWPM_CONDITION_IP_REMOTE_PORT;
	FWP_V4_ADDR_AND_MASK m4 = {0x0a000000, 0xff000000};
	FWP_V6_ADDR_AND_MASK m6 = {{0xfe, 0x80}, 10};
	FWP_BYTE_ARRAY16 a6 = {{0xfe, 0x80, [15] = 1}};
	FWP_RANGE0 range;
	FWP_BYTE_BLOB *app = NULL, sd = {0};
	FWPM_FILTER0 f, *g = NULL;
	UINT64 w8 = 0, w16 = 0, wany = 0, id = 0, big = 0x123456789abcdefULL;
	WCHAR path[MAX_PATH];
	void *descr = NULL;
	ULONG len = 0;

	EXPECT(try_condition(v4, addr, FWP_MATCH_EQUAL, FWP_UINT32, (void *)0x7f000001, NULL), 0);
	EXPECT(try_condition(v4, addr, FWP_MATCH_EQUAL, FWP_UINT16, (void *)1, NULL), FWP_E_TYPE_MISMATCH);
	EXPECT(try_condition(v4, addr, FWP_MATCH_EQUAL, FWP_V4_ADDR_MASK, &m4, &w8), 0);
	m4.mask = 0xffff0000;
	EXPECT(try_condition(v4, addr, FWP_MATCH_EQUAL, FWP_V4_ADDR_MASK, &m4, &w16), 0);
	CHECK(w16 > w8 && !(w16 >> 60), "weights %llx %llx", w8, w16);
	m4.mask = 0xff00ff00;
	EXPECT(try_condition(v4, addr, FWP_MATCH_EQUAL, FWP_V4_ADDR_MASK, &m4, NULL), FWP_E_INVALID_NET_MASK);
	EXPECT(try_condition(v4, addr, FWP_MATCH_EQUAL, FWP_V6_ADDR_MASK, &m6, NULL), FWP_E_TYPE_MISMATCH);
	EXPECT(try_condition(v6, addr, FWP_MATCH_EQUAL, FWP_V6_ADDR_MASK, &m6, NULL), 0);
	m6.prefixLength = 129;
	EXPECT(try_condition(v6, addr, FWP_MATCH_EQUAL, FWP_V6_ADDR_MASK, &m6, NULL), FWP_E_INVALID_NET_MASK);
	EXPECT(try_condition(v6, addr, FWP_MATCH_EQUAL, FWP_BYTE_ARRAY16_TYPE, &a6, NULL), 0);
	EXPECT(try_condition(v6, addr, FWP_MATCH_EQUAL, FWP_BYTE_ARRAY16_TYPE, NULL, NULL), FWP_E_NULL_POINTER);

	EXPECT(try_condition(v4, port, FWP_MATCH_GREATER, FWP_UINT16, (void *)1023, NULL), 0);
	EXPECT(try_condition(v4, port, FWP_MATCH_PREFIX, FWP_UINT16, (void *)1023, NULL), FWP_E_MATCH_TYPE_MISMATCH);
	EXPECT(try_condition(v4, port, FWP_MATCH_EQUAL_CASE_INSENSITIVE, FWP_UINT16, (void *)1, NULL), FWP_E_MATCH_TYPE_MISMATCH);
	EXPECT(try_condition(v4, port, 99, FWP_UINT16, (void *)1023, NULL), FWP_E_INVALID_ENUMERATOR);
	range.valueLow.type = range.valueHigh.type = FWP_UINT16;
	range.valueLow.uint16 = 80;
	range.valueHigh.uint16 = 90;
	EXPECT(try_condition(v4, port, FWP_MATCH_RANGE, FWP_RANGE_TYPE, &range, NULL), 0);
	EXPECT(try_condition(v4, port, FWP_MATCH_EQUAL, FWP_RANGE_TYPE, &range, NULL), FWP_E_MATCH_TYPE_MISMATCH);
	EXPECT(try_condition(v4, port, FWP_MATCH_RANGE, FWP_UINT16, (void *)1, NULL), FWP_E_TYPE_MISMATCH);
	range.valueLow.uint16 = 91;
	EXPECT(try_condition(v4, port, FWP_MATCH_RANGE, FWP_RANGE_TYPE, &range, NULL), FWP_E_INVALID_RANGE);
	range.valueLow.type = FWP_UINT32;
	EXPECT(try_condition(v4, port, FWP_MATCH_RANGE, FWP_RANGE_TYPE, &range, NULL), FWP_E_TYPE_MISMATCH);

	EXPECT(try_condition(v4, &FWPM_CONDITION_FLAGS, FWP_MATCH_FLAGS_ALL_SET, FWP_UINT32,
			     (void *)FWP_CONDITION_FLAG_IS_LOOPBACK, NULL), 0);
	EXPECT(try_condition(v4, &FWPM_CONDITION_IP_PROTOCOL, FWP_MATCH_EQUAL, FWP_UINT8, (void *)6, NULL), 0);
	EXPECT(try_condition(v4, &FWPM_CONDITION_ICMP_TYPE, FWP_MATCH_EQUAL, FWP_UINT16, (void *)8, NULL), 0);
	EXPECT(try_condition(v4, &FWPM_CONDITION_VSWITCH_ID, FWP_MATCH_EQUAL, FWP_UINT16, (void *)8, NULL), FWP_E_CONDITION_NOT_FOUND);

	/* programs and users */
	GetModuleFileNameW(NULL, path, MAX_PATH);
	EXPECT(FwpmGetAppIdFromFileName0(path, &app), 0);
	if (app) {
		CHECK(!wcsncmp((WCHAR *)app->data, L"\\device\\", 8) && app->size == (wcslen((WCHAR *)app->data) + 1) * 2,
		      "%ls", (WCHAR *)app->data);
		EXPECT(try_condition(v4, &FWPM_CONDITION_ALE_APP_ID, FWP_MATCH_EQUAL, FWP_BYTE_BLOB_TYPE, app, NULL), 0);
		FwpmFreeMemory0((void **)&app);
	}
	EXPECT(FwpmGetAppIdFromFileName0(L"C:\\not there.exe", &app), ERROR_FILE_NOT_FOUND);
	EXPECT(FwpmGetAppIdFromFileName0(L"System", &app), 0);
	CHECK(app && app->size == 14 && !wcscmp((WCHAR *)app->data, L"System"), "System");
	FwpmFreeMemory0((void **)&app);
	ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:SYG:SYD:(A;;CC;;;BA)", 1, &descr, &len);
	sd.data = descr;
	sd.size = len;
	EXPECT(try_condition(v4, &FWPM_CONDITION_ALE_USER_ID, FWP_MATCH_EQUAL, FWP_SECURITY_DESCRIPTOR_TYPE, &sd, NULL), 0);
	sd.size = 5;
	EXPECT(try_condition(v4, &FWPM_CONDITION_ALE_USER_ID, FWP_MATCH_EQUAL, FWP_SECURITY_DESCRIPTOR_TYPE, &sd, NULL),
	       ERROR_INVALID_SECURITY_DESCR);
	LocalFree(descr);

	/* weights */
	init_filter(&f, v4, FWP_ACTION_BLOCK);
	f.weight.type = FWP_UINT8;
	f.weight.uint8 = 16;
	EXPECT(FwpmFilterAdd0(engine, &f, NULL, &id), FWP_E_INVALID_WEIGHT);
	f.weight.uint8 = 9;
	EXPECT(FwpmFilterAdd0(engine, &f, NULL, &id), 0);
	EXPECT(FwpmFilterGetById0(engine, id, &g), 0);
	wany = g ? *g->effectiveWeight.uint64 : 0;
	CHECK(wany >> 60 == 9, "%llx", wany);
	CHECK(g && IsEqualGUID(&g->subLayerKey, &FWPM_SUBLAYER_UNIVERSAL), "sublayer");
	FwpmFreeMemory0((void **)&g);
	EXPECT(FwpmFilterDeleteById0(engine, id), 0);
	f.weight.type = FWP_UINT64;
	f.weight.uint64 = &big;
	EXPECT(FwpmFilterAdd0(engine, &f, NULL, &id), 0);
	EXPECT(FwpmFilterGetById0(engine, id, &g), 0);
	CHECK(g && *g->effectiveWeight.uint64 == big && g->weight.type == FWP_UINT64 && *g->weight.uint64 == big, "weight");
	FwpmFreeMemory0((void **)&g);
	EXPECT(FwpmFilterDeleteById0(engine, id), 0);
	f.weight.type = FWP_UINT16;
	EXPECT(FwpmFilterAdd0(engine, &f, NULL, &id), FWP_E_INVALID_WEIGHT);
}

static UINT32 count_filters(HANDLE h, const FWPM_FILTER_ENUM_TEMPLATE0 *template, UINT64 *first)
{
	HANDLE enumeration = NULL;
	FWPM_FILTER0 **filters;
	UINT32 count = 0, total = 0;

	EXPECT(FwpmFilterCreateEnumHandle0(h, template, &enumeration), 0);
	if (first)
		*first = 0;
	do {
		filters = NULL;
		EXPECT(FwpmFilterEnum0(h, enumeration, 2, &filters, &count), 0);
		if (count && !total && first)
			*first = filters[0]->filterId;
		total += count;
		FwpmFreeMemory0((void **)&filters);
	} while (count == 2);
	EXPECT(FwpmFilterDestroyEnumHandle0(h, enumeration), 0);
	return total;
}

static void test_enum(void)
{
	FWPM_FILTER_CONDITION0 cond[2] = {{{0}}}, want = {{0}};
	FWPM_FILTER_ENUM_TEMPLATE0 t = {0};
	HANDLE h = open_flags(FWPM_SESSION_FLAG_DYNAMIC), e = NULL;
	FWP_V4_ADDR_AND_MASK m4 = {0x0a000000, 0xff000000};
	UINT64 id[4], first, weight[4] = {5, 100, 7, 50};
	FWPM_FILTER0 f;
	UINT32 i, n;

	EXPECT(add_provider(h, &prov, 0), 0);
	for (i = 0; i < 4; i++) {
		init_filter(&f, &FWPM_LAYER_ALE_AUTH_CONNECT_V4, i == 1 ? FWP_ACTION_PERMIT : FWP_ACTION_BLOCK);
		f.providerKey = (GUID *)&prov;
		f.weight.type = FWP_UINT64;
		f.weight.uint64 = &weight[i];
		cond[0].fieldKey = FWPM_CONDITION_IP_REMOTE_ADDRESS;
		cond[0].matchType = FWP_MATCH_EQUAL;
		cond[0].conditionValue.type = FWP_V4_ADDR_MASK;
		cond[0].conditionValue.v4AddrMask = &m4;
		cond[1].fieldKey = FWPM_CONDITION_IP_REMOTE_PORT;
		cond[1].matchType = FWP_MATCH_EQUAL;
		cond[1].conditionValue.type = FWP_UINT16;
		cond[1].conditionValue.uint16 = 80 + i;
		f.filterCondition = cond;
		f.numFilterConditions = i < 3 ? 2 : 0;
		if (i == 2)
			f.flags = FWPM_FILTER_FLAG_DISABLED;
		EXPECT(FwpmFilterAdd0(h, &f, NULL, &id[i]), 0);
	}

	EXPECT(FwpmFilterCreateEnumHandle0(engine, &t, &e), FWP_E_NEVER_MATCH);
	t.actionMask = 0xffffffff;
	t.providerKey = (GUID *)&prov;
	CHECK((n = count_filters(engine, &t, NULL)) == 3, "%u", n);
	t.flags = FWP_FILTER_ENUM_FLAG_INCLUDE_DISABLED;
	CHECK((n = count_filters(engine, &t, NULL)) == 4, "%u", n);
	t.flags = FWP_FILTER_ENUM_FLAG_SORTED;
	CHECK((n = count_filters(engine, &t, &first)) == 3 && first == id[1], "%u", n);
	t.flags = FWP_FILTER_ENUM_FLAG_BEST_TERMINATING_MATCH;
	CHECK((n = count_filters(engine, &t, &first)) == 1 && first == id[1], "%u", n);
	t.flags = FWP_FILTER_ENUM_FLAG_SORTED;
	t.actionMask = FWP_ACTION_BLOCK ^ FWP_ACTION_FLAG_TERMINATING;
	CHECK((n = count_filters(engine, &t, &first)) == 2 && first == id[3], "%u", n);
	t.actionMask = 0xffffffff;
	t.layerKey = FWPM_LAYER_ALE_AUTH_CONNECT_V6;
	CHECK((n = count_filters(engine, &t, NULL)) == 0, "%u", n);
	t.layerKey = FWPM_LAYER_ALE_AUTH_CONNECT_V4;
	CHECK((n = count_filters(engine, &t, NULL)) == 3, "%u", n);

	want.fieldKey = FWPM_CONDITION_IP_REMOTE_PORT;
	want.matchType = FWP_MATCH_EQUAL;
	want.conditionValue.type = FWP_UINT16;
	want.conditionValue.uint16 = 80;
	t.numFilterConditions = 1;
	t.filterCondition = &want;
	CHECK((n = count_filters(engine, &t, NULL)) == 2, "%u", n);
	want.matchType = FWP_MATCH_GREATER;
	CHECK((n = count_filters(engine, &t, NULL)) == 1, "%u", n);
	t.enumType = FWP_FILTER_ENUM_OVERLAPPING;
	CHECK((n = count_filters(engine, &t, NULL)) == 2, "%u", n);
	want.fieldKey = FWPM_CONDITION_IP_REMOTE_ADDRESS;
	want.matchType = FWP_MATCH_EQUAL;
	want.conditionValue.type = FWP_UINT32;
	want.conditionValue.uint32 = 0x0a010203;
	CHECK((n = count_filters(engine, &t, NULL)) == 3, "%u", n);
	want.conditionValue.uint32 = 0x0b010203;
	CHECK((n = count_filters(engine, &t, NULL)) == 1, "%u", n);
	t.layerKey = other;
	EXPECT(FwpmFilterCreateEnumHandle0(engine, &t, &e), FWP_E_LAYER_NOT_FOUND);
	EXPECT(FwpmEngineClose0(h), 0);
	EXPECT(FwpmFilterEnum0(engine, (HANDLE)0x777777, 1, (FWPM_FILTER0 ***)&e, &n), ERROR_INVALID_HANDLE);
}

static void test_transactions(void)
{
	HANDLE h = open_flags(0);
	FWPM_PROVIDER0 *p = NULL;
	double start;

	EXPECT(FwpmTransactionCommit0(h), FWP_E_NO_TXN_IN_PROGRESS);
	EXPECT(FwpmTransactionAbort0(h), FWP_E_NO_TXN_IN_PROGRESS);
	EXPECT(FwpmTransactionBegin0(h, 0x10), FWP_E_INVALID_FLAGS);
	EXPECT(FwpmTransactionBegin0(h, 0), 0);
	EXPECT(FwpmTransactionBegin0(h, 0), FWP_E_TXN_IN_PROGRESS);
	EXPECT(add_provider(h, &prov, 0), 0);
	EXPECT(add_sublayer(h, &sub, &prov, 0), 0);
	EXPECT(add_provider(h, &prov, 0), FWP_E_ALREADY_EXISTS);
	EXPECT(FwpmProviderGetByKey0(h, &prov, &p), 0);
	FwpmFreeMemory0((void **)&p);
	EXPECT(FwpmTransactionAbort0(h), 0);
	EXPECT(FwpmProviderGetByKey0(h, &prov, &p), FWP_E_PROVIDER_NOT_FOUND);

	EXPECT(FwpmTransactionBegin0(h, 0), 0);
	EXPECT(add_provider(h, &prov, 0), 0);
	EXPECT(add_provider(h, &other, 0), 0);
	EXPECT(FwpmProviderDeleteByKey0(h, &other), 0);
	EXPECT(FwpmTransactionCommit0(h), 0);
	EXPECT(FwpmProviderGetByKey0(engine, &other, &p), FWP_E_PROVIDER_NOT_FOUND);
	EXPECT(FwpmProviderGetByKey0(engine, &prov, &p), 0);
	FwpmFreeMemory0((void **)&p);

	/* undo a deletion */
	EXPECT(FwpmTransactionBegin0(h, 0), 0);
	EXPECT(FwpmProviderDeleteByKey0(h, &prov), 0);
	EXPECT(FwpmProviderDeleteByKey0(h, &prov), FWP_E_PROVIDER_NOT_FOUND);
	EXPECT(add_provider(h, &prov, 0), 0);
	EXPECT(FwpmTransactionAbort0(h), 0);
	EXPECT(FwpmProviderDeleteByKey0(engine, &prov), 0);

	/* only one can write, others wait */
	EXPECT(FwpmTransactionBegin0(engine, 0), 0);
	start = seconds();
	EXPECT(FwpmTransactionBegin0(h, 0), FWP_E_TIMEOUT);
	CHECK(seconds() - start > 0.25 && seconds() - start < 5, "%.2f s", seconds() - start);
	EXPECT(FwpmProviderGetByKey0(h, &prov, &p), FWP_E_TIMEOUT);
	EXPECT(FwpmTransactionCommit0(engine), 0);

	/* many can read */
	EXPECT(FwpmTransactionBegin0(engine, FWPM_TXN_READ_ONLY), 0);
	EXPECT(FwpmTransactionBegin0(h, FWPM_TXN_READ_ONLY), 0);
	EXPECT(add_provider(h, &prov, 0), FWP_E_INCOMPATIBLE_TXN);
	EXPECT(FwpmTransactionCommit0(h), 0);
	EXPECT(add_provider(h, &prov, 0), FWP_E_TIMEOUT);

	/* closing a session ends its transaction */
	EXPECT(FwpmTransactionCommit0(engine), 0);
	EXPECT(FwpmTransactionBegin0(h, 0), 0);
	EXPECT(add_provider(h, &prov, 0), 0);
	EXPECT(FwpmEngineClose0(h), 0);
	EXPECT(FwpmProviderGetByKey0(engine, &prov, &p), FWP_E_PROVIDER_NOT_FOUND);
	EXPECT(FwpmTransactionBegin0(engine, 0), 0);
	EXPECT(FwpmTransactionAbort0(engine), 0);
}

static struct {
	HANDLE event;
	LONG adds, deletes;
	GUID key;
} seen;

static void CALLBACK provider_changed(void *ctx, const FWPM_PROVIDER_CHANGE0 *change)
{
	CHECK(ctx == &seen, "%p", ctx);
	if (change->changeType == FWPM_CHANGE_ADD)
		InterlockedIncrement(&seen.adds);
	else if (change->changeType == FWPM_CHANGE_DELETE)
		InterlockedIncrement(&seen.deletes);
	seen.key = change->providerKey;
	SetEvent(seen.event);
}

static void CALLBACK filter_changed(void *ctx, const FWPM_FILTER_CHANGE0 *change)
{
	CHECK(change->filterId, "no id");
	*(UINT64 *)ctx = change->filterId;
	SetEvent(seen.event);
}

static void test_notifications(void)
{
	FWPM_PROVIDER_SUBSCRIPTION0 s = {0}, **list = NULL;
	FWPM_FILTER_SUBSCRIPTION0 fs = {0};
	FWPM_FILTER_ENUM_TEMPLATE0 t = {0};
	HANDLE h = open_flags(0), change = NULL, fchange = NULL;
	UINT64 id = 0, got = 0;
	FWPM_FILTER0 f;
	UINT32 count = 0;

	seen.event = CreateEventA(NULL, FALSE, FALSE, NULL);
	s.flags = FWPM_SUBSCRIPTION_FLAG_NOTIFY_ON_ADD | FWPM_SUBSCRIPTION_FLAG_NOTIFY_ON_DELETE;
	EXPECT(FwpmProviderSubscribeChanges0(h, &s, provider_changed, &seen, &change), 0);
	EXPECT(FwpmProviderSubscriptionsGet0(engine, &list, &count), 0);
	CHECK(count == 1 && list[0]->flags == s.flags && !list[0]->enumTemplate, "%u", count);
	FwpmFreeMemory0((void **)&list);

	EXPECT(add_provider(engine, &prov, 0), 0);
	CHECK(!WaitForSingleObject(seen.event, 5000), "no notification");
	CHECK(seen.adds == 1 && !seen.deletes && IsEqualGUID(&seen.key, &prov), "%ld %ld", seen.adds, seen.deletes);
	EXPECT(FwpmTransactionBegin0(engine, 0), 0);
	EXPECT(FwpmProviderDeleteByKey0(engine, &prov), 0);
	CHECK(WaitForSingleObject(seen.event, 200) == WAIT_TIMEOUT, "notification before the commit");
	EXPECT(FwpmTransactionCommit0(engine), 0);
	CHECK(!WaitForSingleObject(seen.event, 5000), "no notification");
	CHECK(seen.adds == 1 && seen.deletes == 1, "%ld %ld", seen.adds, seen.deletes);
	EXPECT(FwpmProviderUnsubscribeChanges0(h, change), 0);
	EXPECT(add_provider(engine, &prov, 0), 0);
	EXPECT(FwpmProviderDeleteByKey0(engine, &prov), 0);
	CHECK(WaitForSingleObject(seen.event, 200) == WAIT_TIMEOUT, "notification without a subscription");

	/* only for some filters, of the own session, and when a session ends */
	t.layerKey = FWPM_LAYER_ALE_AUTH_LISTEN_V4;
	t.actionMask = 0xffffffff;
	fs.enumTemplate = &t;
	fs.flags = FWPM_SUBSCRIPTION_FLAG_NOTIFY_ON_DELETE;
	EXPECT(FwpmFilterSubscribeChanges0(engine, &fs, filter_changed, &got, &fchange), 0);
	EXPECT(FwpmEngineClose0(h), 0);
	h = open_flags(FWPM_SESSION_FLAG_DYNAMIC);
	init_filter(&f, &FWPM_LAYER_ALE_AUTH_LISTEN_V6, FWP_ACTION_BLOCK);
	EXPECT(FwpmFilterAdd0(h, &f, NULL, &id), 0);
	init_filter(&f, &FWPM_LAYER_ALE_AUTH_LISTEN_V4, FWP_ACTION_BLOCK);
	EXPECT(FwpmFilterAdd0(h, &f, NULL, &id), 0);
	CHECK(WaitForSingleObject(seen.event, 200) == WAIT_TIMEOUT, "notification for adding");
	EXPECT(FwpmEngineClose0(h), 0);
	CHECK(!WaitForSingleObject(seen.event, 5000), "no notification");
	CHECK(got == id, "%llu %llu", got, id);
	EXPECT(FwpmFilterUnsubscribeChanges0(engine, fchange), 0);
	CloseHandle(seen.event);
}

static void test_security(void)
{
	PSECURITY_DESCRIPTOR sd = NULL, mine = NULL;
	SID *owner = NULL, *group = NULL;
	BYTE everyone[SECURITY_MAX_SID_SIZE];
	EXPLICIT_ACCESSW access = {0};
	ACL *dacl = NULL, *acl = NULL;
	DWORD size = sizeof(everyone);
	ACCESS_ALLOWED_ACE *ace;
	int i, found = 0;
	FWPM_PROVIDER0 p = {{0}}, *q = NULL;

	EXPECT(FwpmEngineGetSecurityInfo0(engine, 7, (PSID *)&owner, (PSID *)&group, &dacl, NULL, &sd), 0);
	CHECK(owner && IsValidSid(owner) && group && dacl && dacl->AceCount >= 3, "%p %p %p", owner, group, dacl);
	FwpmFreeMemory0(&sd);
	EXPECT(FwpmFilterGetSecurityInfoByKey0(engine, NULL, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &sd), 0);
	CHECK(dacl && dacl->AceCount >= 2, "no DACL");
	for (i = 0; dacl && i < dacl->AceCount; i++) {
		GetAce(dacl, i, (void **)&ace);
		CHECK(ace->Header.AceFlags & INHERITED_ACE, "%d: flags %#x", i, ace->Header.AceFlags);
	}
	FwpmFreeMemory0(&sd);

	p.providerKey = prov;
	p.displayData.name = (WCHAR *)L"provider";
	ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GR;;;WD)", 1, &mine, NULL);
	EXPECT(FwpmProviderAdd0(engine, &p, mine), 0);
	LocalFree(mine);
	EXPECT(FwpmProviderGetSecurityInfoByKey0(engine, &prov, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &sd), 0);
	CreateWellKnownSid(WinWorldSid, NULL, everyone, &size);
	for (i = 0; dacl && i < dacl->AceCount; i++) {
		GetAce(dacl, i, (void **)&ace);
		if (!(ace->Header.AceFlags & INHERITED_ACE) && EqualSid(&ace->SidStart, everyone)) {
			CHECK(!(ace->Mask & GENERIC_READ) && (ace->Mask & FWPM_ACTRL_READ), "%#lx", ace->Mask);
			found++;
		}
	}
	CHECK(found == 1 && dacl->AceCount > 2, "%d", found);
	FwpmFreeMemory0(&sd);

	/* take the right to delete it away */
	access.grfAccessPermissions = DELETE;
	access.grfAccessMode = DENY_ACCESS;
	access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
	access.Trustee.ptstrName = (WCHAR *)everyone;
	SetEntriesInAclW(1, &access, NULL, &acl);
	EXPECT(FwpmProviderSetSecurityInfoByKey0(engine, &prov, DACL_SECURITY_INFORMATION, NULL, NULL, acl, NULL), 0);
	EXPECT(FwpmProviderDeleteByKey0(engine, &prov), ERROR_ACCESS_DENIED);
	EXPECT(FwpmProviderGetByKey0(engine, &prov, &q), 0);
	FwpmFreeMemory0((void **)&q);
	LocalFree(acl);
	access.grfAccessPermissions = GENERIC_ALL;
	access.grfAccessMode = SET_ACCESS;
	SetEntriesInAclW(1, &access, NULL, &acl);
	EXPECT(FwpmProviderSetSecurityInfoByKey0(engine, &prov, DACL_SECURITY_INFORMATION, NULL, NULL, acl, NULL), 0);
	LocalFree(acl);
	EXPECT(FwpmProviderDeleteByKey0(engine, &prov), 0);
	EXPECT(FwpmProviderGetSecurityInfoByKey0(engine, &prov, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &sd),
	       FWP_E_PROVIDER_NOT_FOUND);
}

static void test_options(void)
{
	FWP_VALUE0 *value = NULL, new = {0};
	HANDLE h;

	EXPECT(FwpmEngineGetOption0(engine, FWPM_ENGINE_COLLECT_NET_EVENTS, &value), 0);
	CHECK(value && value->type == FWP_UINT32 && value->uint32 == 1, "events aren't collected");
	FwpmFreeMemory0((void **)&value);
	EXPECT(FwpmEngineGetOption0(engine, 99, &value), FWP_E_INVALID_ENUMERATOR);
	EXPECT(FwpmEngineSetOption0(engine, FWPM_ENGINE_NET_EVENT_MATCH_ANY_KEYWORDS, &new), FWP_E_TYPE_MISMATCH);
	new.type = FWP_UINT32;
	new.uint32 = FWPM_NET_EVENT_KEYWORD_INBOUND_MCAST;
	h = open_flags(FWPM_SESSION_FLAG_DYNAMIC);
	EXPECT(FwpmEngineSetOption0(h, FWPM_ENGINE_NET_EVENT_MATCH_ANY_KEYWORDS, &new), FWP_E_DYNAMIC_SESSION_IN_PROGRESS);
	FwpmEngineClose0(h);
	EXPECT(FwpmEngineSetOption0(engine, FWPM_ENGINE_NET_EVENT_MATCH_ANY_KEYWORDS, &new), 0);
	EXPECT(FwpmEngineGetOption0(engine, FWPM_ENGINE_NET_EVENT_MATCH_ANY_KEYWORDS, &value), 0);
	CHECK(value && value->uint32 == 1, "option not set");
	FwpmFreeMemory0((void **)&value);
	new.uint32 = 0;
	EXPECT(FwpmEngineSetOption0(engine, FWPM_ENGINE_NET_EVENT_MATCH_ANY_KEYWORDS, &new), 0);
}

static BOOL wait_state(SC_HANDLE service, DWORD state, SERVICE_STATUS *status)
{
	int i;

	for (i = 0; i < 300; i++) {
		QueryServiceStatus(service, status);
		if (status->dwCurrentState == state)
			return TRUE;
		Sleep(100);
	}
	return FALSE;
}

static void control_engine(BOOL start)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
	SC_HANDLE service = OpenServiceA(manager, "BFE", SERVICE_STOP | SERVICE_START | SERVICE_QUERY_STATUS);
	SC_HANDLE firewall = OpenServiceA(manager, "MpsSvc", SERVICE_STOP | SERVICE_QUERY_STATUS);
	SERVICE_STATUS status;

	CHECK(service != NULL, "no service");
	if (start) {
		CHECK(StartServiceA(service, 0, NULL), "can't start");
	} else {
		/* it depends on the engine, and another test can have started it */
		if (firewall && ControlService(firewall, SERVICE_CONTROL_STOP, &status))
			CHECK(wait_state(firewall, SERVICE_STOPPED, &status), "firewall: state %lu", status.dwCurrentState);
		CHECK(ControlService(service, SERVICE_CONTROL_STOP, &status), "can't stop");
	}
	CHECK(wait_state(service, start ? SERVICE_RUNNING : SERVICE_STOPPED, &status), "state %lu", status.dwCurrentState);
	if (firewall)
		CloseServiceHandle(firewall);
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
}

/* what is there after the service was stopped */
static void test_persistence(void)
{
	FWPM_FILTER_CONDITION0 cond = {{0}};
	FWP_V4_ADDR_AND_MASK m4 = {0x0a000000, 0xff000000};
	FWPM_PROVIDER0 *p = NULL, q = {{0}};
	FWPM_SUBLAYER0 *s = NULL;
	FWPM_FILTER0 f, *g = NULL;
	HANDLE old = engine;

	EXPECT(add_provider(engine, &prov, FWPM_PROVIDER_FLAG_PERSISTENT), 0);
	EXPECT(add_provider(engine, &other, 0), 0);
	EXPECT(add_sublayer(engine, &sub, &other, FWPM_SUBLAYER_FLAG_PERSISTENT), FWP_E_LIFETIME_MISMATCH);
	EXPECT(add_sublayer(engine, &sub, &prov, FWPM_SUBLAYER_FLAG_PERSISTENT), 0);
	init_filter(&f, &FWPM_LAYER_ALE_AUTH_CONNECT_V4, FWP_ACTION_PERMIT);
	f.filterKey = other;
	f.flags = FWPM_FILTER_FLAG_PERSISTENT;
	f.subLayerKey = sub;
	EXPECT(FwpmFilterAdd0(engine, &f, NULL, NULL), FWP_E_LIFETIME_MISMATCH);	/* another provider */
	f.providerKey = (GUID *)&prov;
	cond.fieldKey = FWPM_CONDITION_IP_REMOTE_ADDRESS;
	cond.conditionValue.type = FWP_V4_ADDR_MASK;
	cond.conditionValue.v4AddrMask = &m4;
	f.filterCondition = &cond;
	f.numFilterConditions = 1;
	EXPECT(FwpmFilterAdd0(engine, &f, NULL, NULL), 0);
	/* objects of a provider whose service isn't started automatically aren't used */
	q.providerKey = context;
	q.displayData.name = (WCHAR *)L"service";
	q.serviceName = (WCHAR *)L"no such service";
	q.flags = FWPM_PROVIDER_FLAG_PERSISTENT;
	EXPECT(FwpmProviderAdd0(engine, &q, NULL), 0);
	EXPECT(add_sublayer(engine, &callout, &context, FWPM_SUBLAYER_FLAG_PERSISTENT), 0);

	control_engine(FALSE);
	control_engine(TRUE);
	engine = NULL;
	EXPECT(FwpmProviderGetByKey0(old, &prov, &p), FWP_E_SESSION_ABORTED);
	EXPECT(FwpmEngineClose0(old), 0);
	EXPECT(FwpmEngineOpen0(NULL, RPC_C_AUTHN_WINNT, NULL, NULL, &engine), 0);

	EXPECT(FwpmProviderGetByKey0(engine, &other, &p), FWP_E_PROVIDER_NOT_FOUND);
	EXPECT(FwpmProviderGetByKey0(engine, &prov, &p), 0);
	CHECK(p && p->flags == FWPM_PROVIDER_FLAG_PERSISTENT, "flags %#x", p ? p->flags : 0);
	FwpmFreeMemory0((void **)&p);
	EXPECT(FwpmProviderGetByKey0(engine, &context, &p), 0);
	CHECK(p && p->flags == (FWPM_PROVIDER_FLAG_PERSISTENT | FWPM_PROVIDER_FLAG_DISABLED), "flags %#x", p ? p->flags : 0);
	FwpmFreeMemory0((void **)&p);
	EXPECT(FwpmSubLayerGetByKey0(engine, &callout, &s), FWP_E_SUBLAYER_NOT_FOUND);
	EXPECT(FwpmSubLayerGetByKey0(engine, &sub, &s), 0);
	CHECK(s && s->weight == 0x1234, "weight");
	FwpmFreeMemory0((void **)&s);
	EXPECT(FwpmFilterGetByKey0(engine, &other, &g), 0);
	CHECK(g && g->numFilterConditions == 1 && g->filterCondition[0].conditionValue.v4AddrMask->mask == 0xff000000 &&
	      g->filterId, "filter changed");
	FwpmFreeMemory0((void **)&g);

	EXPECT(FwpmFilterDeleteByKey0(engine, &other), 0);
	EXPECT(FwpmSubLayerDeleteByKey0(engine, &sub), 0);
	EXPECT(FwpmProviderDeleteByKey0(engine, &prov), 0);
	EXPECT(FwpmProviderDeleteByKey0(engine, &context), 0);
}

static void test_rest(void)
{
	FWPM_NET_EVENT0 **events = NULL;
	IPSEC_SA_DETAILS0 **sas = NULL;
	IPSEC_STATISTICS0 stats;
	HANDLE enumeration = NULL;
	UINT32 count = 99;

	EXPECT(FwpmNetEventCreateEnumHandle0(engine, NULL, &enumeration), 0);
	EXPECT(FwpmNetEventEnum0(engine, enumeration, 100, &events, &count), 0);
	CHECK(events != NULL, "no array");
	FwpmFreeMemory0((void **)&events);
	EXPECT(FwpmNetEventDestroyEnumHandle0(engine, enumeration), 0);
	EXPECT(IPsecSaCreateEnumHandle0(engine, NULL, &enumeration), 0);
	EXPECT(IPsecSaEnum0(engine, enumeration, 100, &sas, &count), 0);
	CHECK(count == 0, "%u", count);
	FwpmFreeMemory0((void **)&sas);
	EXPECT(IPsecSaDestroyEnumHandle0(engine, enumeration), 0);
	EXPECT(IPsecGetStatistics0(engine, &stats), 0);
}

/* what filters do with sockets */

static HANDLE rules;    /* a dynamic session */
static USHORT tcp_port, udp_port;
static SOCKET listener = INVALID_SOCKET, udp_server = INVALID_SOCKET;

static SOCKADDR_IN loopback(USHORT port)
{
	SOCKADDR_IN addr = {0};

	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	return addr;
}

/* a socket for 127.0.0.1 that has a port, or the error */
static SOCKET open_socket(int type, USHORT *port)
{
	SOCKET s = socket(AF_INET, type, 0);
	SOCKADDR_IN addr = loopback(0);
	DWORD timeout = 10000;
	int len = sizeof(addr), err;

	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (char *)&timeout, sizeof(timeout));
	if (bind(s, (SOCKADDR *)&addr, sizeof(addr))) {
		err = WSAGetLastError();
		closesocket(s);
		WSASetLastError(err);
		return INVALID_SOCKET;
	}
	getsockname(s, (SOCKADDR *)&addr, &len);
	*port = ntohs(addr.sin_port);
	return s;
}

static BOOL readable(SOCKET s, int ms)
{
	struct timeval tv = {ms / 1000, ms % 1000 * 1000};
	fd_set set;

	FD_ZERO(&set);
	FD_SET(s, &set);
	return select(0, &set, NULL, NULL, &tv) == 1;
}

static void set_block(SOCKET s, u_long nonblock)
{
	CHECK(!ioctlsocket(s, FIONBIO, &nonblock), "%d", WSAGetLastError());
}

/* 0 if a connection to the listener works, or the error of connect */
static int try_tcp(void)
{
	SOCKET c = socket(AF_INET, SOCK_STREAM, 0), a;
	SOCKADDR_IN addr = loopback(tcp_port);
	char buf[4] = "";
	int err = 0;

	if (connect(c, (SOCKADDR *)&addr, sizeof(addr))) err = WSAGetLastError();
	else {
		CHECK(readable(listener, 5000), "no connection");
		a = accept(listener, NULL, NULL);
		CHECK(a != INVALID_SOCKET, "%d", WSAGetLastError());
		CHECK(send(c, "abc", 3, 0) == 3, "%d", WSAGetLastError());
		CHECK(recv(a, buf, 3, 0) == 3 && !memcmp(buf, "abc", 3), "%d", WSAGetLastError());
		closesocket(a);
	}
	closesocket(c);
	return err;
}

/* the same for a datagram */
static int try_udp(void)
{
	SOCKET c = socket(AF_INET, SOCK_DGRAM, 0);
	SOCKADDR_IN addr = loopback(udp_port);
	char buf[4] = "";
	int err = 0;

	if (sendto(c, "abc", 3, 0, (SOCKADDR *)&addr, sizeof(addr)) != 3) err = WSAGetLastError();
	else {
		CHECK(readable(udp_server, 5000), "no datagram");
		CHECK(recv(udp_server, buf, 3, 0) == 3, "%d", WSAGetLastError());
	}
	closesocket(c);
	return err;
}

static UINT64 add_rule(const GUID *layer, const GUID *sublayer, UINT32 action, UINT32 flags, UINT8 weight,
		       FWPM_FILTER_CONDITION0 *conditions, UINT32 count)
{
	FWPM_FILTER0 f;
	UINT64 id = 0;

	init_filter(&f, layer, action);
	if (sublayer) f.subLayerKey = *sublayer;
	f.flags = flags;
	f.weight.type = FWP_UINT8;
	f.weight.uint8 = weight;
	f.filterCondition = conditions;
	f.numFilterConditions = count;
	if (action & FWP_ACTION_FLAG_CALLOUT) f.action.calloutKey = callout;
	EXPECT(FwpmFilterAdd0(rules, &f, NULL, &id), 0);
	return id;
}

static void remove_rule(UINT64 id)
{
	EXPECT(FwpmFilterDeleteById0(rules, id), 0);
}

/* does a block filter with this condition and one for the port apply to connections? */
static BOOL blocks(const GUID *field, FWP_MATCH_TYPE match, FWP_DATA_TYPE type, UINT64 data)
{
	FWPM_FILTER_CONDITION0 cond[2] = {{{0}}};
	UINT64 id;
	int err;

	cond[0].fieldKey = FWPM_CONDITION_IP_REMOTE_PORT;
	cond[0].conditionValue.type = FWP_UINT16;
	cond[0].conditionValue.uint16 = tcp_port;
	cond[1].fieldKey = *field;
	cond[1].matchType = match;
	cond[1].conditionValue.type = type;
	if (type == FWP_UINT64) cond[1].conditionValue.uint64 = &data;
	else if (type == FWP_UINT8) cond[1].conditionValue.uint8 = data;
	else if (type == FWP_UINT16) cond[1].conditionValue.uint16 = data;
	else if (type == FWP_UINT32) cond[1].conditionValue.uint32 = data;
	else cond[1].conditionValue.byteBlob = (void *)(ULONG_PTR)data;
	id = add_rule(&FWPM_LAYER_ALE_AUTH_CONNECT_V4, NULL, FWP_ACTION_BLOCK, 0, 1, cond, 2);
	err = try_tcp();
	CHECK(!err || err == WSAEACCES, "%d", err);
	remove_rule(id);
	return err != 0;
}

#define PTR(x) ((UINT64)(ULONG_PTR)(x))

static void test_block_connect(void)
{
	FWP_V4_ADDR_AND_MASK net = {INADDR_LOOPBACK, 0xff000000}, other_net = {0x0a000000, 0xff000000};
	FWP_RANGE0 range = {{FWP_UINT16}, {FWP_UINT16}};
	FWP_BYTE_BLOB *app = NULL, *other_app = NULL, sd_blob;
	WCHAR path[MAX_PATH];
	PSECURITY_DESCRIPTOR sd;
	NET_LUID luid;
	ULONG size;
	UINT64 id;
	int i;

	CHECK(!try_tcp(), "can't connect");
	id = add_rule(&FWPM_LAYER_ALE_AUTH_CONNECT_V4, NULL, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	CHECK(try_tcp() == WSAEACCES, "not blocked");
	CHECK(try_udp() == WSAEACCES, "not blocked");
	remove_rule(id);
	CHECK(!try_tcp(), "still blocked");
	CHECK(!try_udp(), "still blocked");

	CHECK(blocks(&FWPM_CONDITION_IP_PROTOCOL, FWP_MATCH_EQUAL, FWP_UINT8, IPPROTO_TCP), "protocol");
	CHECK(!blocks(&FWPM_CONDITION_IP_PROTOCOL, FWP_MATCH_EQUAL, FWP_UINT8, IPPROTO_UDP), "other protocol");
	CHECK(blocks(&FWPM_CONDITION_IP_REMOTE_ADDRESS, FWP_MATCH_EQUAL, FWP_UINT32, INADDR_LOOPBACK), "address");
	CHECK(!blocks(&FWPM_CONDITION_IP_REMOTE_ADDRESS, FWP_MATCH_EQUAL, FWP_UINT32, INADDR_LOOPBACK + 1), "address");
	CHECK(blocks(&FWPM_CONDITION_IP_REMOTE_ADDRESS, FWP_MATCH_EQUAL, FWP_V4_ADDR_MASK, PTR(&net)), "network");
	CHECK(!blocks(&FWPM_CONDITION_IP_REMOTE_ADDRESS, FWP_MATCH_EQUAL, FWP_V4_ADDR_MASK, PTR(&other_net)), "network");
	CHECK(blocks(&FWPM_CONDITION_IP_REMOTE_ADDRESS, FWP_MATCH_NOT_EQUAL, FWP_V4_ADDR_MASK, PTR(&other_net)), "inverted");
	CHECK(blocks(&FWPM_CONDITION_IP_LOCAL_ADDRESS, FWP_MATCH_EQUAL, FWP_UINT32, INADDR_LOOPBACK), "local address");
	CHECK(blocks(&FWPM_CONDITION_IP_LOCAL_ADDRESS_TYPE, FWP_MATCH_EQUAL, FWP_UINT8, 1), "unicast");
	CHECK(blocks(&FWPM_CONDITION_IP_DESTINATION_ADDRESS_TYPE, FWP_MATCH_EQUAL, FWP_UINT8, 1), "unicast");
	CHECK(!blocks(&FWPM_CONDITION_IP_DESTINATION_ADDRESS_TYPE, FWP_MATCH_EQUAL, FWP_UINT8, 3), "multicast");
	CHECK(blocks(&FWPM_CONDITION_FLAGS, FWP_MATCH_FLAGS_ALL_SET, FWP_UINT32, FWP_CONDITION_FLAG_IS_LOOPBACK), "loopback");
	CHECK(!blocks(&FWPM_CONDITION_FLAGS, FWP_MATCH_FLAGS_NONE_SET, FWP_UINT32, FWP_CONDITION_FLAG_IS_LOOPBACK), "loopback");
	range.valueLow.uint16 = tcp_port - 1;
	range.valueHigh.uint16 = tcp_port;
	CHECK(blocks(&FWPM_CONDITION_IP_REMOTE_PORT, FWP_MATCH_RANGE, FWP_RANGE_TYPE, PTR(&range)), "range");
	/* conditions with the same field are alternatives */
	CHECK(blocks(&FWPM_CONDITION_IP_REMOTE_PORT, FWP_MATCH_EQUAL, FWP_UINT16, 1), "alternatives");

	for (i = 1; i < 100; i++) {
		MIB_IF_ROW2 row = {{0}};

		row.InterfaceIndex = i;
		if (!GetIfEntry2(&row) && row.Type == IF_TYPE_SOFTWARE_LOOPBACK) break;
	}
	CHECK(!ConvertInterfaceIndexToLuid(i, &luid), "no loopback interface");
	CHECK(blocks(&FWPM_CONDITION_IP_LOCAL_INTERFACE, FWP_MATCH_EQUAL, FWP_UINT64, luid.Value), "interface");
	CHECK(!blocks(&FWPM_CONDITION_IP_LOCAL_INTERFACE, FWP_MATCH_NOT_EQUAL, FWP_UINT64, luid.Value), "interface");
	CHECK(blocks(&FWPM_CONDITION_INTERFACE_TYPE, FWP_MATCH_EQUAL, FWP_UINT32, IF_TYPE_SOFTWARE_LOOPBACK), "interface type");
	CHECK(!blocks(&FWPM_CONDITION_TUNNEL_TYPE, FWP_MATCH_EQUAL, FWP_UINT32, 1), "tunnel type");

	GetModuleFileNameW(NULL, path, MAX_PATH);
	EXPECT(FwpmGetAppIdFromFileName0(path, &app), 0);
	EXPECT(FwpmGetAppIdFromFileName0(L"C:\\windows\\system32\\cmd.exe", &other_app), 0);
	if (app && other_app) {
		CHECK(blocks(&FWPM_CONDITION_ALE_APP_ID, FWP_MATCH_EQUAL, FWP_BYTE_BLOB_TYPE, PTR(app)), "program");
		CHECK(!blocks(&FWPM_CONDITION_ALE_APP_ID, FWP_MATCH_EQUAL, FWP_BYTE_BLOB_TYPE, PTR(other_app)), "other program");
	}
	FwpmFreeMemory0((void **)&app);
	FwpmFreeMemory0((void **)&other_app);

	for (i = 0; i < 2; i++) {
		ConvertStringSecurityDescriptorToSecurityDescriptorW(i ? L"O:SYG:SYD:(A;;CC;;;S-1-5-20)" :
				L"O:SYG:SYD:(A;;CC;;;IU)(A;;CC;;;BA)(A;;CC;;;WD)", SDDL_REVISION_1, &sd, &size);
		sd_blob.data = sd;
		sd_blob.size = size;
		CHECK(blocks(&FWPM_CONDITION_ALE_USER_ID, FWP_MATCH_EQUAL, FWP_SECURITY_DESCRIPTOR_TYPE, PTR(&sd_blob)) == !i,
		      "user %d", i);
		LocalFree(sd);
	}
}

static void test_arbitration(void)
{
	const GUID *layer = &FWPM_LAYER_ALE_AUTH_CONNECT_V4;
	FWPM_SUBLAYER0 low = {{0}};
	FWPM_CALLOUT0 c = {{0}};
	UINT64 a, b;

	EXPECT(add_sublayer(rules, &sub, NULL, 0), 0);
	low.subLayerKey = other;
	low.displayData.name = (WCHAR *)L"low";
	low.weight = 0x1000;
	EXPECT(FwpmSubLayerAdd0(rules, &low, NULL), 0);
	c.calloutKey = callout;
	c.displayData.name = (WCHAR *)L"callout";
	c.applicableLayer = *layer;
	EXPECT(FwpmCalloutAdd0(rules, &c, NULL, NULL), 0);

	/* in a sublayer the weight decides */
	a = add_rule(layer, &sub, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	b = add_rule(layer, &sub, FWP_ACTION_PERMIT, 0, 2, NULL, 0);
	CHECK(!try_tcp(), "blocked");
	remove_rule(b);
	CHECK(try_tcp() == WSAEACCES, "not blocked");
	b = add_rule(layer, &sub, FWP_ACTION_PERMIT, 0, 0, NULL, 0);
	CHECK(try_tcp() == WSAEACCES, "not blocked");
	remove_rule(b);
	/* another one can't allow what a sublayer has blocked, but block what was allowed */
	b = add_rule(layer, &other, FWP_ACTION_PERMIT, 0, 5, NULL, 0);
	CHECK(try_tcp() == WSAEACCES, "not blocked");
	remove_rule(a);
	remove_rule(b);
	a = add_rule(layer, &sub, FWP_ACTION_PERMIT, 0, 1, NULL, 0);
	b = add_rule(layer, &other, FWP_ACTION_BLOCK, 0, 5, NULL, 0);
	CHECK(try_tcp() == WSAEACCES, "not blocked");
	remove_rule(a);
	/* unless it was for good */
	a = add_rule(layer, &sub, FWP_ACTION_PERMIT, FWPM_FILTER_FLAG_CLEAR_ACTION_RIGHT, 1, NULL, 0);
	CHECK(!try_tcp(), "blocked");
	remove_rule(a);
	remove_rule(b);

	/* there is no driver for this callout */
	a = add_rule(layer, &sub, FWP_ACTION_CALLOUT_TERMINATING, 0, 1, NULL, 0);
	CHECK(try_tcp() == WSAEACCES, "not blocked");
	remove_rule(a);
	a = add_rule(layer, &sub, FWP_ACTION_CALLOUT_TERMINATING, FWPM_FILTER_FLAG_PERMIT_IF_CALLOUT_UNREGISTERED, 1, NULL, 0);
	CHECK(!try_tcp(), "blocked");
	remove_rule(a);
	a = add_rule(layer, &sub, FWP_ACTION_CALLOUT_INSPECTION, 0, 1, NULL, 0);
	CHECK(!try_tcp(), "blocked");
	remove_rule(a);

	/* what an aborted transaction did has no effect, and that of others comes with the commit */
	EXPECT(FwpmTransactionBegin0(rules, 0), 0);
	add_rule(layer, &sub, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	CHECK(!try_tcp(), "blocked");
	EXPECT(FwpmTransactionAbort0(rules), 0);
	CHECK(!try_tcp(), "blocked");
	EXPECT(FwpmTransactionBegin0(rules, 0), 0);
	a = add_rule(layer, &sub, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	CHECK(!try_tcp(), "blocked");
	EXPECT(FwpmTransactionCommit0(rules), 0);
	CHECK(try_tcp() == WSAEACCES, "not blocked");
	remove_rule(a);
}

static void test_block_server(void)
{
	SOCKADDR_IN addr = loopback(tcp_port);
	FWPM_FILTER_CONDITION0 cond = {{0}};
	OVERLAPPED ov = {0};
	LPFN_ACCEPTEX accept_ex = NULL;
	GUID guid = WSAID_ACCEPTEX;
	SOCKET s, c, a;
	char buf[200] = "";
	USHORT port;
	DWORD size;
	UINT64 id;
	int ret;

	/* bind */
	id = add_rule(&FWPM_LAYER_ALE_RESOURCE_ASSIGNMENT_V4, NULL, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	s = open_socket(SOCK_STREAM, &port);
	CHECK(s == INVALID_SOCKET && WSAGetLastError() == WSAEACCES, "%d", WSAGetLastError());
	/* a client that doesn't call bind gets a port too */
	CHECK(try_tcp() == WSAEACCES, "not blocked");
	CHECK(try_udp() == WSAEACCES, "not blocked");
	remove_rule(id);
	cond.fieldKey = FWPM_CONDITION_IP_LOCAL_PORT;
	cond.conditionValue.type = FWP_UINT16;
	cond.conditionValue.uint16 = 7777;
	id = add_rule(&FWPM_LAYER_ALE_RESOURCE_ASSIGNMENT_V4, NULL, FWP_ACTION_BLOCK, 0, 1, &cond, 1);
	s = open_socket(SOCK_STREAM, &port);
	CHECK(s != INVALID_SOCKET, "%d", WSAGetLastError());
	closesocket(s);
	s = socket(AF_INET, SOCK_STREAM, 0);
	addr.sin_port = htons(7777);
	CHECK(bind(s, (SOCKADDR *)&addr, sizeof(addr)) && WSAGetLastError() == WSAEACCES, "%d", WSAGetLastError());
	remove_rule(id);
	/* the socket can still be used */
	addr.sin_port = 0;
	CHECK(!bind(s, (SOCKADDR *)&addr, sizeof(addr)), "%d", WSAGetLastError());

	/* listen */
	id = add_rule(&FWPM_LAYER_ALE_AUTH_LISTEN_V4, NULL, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	CHECK(listen(s, 1) && WSAGetLastError() == WSAEACCES, "%d", WSAGetLastError());
	CHECK(!try_tcp(), "blocked");
	remove_rule(id);
	CHECK(!listen(s, 1), "%d", WSAGetLastError());
	closesocket(s);

	/* a connection that arrives */
	id = add_rule(&FWPM_LAYER_ALE_AUTH_RECV_ACCEPT_V4, NULL, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	addr = loopback(tcp_port);
	c = socket(AF_INET, SOCK_STREAM, 0);
	set_block(c, 1);
	connect(c, (SOCKADDR *)&addr, sizeof(addr));
	CHECK(!readable(listener, 300), "the connection arrived");
	set_block(listener, 1);
	a = accept(listener, NULL, NULL);
	CHECK(a == INVALID_SOCKET && WSAGetLastError() == WSAEWOULDBLOCK, "%d", WSAGetLastError());
	set_block(listener, 0);
	closesocket(c);

	/* AcceptEx waits for one that is allowed */
	a = socket(AF_INET, SOCK_STREAM, 0);
	WSAIoctl(listener, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid), &accept_ex, sizeof(accept_ex), &size, NULL, NULL);
	ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	ret = accept_ex(listener, a, buf, 0, sizeof(addr) + 16, sizeof(addr) + 16, &size, &ov);
	CHECK(!ret && WSAGetLastError() == ERROR_IO_PENDING, "%d", WSAGetLastError());
	c = socket(AF_INET, SOCK_STREAM, 0);
	set_block(c, 1);
	connect(c, (SOCKADDR *)&addr, sizeof(addr));
	CHECK(WaitForSingleObject(ov.hEvent, 300) == WAIT_TIMEOUT, "accepted");
	closesocket(c);
	remove_rule(id);
	c = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(!connect(c, (SOCKADDR *)&addr, sizeof(addr)), "%d", WSAGetLastError());
	CHECK(!WaitForSingleObject(ov.hEvent, 5000), "not accepted");
	CHECK(GetOverlappedResult((HANDLE)listener, &ov, &size, FALSE), "%lu", GetLastError());
	closesocket(c);
	closesocket(a);
	CloseHandle(ov.hEvent);
	CHECK(!try_tcp(), "blocked");
}

static void test_block_datagrams(void)
{
	SOCKADDR_IN addr, from;
	FWPM_FILTER_CONDITION0 cond = {{0}};
	int len = sizeof(from), i;
	char buf[16] = "";
	USHORT port;
	SOCKET c;
	UINT64 id;

	/* datagrams that arrive */
	id = add_rule(&FWPM_LAYER_ALE_AUTH_RECV_ACCEPT_V4, NULL, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	c = open_socket(SOCK_DGRAM, &port);
	addr = loopback(udp_port);
	for (i = 0; i < 3; i++)
		CHECK(sendto(c, "lost", 4, 0, (SOCKADDR *)&addr, sizeof(addr)) == 4, "%d", WSAGetLastError());
	CHECK(!readable(udp_server, 300), "a datagram arrived");
	set_block(udp_server, 1);
	CHECK(recv(udp_server, buf, sizeof(buf), 0) == -1 && WSAGetLastError() == WSAEWOULDBLOCK, "%d", WSAGetLastError());
	set_block(udp_server, 0);

	/* the answer to one that was sent */
	from = loopback(port);
	CHECK(sendto(udp_server, "hello", 5, 0, (SOCKADDR *)&from, sizeof(from)) == 5, "%d", WSAGetLastError());
	CHECK(readable(c, 5000), "no answer");
	CHECK(recvfrom(c, buf, sizeof(buf), 0, (SOCKADDR *)&from, &len) == 5 && !memcmp(buf, "hello", 5), "%d", WSAGetLastError());
	CHECK(ntohs(from.sin_port) == udp_port, "%u", ntohs(from.sin_port));
	remove_rule(id);
	CHECK(sendto(c, "again", 5, 0, (SOCKADDR *)&addr, sizeof(addr)) == 5, "%d", WSAGetLastError());
	CHECK(recv(udp_server, buf, sizeof(buf), 0) == 5 && !memcmp(buf, "again", 5), "%d", WSAGetLastError());

	/* one destination only */
	cond.fieldKey = FWPM_CONDITION_IP_REMOTE_PORT;
	cond.conditionValue.type = FWP_UINT16;
	cond.conditionValue.uint16 = udp_port;
	id = add_rule(&FWPM_LAYER_ALE_AUTH_CONNECT_V4, NULL, FWP_ACTION_BLOCK, 0, 1, &cond, 1);
	CHECK(sendto(c, "x", 1, 0, (SOCKADDR *)&addr, sizeof(addr)) == -1 && WSAGetLastError() == WSAEACCES, "%d", WSAGetLastError());
	from = loopback(port);
	CHECK(sendto(c, "self", 4, 0, (SOCKADDR *)&from, sizeof(from)) == 4, "%d", WSAGetLastError());
	CHECK(recv(c, buf, sizeof(buf), 0) == 4, "%d", WSAGetLastError());
	CHECK(connect(c, (SOCKADDR *)&addr, sizeof(addr)) && WSAGetLastError() == WSAEACCES, "%d", WSAGetLastError());
	remove_rule(id);
	CHECK(!connect(c, (SOCKADDR *)&addr, sizeof(addr)), "%d", WSAGetLastError());
	CHECK(send(c, "conn", 4, 0) == 4, "%d", WSAGetLastError());
	CHECK(recv(udp_server, buf, sizeof(buf), 0) == 4, "%d", WSAGetLastError());
	id = add_rule(&FWPM_LAYER_ALE_AUTH_CONNECT_V4, NULL, FWP_ACTION_BLOCK, 0, 1, &cond, 1);
	CHECK(send(c, "x", 1, 0) == -1 && WSAGetLastError() == WSAEACCES, "%d", WSAGetLastError());
	remove_rule(id);
	CHECK(send(c, "back", 4, 0) == 4, "%d", WSAGetLastError());
	CHECK(recv(udp_server, buf, sizeof(buf), 0) == 4 && !memcmp(buf, "back", 4), "%d", WSAGetLastError());
	closesocket(c);
}

/* a connection that isn't allowed any more stands still */
static void test_existing(void)
{
	SOCKET c = socket(AF_INET, SOCK_STREAM, 0), a;
	SOCKADDR_IN addr = loopback(tcp_port);
	char buf[16];
	UINT64 id;
	int ret;

	CHECK(!connect(c, (SOCKADDR *)&addr, sizeof(addr)), "%d", WSAGetLastError());
	a = accept(listener, NULL, NULL);
	CHECK(a != INVALID_SOCKET, "%d", WSAGetLastError());
	CHECK(send(a, "one", 3, 0) == 3, "%d", WSAGetLastError());
	CHECK(recv(c, buf, 3, 0) == 3, "%d", WSAGetLastError());

	id = add_rule(&FWPM_LAYER_ALE_AUTH_CONNECT_V4, NULL, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	send(a, "two", 3, 0);
	CHECK(!readable(c, 500), "data arrived");
	set_block(c, 1);
	ret = send(c, "abc", 3, 0);
	CHECK(ret == -1 && WSAGetLastError() == WSAEWOULDBLOCK, "%d %d", ret, WSAGetLastError());
	set_block(c, 0);
	remove_rule(id);
	CHECK(readable(c, 10000), "no data");
	CHECK(recv(c, buf, 3, 0) == 3 && !memcmp(buf, "two", 3), "%d", WSAGetLastError());
	CHECK(send(c, "abc", 3, 0) == 3, "%d", WSAGetLastError());
	CHECK(readable(a, 5000), "no data");
	CHECK(recv(a, buf, 3, 0) == 3, "%d", WSAGetLastError());
	closesocket(a);
	closesocket(c);
}

static struct {
	HANDLE event;
	LONG count;
	USHORT port;     /* that we look for */
	UINT64 filter;
	UINT16 layer;
	UINT32 flags, local, remote, direction;
	UINT8 proto;
	BOOL loopback, app, sid;
} blocked;

static void check_blocked(const FWPM_NET_EVENT_HEADER0 *h)
{
	WCHAR path[MAX_PATH];
	FWP_BYTE_BLOB *app = NULL;

	blocked.flags = h->flags;
	blocked.local = h->localAddrV4;
	blocked.remote = h->remoteAddrV4;
	blocked.proto = h->ipProtocol;
	blocked.sid = h->userId && IsValidSid(h->userId);
	GetModuleFileNameW(NULL, path, MAX_PATH);
	EXPECT(FwpmGetAppIdFromFileName0(path, &app), 0);
	blocked.app = app && app->size == h->appId.size && !memcmp(app->data, h->appId.data, app->size);
	if (!blocked.app) printf("application \"%ls\", not \"%ls\"\n", h->appId.data ? (WCHAR *)h->appId.data : L"", app ? (WCHAR *)app->data : L"");
	FwpmFreeMemory0((void **)&app);
}

static void CALLBACK event_callback(void *ctx, const FWPM_NET_EVENT1 *event)
{
	CHECK(ctx == &blocked, "%p", ctx);
	CHECK(event->type == FWPM_NET_EVENT_TYPE_CLASSIFY_DROP, "%u", event->type);
	if (event->type != FWPM_NET_EVENT_TYPE_CLASSIFY_DROP || event->header.remotePort != blocked.port) return;
	check_blocked((const FWPM_NET_EVENT_HEADER0 *)&event->header);
	blocked.filter = event->classifyDrop->filterId;
	blocked.layer = event->classifyDrop->layerId;
	blocked.direction = event->classifyDrop->msFwpDirection;
	blocked.loopback = event->classifyDrop->isLoopback;
	InterlockedIncrement(&blocked.count);
	SetEvent(blocked.event);
}

static void test_events(void)
{
	const UINT32 flags = FWPM_NET_EVENT_FLAG_IP_PROTOCOL_SET | FWPM_NET_EVENT_FLAG_LOCAL_ADDR_SET |
			     FWPM_NET_EVENT_FLAG_REMOTE_ADDR_SET | FWPM_NET_EVENT_FLAG_LOCAL_PORT_SET |
			     FWPM_NET_EVENT_FLAG_REMOTE_PORT_SET | FWPM_NET_EVENT_FLAG_APP_ID_SET |
			     FWPM_NET_EVENT_FLAG_USER_ID_SET | FWPM_NET_EVENT_FLAG_IP_VERSION_SET;
	FWPM_NET_EVENT_ENUM_TEMPLATE0 template = {{0}};
	FWPM_NET_EVENT_SUBSCRIPTION0 subscription = {0};
	HANDLE handle = NULL, enumeration = NULL;
	FWPM_FILTER_CONDITION0 cond = {{0}};
	FWPM_NET_EVENT0 **events0 = NULL;
	FWPM_NET_EVENT1 **events1 = NULL;
	FWPM_NET_EVENT2 **events = NULL;
	FWP_VALUE0 value = {FWP_UINT32}, *old = NULL;
	FWPM_LAYER0 *layer = NULL;
	UINT32 count = 0, i, n;
	UINT64 id;

	blocked.event = CreateEventW(NULL, FALSE, FALSE, NULL);
	blocked.port = tcp_port;
	EXPECT(FwpmNetEventSubscribe0(rules, &subscription, event_callback, &blocked, &handle), 0);
	id = add_rule(&FWPM_LAYER_ALE_AUTH_CONNECT_V4, NULL, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	CHECK(try_tcp() == WSAEACCES, "not blocked");
	CHECK(!WaitForSingleObject(blocked.event, 5000), "no event");
	CHECK((blocked.flags & flags) == flags, "%#x", blocked.flags);
	CHECK(blocked.filter == id, "%llu %llu", blocked.filter, id);
	EXPECT(FwpmLayerGetByKey0(rules, &FWPM_LAYER_ALE_AUTH_CONNECT_V4, &layer), 0);
	CHECK(layer && blocked.layer == layer->layerId, "%u %u", blocked.layer, layer ? layer->layerId : 0);
	FwpmFreeMemory0((void **)&layer);
	CHECK(blocked.remote == INADDR_LOOPBACK, "%#x", blocked.remote);
	CHECK(blocked.local == INADDR_LOOPBACK, "%#x", blocked.local);
	CHECK(blocked.proto == IPPROTO_TCP, "%u", blocked.proto);
	CHECK(blocked.direction == 0x3901, "%#x", blocked.direction);
	CHECK(blocked.loopback, "not loopback");
	CHECK(blocked.app, "wrong program");
	CHECK(blocked.sid, "no user");
	EXPECT(FwpmNetEventUnsubscribe0(rules, handle), 0);
	i = blocked.count;
	CHECK(try_tcp() == WSAEACCES, "not blocked");
	CHECK(WaitForSingleObject(blocked.event, 300) == WAIT_TIMEOUT, "an event");
	CHECK(blocked.count == (LONG)i, "%ld", blocked.count);

	/* they can be enumerated too */
	GetSystemTimeAsFileTime(&template.endTime);
	template.endTime.dwHighDateTime++;
	cond.fieldKey = FWPM_CONDITION_IP_REMOTE_PORT;
	cond.conditionValue.type = FWP_UINT16;
	cond.conditionValue.uint16 = tcp_port;
	template.filterCondition = &cond;
	template.numFilterConditions = 1;
	EXPECT(FwpmNetEventCreateEnumHandle0(rules, &template, &enumeration), 0);
	EXPECT(FwpmNetEventEnum2(rules, enumeration, 1000, &events, &count), 0);
	CHECK(count >= 2, "%u", count);
	for (i = n = 0; i < count; i++) {
		CHECK(events[i]->type == FWPM_NET_EVENT_TYPE_CLASSIFY_DROP, "%u", events[i]->type);
		CHECK(events[i]->header.remotePort == tcp_port, "%u", events[i]->header.remotePort);
		CHECK(events[i]->header.addressFamily == FWP_AF_INET, "%u", events[i]->header.addressFamily);
		if (events[i]->classifyDrop->filterId == id) n++;
	}
	CHECK(n == 2, "%u", n);
	FwpmFreeMemory0((void **)&events);
	EXPECT(FwpmNetEventDestroyEnumHandle0(rules, enumeration), 0);
	EXPECT(FwpmNetEventCreateEnumHandle0(rules, &template, &enumeration), 0);
	EXPECT(FwpmNetEventEnum0(rules, enumeration, 1, &events0, &count), 0);
	CHECK(count == 1 && events0[0]->type == FWPM_NET_EVENT_TYPE_CLASSIFY_DROP && events0[0]->classifyDrop->filterId, "%u", count);
	FwpmFreeMemory0((void **)&events0);
	EXPECT(FwpmNetEventEnum1(rules, enumeration, 1, &events1, &count), 0);
	CHECK(count == 1 && events1[0]->type == FWPM_NET_EVENT_TYPE_CLASSIFY_DROP && events1[0]->classifyDrop->filterId, "%u", count);
	FwpmFreeMemory0((void **)&events1);
	EXPECT(FwpmNetEventDestroyEnumHandle0(rules, enumeration), 0);

	/* unless somebody doesn't want them */
	EXPECT(FwpmEngineGetOption0(engine, FWPM_ENGINE_COLLECT_NET_EVENTS, &old), 0);
	EXPECT(FwpmEngineSetOption0(engine, FWPM_ENGINE_COLLECT_NET_EVENTS, &value), 0);
	EXPECT(FwpmNetEventCreateEnumHandle0(rules, &template, &enumeration), FWP_E_NET_EVENTS_DISABLED);
	value.uint32 = old ? old->uint32 : 1;
	EXPECT(FwpmEngineSetOption0(engine, FWPM_ENGINE_COLLECT_NET_EVENTS, &value), 0);
	FwpmFreeMemory0((void **)&old);
	remove_rule(id);
	CloseHandle(blocked.event);
}

/* the same filters for IPv6, where a socket can also be used for IPv4 */
static void test_ipv6(void)
{
	SOCKADDR_IN6 addr = {AF_INET6}, addr6;
	SOCKADDR_IN addr4;
	SOCKET s = socket(AF_INET6, SOCK_STREAM, 0), c;
	int len = sizeof(addr), off = 0;
	UINT64 id;

	addr.sin6_addr = in6addr_loopback;
	if (s == INVALID_SOCKET || bind(s, (SOCKADDR *)&addr, sizeof(addr))) {
		printf("no IPv6 here, error %d\n", WSAGetLastError());
		if (s != INVALID_SOCKET) closesocket(s);
		return;
	}
	closesocket(s);
	s = socket(AF_INET6, SOCK_STREAM, 0);
	setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (char *)&off, sizeof(off));
	addr.sin6_addr = in6addr_any;
	CHECK(!bind(s, (SOCKADDR *)&addr, sizeof(addr)), "%d", WSAGetLastError());
	CHECK(!listen(s, 5), "%d", WSAGetLastError());
	getsockname(s, (SOCKADDR *)&addr, &len);
	addr4 = loopback(ntohs(addr.sin6_port));
	addr6 = addr;
	addr6.sin6_addr = in6addr_loopback;

	id = add_rule(&FWPM_LAYER_ALE_AUTH_CONNECT_V6, NULL, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	c = socket(AF_INET6, SOCK_STREAM, 0);
	CHECK(connect(c, (SOCKADDR *)&addr6, sizeof(addr6)) && WSAGetLastError() == WSAEACCES, "%d", WSAGetLastError());
	closesocket(c);
	c = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(!connect(c, (SOCKADDR *)&addr4, sizeof(addr4)), "%d", WSAGetLastError());
	closesocket(c);
	remove_rule(id);

	/* the filters for IPv4 count for its connections */
	CHECK(readable(s, 5000), "no connection");
	closesocket(accept(s, NULL, NULL));
	id = add_rule(&FWPM_LAYER_ALE_AUTH_RECV_ACCEPT_V4, NULL, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	c = socket(AF_INET, SOCK_STREAM, 0);
	set_block(c, 1);
	connect(c, (SOCKADDR *)&addr4, sizeof(addr4));
	CHECK(!readable(s, 300), "a connection");
	closesocket(c);
	c = socket(AF_INET6, SOCK_STREAM, 0);
	CHECK(!connect(c, (SOCKADDR *)&addr6, sizeof(addr6)), "%d", WSAGetLastError());
	CHECK(readable(s, 5000), "no connection");
	closesocket(c);
	remove_rule(id);
	closesocket(s);
}

static void test_filtering(void)
{
	rules = open_flags(FWPM_SESSION_FLAG_DYNAMIC);
	listener = open_socket(SOCK_STREAM, &tcp_port);
	udp_server = open_socket(SOCK_DGRAM, &udp_port);
	CHECK(listener != INVALID_SOCKET && udp_server != INVALID_SOCKET, "no sockets");
	CHECK(!listen(listener, 5), "%d", WSAGetLastError());

	test_block_connect();
	test_arbitration();
	test_block_server();
	test_block_datagrams();
	test_existing();
	test_events();
	test_ipv6();

	/* the filters end with their session */
	add_rule(&FWPM_LAYER_ALE_AUTH_CONNECT_V4, NULL, FWP_ACTION_BLOCK, 0, 1, NULL, 0);
	CHECK(try_tcp() == WSAEACCES, "not blocked");
	EXPECT(FwpmEngineClose0(rules), 0);
	CHECK(!try_tcp(), "still blocked");
	closesocket(listener);
	closesocket(udp_server);
}

/* allow everything for a while, but have the filters look at it */
static int permit_all(int secs)
{
	const GUID *layers[] = {
		&FWPM_LAYER_ALE_RESOURCE_ASSIGNMENT_V4, &FWPM_LAYER_ALE_RESOURCE_ASSIGNMENT_V6,
		&FWPM_LAYER_ALE_AUTH_LISTEN_V4, &FWPM_LAYER_ALE_AUTH_LISTEN_V6,
		&FWPM_LAYER_ALE_AUTH_RECV_ACCEPT_V4, &FWPM_LAYER_ALE_AUTH_RECV_ACCEPT_V6,
		&FWPM_LAYER_ALE_AUTH_CONNECT_V4, &FWPM_LAYER_ALE_AUTH_CONNECT_V6,
	};
	FWPM_FILTER_CONDITION0 cond = {{0}};
	int i;

	rules = open_flags(FWPM_SESSION_FLAG_DYNAMIC);
	cond.fieldKey = FWPM_CONDITION_FLAGS;
	cond.matchType = FWP_MATCH_FLAGS_ANY_SET;
	cond.conditionValue.type = FWP_UINT32;
	cond.conditionValue.uint32 = 0x80000000;
	for (i = 0; i < 8; i++) {
		add_rule(layers[i], NULL, FWP_ACTION_BLOCK, 0, 2, &cond, 1);
		add_rule(layers[i], NULL, FWP_ACTION_PERMIT, 0, 1, NULL, 0);
	}
	printf("ready\n");
	fflush(stdout);
	Sleep(secs * 1000);
	return failures != 0;
}

int main(int argc, char **argv)
{
	WSADATA wsa;

	if (argc > 1 && !strcmp(argv[1], "crash")) {
		/* ends without closing its session */
		HANDLE h = open_flags(FWPM_SESSION_FLAG_DYNAMIC);

		EXPECT(add_provider(h, &prov, 0), 0);
		EXPECT(FwpmTransactionBegin0(h, 0), 0);
		TerminateProcess(GetCurrentProcess(), failures ? 1 : 42);
	}
	if (argc > 2 && !strcmp(argv[1], "permit")) return permit_all(atoi(argv[2]));
	WSAStartup(0x202, &wsa);
	RUN(test_open);
	RUN(test_layers);
	RUN(test_objects);
	RUN(test_conditions);
	RUN(test_enum);
	RUN(test_transactions);
	RUN(test_notifications);
	RUN(test_security);
	RUN(test_options);
	RUN(test_persistence);
	RUN(test_rest);
	RUN(test_filtering);
	{
		char cmd[MAX_PATH + 10];
		STARTUPINFOA si = {sizeof(si)};
		PROCESS_INFORMATION pi;
		FWPM_PROVIDER0 *p = NULL;
		DWORD code = 0;
		int i;

		sprintf(cmd, "\"%s\" crash", argv[0]);
		CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi), "no process");
		WaitForSingleObject(pi.hProcess, 60000);
		GetExitCodeProcess(pi.hProcess, &code);
		CHECK(code == 42, "%lu", code);
		for (i = 0; i < 50 && FwpmProviderGetByKey0(engine, &prov, &p) != FWP_E_PROVIDER_NOT_FOUND; i++) {
			FwpmFreeMemory0((void **)&p);
			Sleep(100);
		}
		CHECK(i < 50, "objects of a dead program are still there");
	}
	EXPECT(FwpmEngineClose0(engine), 0);
	return finish("wfp");
}
