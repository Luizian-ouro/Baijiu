/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The property system: descriptions of the system's properties, property
 * stores and their serialized form, conversions of values.
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <initguid.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <math.h>
#include <objbase.h>
#include <oleauto.h>
#include <propsys.h>
#include <propkey.h>
#include "wintest.h"

/* keys that mingw's propkey.h lacks */
#define KEY(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8, pid) \
	static const PROPERTYKEY MY_##name = { { l, w1, w2, { b1, b2, b3, b4, b5, b6, b7, b8 } }, pid }
KEY(ItemNameDisplay, 0xb725f130, 0x47ef, 0x101a, 0xa5, 0xf1, 0x02, 0x60, 0x8c, 0x9e, 0xeb, 0xac, 10);
KEY(Size, 0xb725f130, 0x47ef, 0x101a, 0xa5, 0xf1, 0x02, 0x60, 0x8c, 0x9e, 0xeb, 0xac, 12);
KEY(Image_HorizontalSize, 0x6444048f, 0x4c8b, 0x11d1, 0x8b, 0x70, 0x08, 0x00, 0x36, 0xb1, 0x1a, 0x03, 3);
KEY(Photo_Orientation, 0x14b81da1, 0x0135, 0x4d31, 0x96, 0xd9, 0x6c, 0xbf, 0xc9, 0x67, 0x1a, 0x99, 274);

/* mingw's propvarutil.h hides these from C */
#define F(ret, name, args) static ret (WINAPI *p##name) args
F(HRESULT, PSCreateSimplePropertyChange, (PKA_FLAGS, REFPROPERTYKEY, REFPROPVARIANT, REFIID, void **));
F(HRESULT, PSCreatePropertyChangeArray, (const PROPERTYKEY *, const PKA_FLAGS *, const PROPVARIANT *, UINT, REFIID, void **));
F(HRESULT, PSCreateMultiplexPropertyStore, (IUnknown **, DWORD, REFIID, void **));
F(HRESULT, PSGetPropertyFromPropertyStorage, (const void *, DWORD, REFPROPERTYKEY, PROPVARIANT *));
F(HRESULT, PSGetNamedPropertyFromPropertyStorage, (const void *, DWORD, const WCHAR *, PROPVARIANT *));
F(HRESULT, PSGetPropertyDescriptionByName, (const WCHAR *, REFIID, void **));
F(HRESULT, PSFormatForDisplay, (REFPROPERTYKEY, REFPROPVARIANT, PROPDESC_FORMAT_FLAGS, WCHAR *, DWORD));
F(HRESULT, PSEnumeratePropertyDescriptions, (PROPDESC_ENUMFILTER, REFIID, void **));
F(HRESULT, PSGetPropertyDescriptionListFromString, (const WCHAR *, REFIID, void **));
F(HRESULT, StgSerializePropVariant, (const PROPVARIANT *, void **, ULONG *));
F(HRESULT, StgDeserializePropVariant, (const void *, ULONG, PROPVARIANT *));
F(HRESULT, InitPropVariantFromStringAsVector, (const WCHAR *, PROPVARIANT *));
F(HRESULT, InitPropVariantFromStringVector, (const WCHAR **, ULONG, PROPVARIANT *));
F(HRESULT, PropVariantToStringAlloc, (const PROPVARIANT *, WCHAR **));
F(HRESULT, PropVariantToStringVectorAlloc, (const PROPVARIANT *, WCHAR ***, ULONG *));
F(HRESULT, PropVariantToInt32VectorAlloc, (const PROPVARIANT *, LONG **, ULONG *));
F(HRESULT, PropVariantToInt32Vector, (const PROPVARIANT *, LONG *, ULONG, ULONG *));
F(LONG, PropVariantToInt32WithDefault, (const PROPVARIANT *, LONG));
F(BOOL, PropVariantToBooleanWithDefault, (const PROPVARIANT *, BOOL));
F(HRESULT, InitPropVariantFromInt32Vector, (const LONG *, ULONG, PROPVARIANT *));
F(int, PropVariantCompareEx, (const PROPVARIANT *, const PROPVARIANT *, int, int));
F(HRESULT, InitVariantFromInt32Array, (const LONG *, ULONG, VARIANT *));
F(HRESULT, VariantToInt32Array, (const VARIANT *, LONG *, ULONG, ULONG *));
F(ULONG, VariantGetElementCount, (const VARIANT *));

