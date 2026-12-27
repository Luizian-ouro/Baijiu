/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * The Windows Filtering Platform: sessions, transactions and objects of the filter engine.
 */
#define INITGUID
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <fwpmu.h>
#include <aclapi.h>
#include <sddl.h>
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

static void control_engine(BOOL start)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
	SC_HANDLE service = OpenServiceA(manager, "BFE", SERVICE_STOP | SERVICE_START | SERVICE_QUERY_STATUS);
	SERVICE_STATUS status;
	int i;

	CHECK(service != NULL, "no service");
	if (start)
		CHECK(StartServiceA(service, 0, NULL), "can't start");
	else
		CHECK(ControlService(service, SERVICE_CONTROL_STOP, &status), "can't stop");
	for (i = 0; i < 300; i++) {
		QueryServiceStatus(service, &status);
		if (status.dwCurrentState == (start ? SERVICE_RUNNING : SERVICE_STOPPED))
			break;
		Sleep(100);
	}
	CHECK(i < 300, "state %lu", status.dwCurrentState);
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