static void load(void)
{
	HMODULE mod = LoadLibraryW(L"propsys.dll");

#define G(name) do { p##name = (void *)GetProcAddress(mod, #name); \
		CHECK(p##name != NULL, "propsys.dll has no " #name); if (!p##name) exit(1); } while (0)
	G(PSCreateSimplePropertyChange);
	G(PSCreatePropertyChangeArray);
	G(PSCreateMultiplexPropertyStore);
	G(PSGetPropertyFromPropertyStorage);
	G(PSGetNamedPropertyFromPropertyStorage);
	G(PSGetPropertyDescriptionByName);
	G(PSFormatForDisplay);
	G(PSEnumeratePropertyDescriptions);
	G(PSGetPropertyDescriptionListFromString);
	G(StgSerializePropVariant);
	G(StgDeserializePropVariant);
	G(InitPropVariantFromStringAsVector);
	G(InitPropVariantFromStringVector);
	G(PropVariantToStringAlloc);
	G(PropVariantToStringVectorAlloc);
	G(PropVariantToInt32VectorAlloc);
	G(PropVariantToInt32Vector);
	G(PropVariantToInt32WithDefault);
	G(PropVariantToBooleanWithDefault);
	G(InitPropVariantFromInt32Vector);
	G(PropVariantCompareEx);
	G(InitVariantFromInt32Array);
	G(VariantToInt32Array);
	G(VariantGetElementCount);
}

static PROPVARIANT string(const WCHAR *str)
{
	PROPVARIANT value;

	PropVariantInit(&value);
	value.vt = VT_LPWSTR;
	value.pwszVal = CoTaskMemAlloc((wcslen(str) + 1) * sizeof(WCHAR));
	wcscpy(value.pwszVal, str);
	return value;
}

static PROPVARIANT number(VARTYPE vt, ULONGLONG num)
{
	PROPVARIANT value;

	PropVariantInit(&value);
	value.vt = vt;
	value.uhVal.QuadPart = num;
	return value;
}

static void test_descriptions(void)
{
	static const struct {
		const WCHAR *name;
		const PROPERTYKEY *key;
		VARTYPE type;
		PROPDESC_DISPLAYTYPE display;
	} tests[] = {
		{ L"System.Title", &PKEY_Title, VT_LPWSTR, PDDT_STRING },
		{ L"System.Author", &PKEY_Author, VT_VECTOR | VT_LPWSTR, PDDT_STRING },
		{ L"System.DateModified", &PKEY_DateModified, VT_FILETIME, PDDT_DATETIME },
		{ L"System.ItemNameDisplay", &MY_ItemNameDisplay, VT_LPWSTR, PDDT_STRING },
		{ L"System.Image.HorizontalSize", &MY_Image_HorizontalSize, VT_UI4, PDDT_NUMBER },
		{ L"System.Photo.Orientation", &MY_Photo_Orientation, VT_UI2, PDDT_ENUMERATED },
	};
	IPropertyDescriptionSearchInfo *info;
	PROPDESC_SEARCHINFO_FLAGS flags;
	IPropertyDescription *desc, *desc2;
	PROPDESC_DISPLAYTYPE display;
	PROPERTYKEY key;
	WCHAR *str;
	VARTYPE vt;
	HRESULT hr;
	int i;

	for (i = 0; i < ARRAYSIZE(tests); i++) {
		hr = PSGetPropertyKeyFromName(tests[i].name, &key);
		CHECK(hr == S_OK, "%ls: PSGetPropertyKeyFromName %lx", tests[i].name, hr);
		CHECK(!memcmp(&key, tests[i].key, sizeof(key)), "%ls: wrong key", tests[i].name);
		hr = PSGetNameFromPropertyKey(tests[i].key, &str);
		CHECK(hr == S_OK && !wcscmp(str, tests[i].name), "%ls: PSGetNameFromPropertyKey %lx %ls", tests[i].name, hr,
		      hr ? L"" : str);
		if (!hr) CoTaskMemFree(str);
		hr = PSGetPropertyDescription(tests[i].key, &IID_IPropertyDescription, (void **)&desc);
		CHECK(hr == S_OK, "%ls: PSGetPropertyDescription %lx", tests[i].name, hr);
		if (hr) continue;
		hr = IPropertyDescription_GetPropertyType(desc, &vt);
		CHECK(!hr && vt == tests[i].type, "%ls: type %x", tests[i].name, vt);
		hr = IPropertyDescription_GetDisplayType(desc, &display);
		CHECK(!hr && display == tests[i].display, "%ls: display type %d", tests[i].name, display);
		hr = IPropertyDescription_QueryInterface(desc, &IID_IPropertyDescriptionSearchInfo, (void **)&info);
		CHECK(!hr, "%ls: no IPropertyDescriptionSearchInfo %lx", tests[i].name, hr);
		if (!hr) {
			hr = IPropertyDescriptionSearchInfo_GetSearchInfoFlags(info, &flags);
			CHECK(!hr, "GetSearchInfoFlags %lx", hr);
			hr = IPropertyDescriptionSearchInfo_QueryInterface(info, &IID_IPropertyDescription, (void **)&desc2);
			CHECK(!hr && desc2 == desc, "other object %lx", hr);
			if (!hr) IPropertyDescription_Release(desc2);
			IPropertyDescriptionSearchInfo_Release(info);
		}
		CHECK(!IPropertyDescription_Release(desc), "reference left");
	}

	hr = PSGetPropertyKeyFromName(L"System.NoSuchProperty", &key);
	CHECK(hr == TYPE_E_ELEMENTNOTFOUND, "unknown name %lx", hr);
	/* names are case sensitive */
	hr = pPSGetPropertyDescriptionByName(L"system.title", &IID_IPropertyDescription, (void **)&desc);
	CHECK(hr == TYPE_E_ELEMENTNOTFOUND && !desc, "wrong case %lx", hr);
	hr = pPSGetPropertyDescriptionByName(L"System.DateModified", &IID_IPropertyDescription, (void **)&desc);
	CHECK(hr == S_OK, "PSGetPropertyDescriptionByName %lx", hr);
	if (!hr) {
		hr = IPropertyDescription_GetDisplayName(desc, &str);
		CHECK(!hr && !wcscmp(str, L"Date modified"), "display name %lx %ls", hr, hr ? L"" : str);
		if (!hr) CoTaskMemFree(str);
		IPropertyDescription_Release(desc);
	}
}

static void test_lists(void)
{
	IPropertyDescriptionList *list;
	IPropertyEnumTypeList *enums;
	IPropertyDescription *desc;
	IPropertyEnumType *type;
	PROPENUMTYPE kind;
	PROPVARIANT value;
	UINT count, idx;
	WCHAR *name;
	HRESULT hr;

	hr = pPSGetPropertyDescriptionListFromString(L"prop:*System.Title;~System.Author;System.Size", &IID_IPropertyDescriptionList,
						     (void **)&list);
	CHECK(hr == S_OK, "PSGetPropertyDescriptionListFromString %lx", hr);
	if (!hr) {
		hr = IPropertyDescriptionList_GetCount(list, &count);
		CHECK(!hr && count == 3, "%u descriptions", count);
		hr = IPropertyDescriptionList_GetAt(list, 1, &IID_IPropertyDescription, (void **)&desc);
		CHECK(!hr, "GetAt %lx", hr);
		if (!hr) {
			IPropertyDescription_GetCanonicalName(desc, &name);
			CHECK(!wcscmp(name, L"System.Author"), "got %ls", name);
			CoTaskMemFree(name);
			IPropertyDescription_Release(desc);
		}
		hr = IPropertyDescriptionList_GetAt(list, 3, &IID_IPropertyDescription, (void **)&desc);
		CHECK(FAILED(hr), "GetAt after the end %lx", hr);
		IPropertyDescriptionList_Release(list);
	}

	hr = pPSEnumeratePropertyDescriptions(PDEF_SYSTEM, &IID_IPropertyDescriptionList, (void **)&list);
	CHECK(hr == S_OK, "PSEnumeratePropertyDescriptions %lx", hr);
	if (!hr) {
		hr = IPropertyDescriptionList_GetCount(list, &count);
		CHECK(!hr && count > 300, "%u descriptions", count);
		IPropertyDescriptionList_Release(list);
	}

	hr = PSGetPropertyDescription(&MY_Photo_Orientation, &IID_IPropertyDescription, (void **)&desc);
	if (hr) return;
	hr = IPropertyDescription_GetEnumTypeList(desc, &IID_IPropertyEnumTypeList, (void **)&enums);
	CHECK(!hr, "GetEnumTypeList %lx", hr);
	if (!hr) {
		hr = IPropertyEnumTypeList_GetCount(enums, &count);
		CHECK(!hr && count == 8, "%u values", count);
		value = number(VT_UI2, 3);
		hr = IPropertyEnumTypeList_FindMatchingIndex(enums, &value, &idx);
		CHECK(!hr && idx == 2, "FindMatchingIndex %lx %u", hr, idx);
		hr = IPropertyEnumTypeList_GetAt(enums, 2, &IID_IPropertyEnumType, (void **)&type);
		CHECK(!hr, "GetAt %lx", hr);
		if (!hr) {
			hr = IPropertyEnumType_GetEnumType(type, &kind);
			CHECK(!hr && kind == PET_DISCRETEVALUE, "enum type %d", kind);
			hr = IPropertyEnumType_GetValue(type, &value);
			CHECK(!hr && value.vt == VT_UI2 && value.uiVal == 3, "value %x %u", value.vt, value.uiVal);
			hr = IPropertyEnumType_GetDisplayText(type, &name);
			CHECK(!hr && *name, "no text %lx", hr);
			if (!hr) CoTaskMemFree(name);
			IPropertyEnumType_Release(type);
		}
		IPropertyEnumTypeList_Release(enums);
	}
	IPropertyDescription_Release(desc);
}

static void check_display(int line, const PROPERTYKEY *key, PROPVARIANT value, PROPDESC_FORMAT_FLAGS flags, const WCHAR *expect)
{
	WCHAR buf[100] = L"x", *str;
	HRESULT hr;

	hr = pPSFormatForDisplay(key, &value, flags, buf, ARRAYSIZE(buf));
	CHECK(hr == S_OK && !wcscmp(buf, expect), "line %d: %lx \"%ls\" instead of \"%ls\"", line, hr, buf, expect);
	hr = PSFormatForDisplayAlloc(key, &value, flags, &str);
	CHECK(hr == S_OK && !wcscmp(str, expect), "line %d: %lx \"%ls\" instead of \"%ls\"", line, hr, hr ? L"" : str, expect);
	if (!hr) CoTaskMemFree(str);
	PropVariantClear(&value);
}
#define DISPLAY(...) check_display(__LINE__, __VA_ARGS__)

static void test_display(void)
{
	const WCHAR *authors[] = { L"First Author", L"Second Author" };
	PROPVARIANT value;
	WCHAR buf[5];
	HRESULT hr;

	DISPLAY(&PKEY_Title, string(L"A title"), PDFF_DEFAULT, L"A title");
	DISPLAY(&MY_Size, number(VT_UI8, 1536), PDFF_DEFAULT, L"1.50 KB");
	DISPLAY(&MY_Size, number(VT_UI8, 5 * 1024 * 1024), PDFF_ALWAYSKB, L"5,120 KB");
	DISPLAY(&PKEY_Media_Duration, number(VT_UI8, (ULONGLONG)3723 * 10000000), PDFF_DEFAULT, L"01:02:03");
	DISPLAY(&MY_Photo_Orientation, number(VT_UI2, 1), PDFF_DEFAULT, L"Normal");
	DISPLAY(&PKEY_Title, string(L"A title"), PDFF_PREFIXNAME, L"Title: A title");
	pInitPropVariantFromStringVector(authors, 2, &value);
	DISPLAY(&PKEY_Author, value, PDFF_DEFAULT, L"First Author; Second Author");

	PropVariantInit(&value);
	wcscpy(buf, L"x");
	hr = pPSFormatForDisplay(&PKEY_Title, &value, PDFF_DEFAULT, buf, ARRAYSIZE(buf));
	CHECK(hr == S_FALSE && !*buf, "empty value: %lx %ls", hr, buf);
}

static const PROPERTYKEY key1 = { { 0x11111111, 0x2222, 0x3333, { 1, 2, 3, 4, 5, 6, 7, 8 } }, 10 };
static const PROPERTYKEY key2 = { { 0x11111111, 0x2222, 0x3333, { 1, 2, 3, 4, 5, 6, 7, 8 } }, 11 };
static const PROPERTYKEY key3 = { { 0x11111111, 0x2222, 0x3333, { 9, 2, 3, 4, 5, 6, 7, 8 } }, 10 };

static IPropertyStore *make_store(void)
{
	const WCHAR *strings[] = { L"one", L"two", L"three" };
	INamedPropertyStore *named;
	IPropertyStore *store;
	PROPVARIANT value;
	HRESULT hr;

	hr = PSCreateMemoryPropertyStore(&IID_IPropertyStore, (void **)&store);
	CHECK(!hr, "PSCreateMemoryPropertyStore %lx", hr);
	value = string(L"text");
	hr = IPropertyStore_SetValue(store, &key1, &value);
	CHECK(!hr, "SetValue %lx", hr);
	PropVariantClear(&value);
	value = number(VT_UI4, 12345);
	hr = IPropertyStore_SetValue(store, &key2, &value);
	CHECK(!hr, "SetValue %lx", hr);
	pInitPropVariantFromStringVector(strings, 3, &value);
	hr = IPropertyStore_SetValue(store, &key3, &value);
	CHECK(!hr, "SetValue %lx", hr);
	PropVariantClear(&value);

	hr = IPropertyStore_QueryInterface(store, &IID_INamedPropertyStore, (void **)&named);
	CHECK(!hr, "no INamedPropertyStore %lx", hr);
	if (!hr) {
		value = number(VT_BOOL, 0xffff);
		hr = INamedPropertyStore_SetNamedValue(named, L"a name", &value);
		CHECK(!hr, "SetNamedValue %lx", hr);
		INamedPropertyStore_Release(named);
	}
	return store;
}

static void check_store(IPropertyStore *store)
{
	INamedPropertyStore *named;
	PROPVARIANT value;
	PROPERTYKEY key;
	WCHAR *str;
	DWORD count;
	BSTR name;
	HRESULT hr;

	hr = IPropertyStore_GetCount(store, &count);
	CHECK(!hr && count == 3, "%lu values", count);
	hr = IPropertyStore_GetAt(store, 2, &key);
	CHECK(!hr, "GetAt %lx", hr);
	hr = IPropertyStore_GetAt(store, 3, &key);
	CHECK(FAILED(hr), "GetAt after the end %lx", hr);
	hr = IPropertyStore_GetValue(store, &key1, &value);
	CHECK(!hr && value.vt == VT_LPWSTR && !wcscmp(value.pwszVal, L"text"), "GetValue %lx type %x", hr, value.vt);
	PropVariantClear(&value);
	hr = IPropertyStore_GetValue(store, &key2, &value);
	CHECK(!hr && value.vt == VT_UI4 && value.ulVal == 12345, "GetValue %lx type %x", hr, value.vt);
	hr = IPropertyStore_GetValue(store, &key3, &value);
	CHECK(!hr && value.vt == (VT_VECTOR | VT_LPWSTR) && value.calpwstr.cElems == 3, "GetValue %lx type %x", hr, value.vt);
	hr = pPropVariantToStringAlloc(&value, &str);
	CHECK(!hr && !wcscmp(str, L"one; two; three"), "as a string %lx %ls", hr, hr ? L"" : str);
	if (!hr) CoTaskMemFree(str);
	PropVariantClear(&value);

	hr = IPropertyStore_QueryInterface(store, &IID_INamedPropertyStore, (void **)&named);
	CHECK(!hr, "no INamedPropertyStore %lx", hr);
	if (hr) return;
	hr = INamedPropertyStore_GetNameCount(named, &count);
	CHECK(!hr && count == 1, "%lu names", count);
	hr = INamedPropertyStore_GetNameAt(named, 0, &name);
	CHECK(!hr && !wcscmp(name, L"a name"), "GetNameAt %lx", hr);
	SysFreeString(name);
	hr = INamedPropertyStore_GetNamedValue(named, L"a name", &value);
	CHECK(!hr && value.vt == VT_BOOL && value.boolVal, "GetNamedValue %lx type %x", hr, value.vt);
	hr = INamedPropertyStore_GetNamedValue(named, L"other name", &value);
	CHECK(!hr && value.vt == VT_EMPTY, "GetNamedValue %lx type %x", hr, value.vt);
	INamedPropertyStore_Release(named);
}

static void test_storage(void)
{
	IPersistSerializedPropStorage *persist;
	IPropertyStore *store = make_store(), *copy;
	SERIALIZEDPROPSTORAGE *data;
	PROPVARIANT value;
	DWORD size, i;
	HRESULT hr;

	check_store(store);
	hr = IPropertyStore_QueryInterface(store, &IID_IPersistSerializedPropStorage, (void **)&persist);
	CHECK(!hr, "no IPersistSerializedPropStorage %lx", hr);
	if (hr) return;
	hr = IPersistSerializedPropStorage_GetPropertyStorage(persist, &data, &size);
	CHECK(!hr && size > 100, "GetPropertyStorage %lx %lu", hr, size);
	IPersistSerializedPropStorage_Release(persist);
	IPropertyStore_Release(store);

	/* the format is documented in [MS-PROPSTORE] */
	CHECK(((DWORD *)data)[1] == 0x53505331, "version %lx", ((DWORD *)data)[1]);
	CHECK(!memcmp((DWORD *)data + 2, &key1.fmtid, sizeof(GUID)), "wrong format");

	hr = pPSGetPropertyFromPropertyStorage(data, size, &key2, &value);
	CHECK(!hr && value.vt == VT_UI4 && value.ulVal == 12345, "PSGetPropertyFromPropertyStorage %lx %x", hr, value.vt);
	hr = pPSGetNamedPropertyFromPropertyStorage(data, size, L"a name", &value);
	CHECK(!hr && value.vt == VT_BOOL && value.boolVal, "PSGetNamedPropertyFromPropertyStorage %lx %x", hr, value.vt);

	PSCreateMemoryPropertyStore(&IID_IPropertyStore, (void **)&copy);
	IPropertyStore_QueryInterface(copy, &IID_IPersistSerializedPropStorage, (void **)&persist);
	hr = IPersistSerializedPropStorage_SetPropertyStorage(persist, data, size);
	CHECK(!hr, "SetPropertyStorage %lx", hr);
	check_store(copy);
	/* data that is cut off is refused, without a crash */
	for (i = 0; i < size; i++) {
		BYTE *part = malloc(i ? i : 1);

		memcpy(part, data, i);
		IPersistSerializedPropStorage_SetPropertyStorage(persist, (SERIALIZEDPROPSTORAGE *)part, i);
		free(part);
	}
	IPersistSerializedPropStorage_Release(persist);
	IPropertyStore_Release(copy);
	CoTaskMemFree(data);
}

static void check_serialized(int line, PROPVARIANT value)
{
	PROPVARIANT copy;
	ULONG size;
	void *data;
	HRESULT hr;

	hr = pStgSerializePropVariant(&value, &data, &size);
	CHECK(!hr && size >= 4 && !(size & 3), "line %d: StgSerializePropVariant %lx %lu", line, hr, size);
	if (hr) return;
	CHECK(*(DWORD *)data == value.vt, "line %d: type %lx", line, *(DWORD *)data);
	hr = pStgDeserializePropVariant(data, size, &copy);
	CHECK(!hr && copy.vt == value.vt, "line %d: StgDeserializePropVariant %lx %x", line, hr, copy.vt);
	CHECK(!pPropVariantCompareEx(&value, &copy, 0, 0), "line %d: different values", line);
	PropVariantClear(&copy);
	hr = pStgDeserializePropVariant(data, size - 4, &copy);
	CHECK(FAILED(hr) || size == 4, "line %d: too short %lx", line, hr);
	CoTaskMemFree(data);
	PropVariantClear(&value);
}
#define SERIALIZE(...) check_serialized(__LINE__, __VA_ARGS__)

static void test_serialize(void)
{
	const WCHAR *strings[] = { L"a", L"", L"longer string" };
	const LONG numbers[] = { 1, -2, 300000 };
	PROPVARIANT value;

	SERIALIZE(string(L"text"));
	SERIALIZE(string(L""));
	SERIALIZE(number(VT_UI1, 200));
	SERIALIZE(number(VT_I2, 0x8000));
	SERIALIZE(number(VT_UI8, 0x123456789abcdefull));
	SERIALIZE(number(VT_BOOL, 0xffff));
	SERIALIZE(number(VT_FILETIME, 0x1d9123456789abcull));
	pInitPropVariantFromStringVector(strings, 3, &value);
	SERIALIZE(value);
	pInitPropVariantFromInt32Vector(numbers, 3, &value);
	SERIALIZE(value);
	PropVariantInit(&value);
	value.vt = VT_BSTR;
	value.bstrVal = SysAllocString(L"a BSTR");
	SERIALIZE(value);
	PropVariantInit(&value);
	value.vt = VT_CLSID;
	value.puuid = CoTaskMemAlloc(sizeof(GUID));
	*value.puuid = key1.fmtid;
	SERIALIZE(value);
}

static void test_multiplex(void)
{
	IPropertyStore *stores[2], *store;
	PROPVARIANT value;
	DWORD count;
	HRESULT hr;

	PSCreateMemoryPropertyStore(&IID_IPropertyStore, (void **)&stores[0]);
	value = number(VT_UI4, 1);
	IPropertyStore_SetValue(stores[0], &key2, &value);
	stores[1] = make_store();

	hr = pPSCreateMultiplexPropertyStore((IUnknown **)stores, 2, &IID_IPropertyStore, (void **)&store);
	CHECK(!hr, "PSCreateMultiplexPropertyStore %lx", hr);
	if (!hr) {
		hr = IPropertyStore_GetCount(store, &count);
		CHECK(!hr && count == 3, "%lu values", count);
		hr = IPropertyStore_GetValue(store, &key2, &value);
		CHECK(!hr && value.vt == VT_UI4 && value.ulVal == 1, "the first store isn't preferred");
		hr = IPropertyStore_GetValue(store, &key1, &value);
		CHECK(!hr && value.vt == VT_LPWSTR, "value of the second store %lx %x", hr, value.vt);
		PropVariantClear(&value);
		value = number(VT_UI4, 2);
		hr = IPropertyStore_SetValue(store, &key2, &value);
		CHECK(hr == STG_E_ACCESSDENIED, "SetValue %lx", hr);
		IPropertyStore_Release(store);
	}
	IPropertyStore_Release(stores[0]);
	IPropertyStore_Release(stores[1]);
}

static void test_changes(void)
{
	const PROPERTYKEY keys[] = { key1, key2 };
	const PKA_FLAGS flags[] = { PKA_SET, PKA_APPEND };
	const WCHAR *strings[] = { L"one", L"two" };
	IPropertyChangeArray *array;
	PROPVARIANT values[2], src, dst;
	IPropertyChange *change;
	PROPERTYKEY key;
	WCHAR *str;
	UINT count;
	HRESULT hr;

	values[0] = string(L"new");
	values[1] = string(L"three");
	hr = pPSCreatePropertyChangeArray(keys, flags, values, 2, &IID_IPropertyChangeArray, (void **)&array);
	CHECK(!hr, "PSCreatePropertyChangeArray %lx", hr);
	if (hr) return;
	hr = IPropertyChangeArray_GetCount(array, &count);
	CHECK(!hr && count == 2, "%u changes", count);
	CHECK(IPropertyChangeArray_IsKeyInArray(array, &key2) == S_OK, "key not found");
	CHECK(IPropertyChangeArray_IsKeyInArray(array, &key3) == S_FALSE, "key found");

	hr = IPropertyChangeArray_GetAt(array, 1, &IID_IPropertyChange, (void **)&change);
	CHECK(!hr, "GetAt %lx", hr);
	hr = IPropertyChange_GetPropertyKey(change, &key);
	CHECK(!hr && !memcmp(&key, &key2, sizeof(key)), "wrong key");
	pInitPropVariantFromStringVector(strings, 2, &src);
	hr = IPropertyChange_ApplyToPropVariant(change, &src, &dst);
	CHECK(!hr, "ApplyToPropVariant %lx", hr);
	hr = pPropVariantToStringAlloc(&dst, &str);
	CHECK(!hr && !wcscmp(str, L"one; two; three"), "appended %lx %ls", hr, hr ? L"" : str);
	if (!hr) CoTaskMemFree(str);
	PropVariantClear(&dst);
	IPropertyChange_Release(change);
	IPropertyChangeArray_Release(array);
	PropVariantClear(&values[0]);
	PropVariantClear(&values[1]);

	values[0] = string(L"one");
	hr = pPSCreateSimplePropertyChange(PKA_DELETE, &key1, &values[0], &IID_IPropertyChange, (void **)&change);
	CHECK(!hr, "PSCreateSimplePropertyChange %lx", hr);
	hr = IPropertyChange_ApplyToPropVariant(change, &src, &dst);
	CHECK(!hr, "ApplyToPropVariant %lx", hr);
	hr = pPropVariantToStringAlloc(&dst, &str);
	CHECK(!hr && !wcscmp(str, L"two"), "deleted %lx %ls", hr, hr ? L"" : str);
	if (!hr) CoTaskMemFree(str);
	PropVariantClear(&dst);
	PropVariantClear(&src);
	PropVariantClear(&values[0]);
	IPropertyChange_Release(change);
}

static void test_values(void)
{
	const LONG numbers[] = { 5, -6, 7 };
	LONG buf[3], *data;
	PROPVARIANT value;
	WCHAR **strings;
	VARIANT var;
	ULONG count;
	HRESULT hr;

	hr = pInitPropVariantFromStringAsVector(L"one;two; three", &value);
	CHECK(!hr && value.vt == (VT_VECTOR | VT_LPWSTR) && value.calpwstr.cElems == 3, "InitPropVariantFromStringAsVector %lx %x",
	      hr, value.vt);
	hr = pPropVariantToStringVectorAlloc(&value, &strings, &count);
	CHECK(!hr && count == 3 && !wcscmp(strings[2], L"three"), "PropVariantToStringVectorAlloc %lx %lu", hr, count);
	if (!hr) {
		while (count--) CoTaskMemFree(strings[count]);
		CoTaskMemFree(strings);
	}
	PropVariantClear(&value);

	hr = pInitPropVariantFromInt32Vector(numbers, 3, &value);
	CHECK(!hr && value.vt == (VT_VECTOR | VT_I4), "InitPropVariantFromInt32Vector %lx %x", hr, value.vt);
	hr = pPropVariantToInt32VectorAlloc(&value, &data, &count);
	CHECK(!hr && count == 3 && !memcmp(data, numbers, sizeof(numbers)), "PropVariantToInt32VectorAlloc %lx %lu", hr, count);
	if (!hr) CoTaskMemFree(data);
	hr = pPropVariantToInt32Vector(&value, buf, 2, &count);
	CHECK(hr == TYPE_E_BUFFERTOOSMALL, "buffer too small: %lx", hr);
	PropVariantClear(&value);

	value = string(L"not a number");
	CHECK(pPropVariantToInt32WithDefault(&value, 42) == 42, "default not used");
	PropVariantClear(&value);
	value = string(L"17");
	CHECK(pPropVariantToInt32WithDefault(&value, 42) == 17, "default used");
	PropVariantClear(&value);
	value = number(VT_BOOL, 0xffff);
	CHECK(pPropVariantToBooleanWithDefault(&value, FALSE) == TRUE, "not true");
	PropVariantInit(&value);
	CHECK(pPropVariantToBooleanWithDefault(&value, TRUE) == TRUE, "default not used");

	hr = pInitVariantFromInt32Array(numbers, 3, &var);
	CHECK(!hr && V_VT(&var) == (VT_ARRAY | VT_I4), "InitVariantFromInt32Array %lx %x", hr, V_VT(&var));
	CHECK(pVariantGetElementCount(&var) == 3, "%lu elements", pVariantGetElementCount(&var));
	hr = pVariantToInt32Array(&var, buf, 3, &count);
	CHECK(!hr && count == 3 && !memcmp(buf, numbers, sizeof(numbers)), "VariantToInt32Array %lx %lu", hr, count);
	VariantClear(&var);
}

int main(void)
{
	CoInitialize(NULL);
	load();
	RUN(test_descriptions);
	RUN(test_lists);
	RUN(test_display);
	RUN(test_storage);
	RUN(test_serialize);
	RUN(test_multiplex);
	RUN(test_changes);
	RUN(test_values);
	CoUninitialize();
	return finish("propsys");
}
