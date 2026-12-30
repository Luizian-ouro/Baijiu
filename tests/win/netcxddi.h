/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * What is in Microsoft's headers for NetAdapterCx, from the documentation of version 2.1.  The places of the functions
 * aren't documented: those without a mark are where the driver ovpn-dco.sys has them, the others where LSW has them.
 */
#include <ntifs.h>
#include <ifdef.h>

#define NETCX_FUNCTIONS 122

typedef struct {
	ULONG size;
	const WCHAR *name;
	ULONG major, minor, build;
	void **functions;
	ULONG count;
	void **globals;
	void *bind, *unbind, *module;
} CLASS_INFO;

static void *netcx[NETCX_FUNCTIONS];
static void *netcx_globals;
static CLASS_INFO class_info = {
	sizeof(class_info), L"NetAdapterCx", 2, 1, 0, netcx, NETCX_FUNCTIONS, &netcx_globals
};
#define CLASS_BIND_INFO &class_info
#include "wdfentry.h"

typedef WDFOBJECT NETADAPTER, NETPACKETQUEUE, NETCONFIGURATION;
typedef struct NETADAPTER_INIT NETADAPTER_INIT;
typedef struct NETQUEUE_INIT NETQUEUE_INIT;
typedef const struct offload *NETOFFLOAD;
typedef const struct filter *NETRECEIVEFILTER;

typedef struct {
	USHORT OSReserved1, ElementStride;
	ULONG NumberOfElements, ElementIndexMask, EndIndex;
	union {
		ULONG OSReserved0;
		void *OSReserved2[4];
	};
	ULONG BeginIndex, NextIndex;
	void *Scratch;
	UCHAR DECLSPEC_ALIGN(64) Buffer[1];
} NET_RING;

typedef struct {
	NET_RING *Rings[3];	/* packets, fragments, buffers */
} NET_RING_COLLECTION;

#pragma pack(push, 1)
typedef struct {
	USHORT Layer2HeaderLength : 7, Layer3HeaderLength : 9;
	UCHAR Layer4HeaderLength;
	UCHAR Layer2Type : 4, Layer3Type : 4;
	UCHAR Layer4Type : 4, Reserved0 : 4;
} NET_PACKET_LAYOUT;
#pragma pack(pop)

typedef struct {
	ULONG FragmentIndex;
	USHORT FragmentCount;
	NET_PACKET_LAYOUT Layout;
	UCHAR Ignore : 1, Scratch : 1, Reserved1 : 6;
} NET_PACKET;

typedef struct {
	UINT64 ValidLength : 26, Capacity : 26, Offset : 10, Scratch : 1, OsReserved_Bounced : 1;
} NET_FRAGMENT;

typedef struct {
	ULONG Size;
	const WCHAR *Name;
	ULONG Version;
	ULONG Type;	/* 1: of packets, 2: of fragments */
} NET_EXTENSION_QUERY;

typedef struct {
	void *Reserved[4];
	union {
		BOOLEAN Enabled;
		void *Reserved1;
	};
} NET_EXTENSION;

typedef struct {
	ULONG Size;
	void (NTAPI *EvtStart)(NETPACKETQUEUE);
	void (NTAPI *EvtStop)(NETPACKETQUEUE);
	void (NTAPI *EvtAdvance)(NETPACKETQUEUE);
	void (NTAPI *EvtSetNotificationEnabled)(NETPACKETQUEUE, BOOLEAN);
	void (NTAPI *EvtCancel)(NETPACKETQUEUE);
	void *ExecutionContext;
} NET_PACKET_QUEUE_CONFIG;

typedef struct {
	ULONG Size;
	NTSTATUS (NTAPI *EvtAdapterCreateTxQueue)(NETADAPTER, NETQUEUE_INIT *);
	NTSTATUS (NTAPI *EvtAdapterCreateRxQueue)(NETADAPTER, NETQUEUE_INIT *);
} NET_ADAPTER_DATAPATH_CALLBACKS;

typedef struct {
	ULONG Size;
	ULONG MappingRequirement;
	SIZE_T PayloadBackfill, MaximumNumberOfFragments, FragmentBufferAlignment;
	ULONG FragmentRingNumberOfElementsHint;
	SIZE_T MaximumNumberOfQueues;
	void *DmaCapabilities;
} NET_ADAPTER_TX_CAPABILITIES;

typedef struct {
	ULONG Size;
	ULONG AllocationMode, AttachmentMode;	/* 1: the driver's */
	ULONG FragmentRingNumberOfElementsHint;
	SIZE_T MaximumFrameSize, MaximumNumberOfQueues;
	union {
		void (NTAPI *EvtAdapterReturnRxBuffer)(NETADAPTER, void *);
		struct {
			ULONG MappingRequirement;
			SIZE_T FragmentBufferAlignment;
			void *DmaCapabilities;
		};
	};
} NET_ADAPTER_RX_CAPABILITIES;

typedef struct {
	ULONG Size;
	ULONG64 MaxTxLinkSpeed, MaxRxLinkSpeed;
} NET_ADAPTER_LINK_LAYER_CAPABILITIES;

typedef struct {
	ULONG Size;
	ULONG64 TxLinkSpeed, RxLinkSpeed;
	ULONG MediaConnectState, MediaDuplexState, SupportedPauseFunctions, AutoNegotiationFlags;
} NET_ADAPTER_LINK_STATE;

typedef struct {
	USHORT Length;
	UCHAR Address[32];
} NET_ADAPTER_LINK_LAYER_ADDRESS;

typedef struct {
	ULONG Size;
	ULONG SupportedPacketFilters;
	SIZE_T MaximumMulticastAddresses;
	void (NTAPI *EvtSetReceiveFilter)(NETADAPTER, NETRECEIVEFILTER);
} NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES;

typedef struct {
	ULONG Size;
	void (NTAPI *EvtAdapterOffloadSetRxChecksum)(NETADAPTER, NETOFFLOAD);
} NET_ADAPTER_OFFLOAD_RX_CHECKSUM_CAPABILITIES;

#define NETCX(place, ret, args, ...) ((ret (NTAPI *) args)netcx[place])(netcx_globals, __VA_ARGS__)

#define NetAdapterInitAllocate(device) \
	NETCX(0, NETADAPTER_INIT *, (void *, WDFDEVICE), device)
#define NetAdapterInitFree(init) \
	NETCX(1, void, (void *, NETADAPTER_INIT *), init)
#define NetAdapterInitSetDatapathCallbacks(init, callbacks) \
	NETCX(2, void, (void *, NETADAPTER_INIT *, NET_ADAPTER_DATAPATH_CALLBACKS *), init, callbacks)
#define NetAdapterCreate(init, attributes, adapter) \
	NETCX(3, NTSTATUS, (void *, NETADAPTER_INIT *, WDF_OBJECT_ATTRIBUTES *, NETADAPTER *), init, attributes, adapter)
#define NetAdapterStart(adapter) \
	NETCX(4, NTSTATUS, (void *, NETADAPTER), adapter)
#define NetAdapterStop(adapter) /* unconfirmed */ \
	NETCX(5, void, (void *, NETADAPTER), adapter)
#define NetAdapterSetLinkLayerCapabilities(adapter, capabilities) \
	NETCX(6, void, (void *, NETADAPTER, NET_ADAPTER_LINK_LAYER_CAPABILITIES *), adapter, capabilities)
#define NetAdapterSetLinkLayerMtuSize(adapter, size) \
	NETCX(7, void, (void *, NETADAPTER, ULONG), adapter, size)
#define NetAdapterSetDataPathCapabilities(adapter, tx, rx) \
	NETCX(14, void, (void *, NETADAPTER, NET_ADAPTER_TX_CAPABILITIES *, NET_ADAPTER_RX_CAPABILITIES *), adapter, tx, rx)
#define NetAdapterSetLinkState(adapter, state) \
	NETCX(15, void, (void *, NETADAPTER, NET_ADAPTER_LINK_STATE *), adapter, state)
#define NetAdapterGetNetLuid(adapter) /* unconfirmed */ \
	NETCX(16, NET_LUID, (void *, NETADAPTER), adapter)
#define NetAdapterOpenConfiguration(adapter, attributes, configuration) /* unconfirmed */ \
	NETCX(17, NTSTATUS, (void *, NETADAPTER, WDF_OBJECT_ATTRIBUTES *, NETCONFIGURATION *), adapter, attributes, configuration)
#define NetAdapterSetPermanentLinkLayerAddress(adapter, address) /* unconfirmed */ \
	NETCX(18, void, (void *, NETADAPTER, NET_ADAPTER_LINK_LAYER_ADDRESS *), adapter, address)
#define NetAdapterSetCurrentLinkLayerAddress(adapter, address) /* unconfirmed */ \
	NETCX(19, void, (void *, NETADAPTER, NET_ADAPTER_LINK_LAYER_ADDRESS *), adapter, address)
#define NetConfigurationClose(configuration) /* unconfirmed */ \
	NETCX(35, void, (void *, NETCONFIGURATION), configuration)
#define NetConfigurationOpenSubConfiguration(configuration, name, attributes, sub) /* unconfirmed */ \
	NETCX(36, NTSTATUS, (void *, NETCONFIGURATION, const UNICODE_STRING *, WDF_OBJECT_ATTRIBUTES *, NETCONFIGURATION *), \
	      configuration, name, attributes, sub)
#define NetConfigurationQueryUlong(configuration, flags, name, value) /* unconfirmed */ \
	NETCX(37, NTSTATUS, (void *, NETCONFIGURATION, ULONG, const UNICODE_STRING *, ULONG *), configuration, flags, name, value)
#define NetConfigurationQueryString(configuration, name, attributes, string) /* unconfirmed */ \
	NETCX(38, NTSTATUS, (void *, NETCONFIGURATION, const UNICODE_STRING *, WDF_OBJECT_ATTRIBUTES *, WDFSTRING *), \
	      configuration, name, attributes, string)
#define NetConfigurationQueryMultiString(configuration, name, attributes, collection) /* unconfirmed */ \
	NETCX(39, NTSTATUS, (void *, NETCONFIGURATION, const UNICODE_STRING *, WDF_OBJECT_ATTRIBUTES *, WDFCOLLECTION), \
	      configuration, name, attributes, collection)
#define NetConfigurationQueryBinary(configuration, name, type, attributes, memory) /* unconfirmed */ \
	NETCX(40, NTSTATUS, (void *, NETCONFIGURATION, const UNICODE_STRING *, POOL_TYPE, WDF_OBJECT_ATTRIBUTES *, WDFMEMORY *), \
	      configuration, name, type, attributes, memory)
#define NetConfigurationQueryLinkLayerAddress(configuration, address) /* unconfirmed */ \
	NETCX(41, NTSTATUS, (void *, NETCONFIGURATION, NET_ADAPTER_LINK_LAYER_ADDRESS *), configuration, address)
#define NetConfigurationAssignUlong(configuration, name, value) /* unconfirmed */ \
	NETCX(42, NTSTATUS, (void *, NETCONFIGURATION, const UNICODE_STRING *, ULONG), configuration, name, value)
#define NetConfigurationAssignUnicodeString(configuration, name, value) /* unconfirmed */ \
	NETCX(43, NTSTATUS, (void *, NETCONFIGURATION, const UNICODE_STRING *, const UNICODE_STRING *), configuration, name, value)
#define NetConfigurationAssignMultiString(configuration, name, collection) /* unconfirmed */ \
	NETCX(44, NTSTATUS, (void *, NETCONFIGURATION, const UNICODE_STRING *, WDFCOLLECTION), configuration, name, collection)
#define NetConfigurationAssignBinary(configuration, name, data, size) /* unconfirmed */ \
	NETCX(45, NTSTATUS, (void *, NETCONFIGURATION, const UNICODE_STRING *, const void *, ULONG), configuration, name, data, size)
#define NetDeviceInitConfig(init) \
	NETCX(46, NTSTATUS, (void *, struct WDFDEVICE_INIT *), init)
#define NetDeviceOpenConfiguration(device, attributes, configuration) /* unconfirmed */ \
	NETCX(47, NTSTATUS, (void *, WDFDEVICE, WDF_OBJECT_ATTRIBUTES *, NETCONFIGURATION *), device, attributes, configuration)
#define NetRxQueueCreate(init, attributes, config, queue) \
	NETCX(58, NTSTATUS, (void *, NETQUEUE_INIT *, WDF_OBJECT_ATTRIBUTES *, NET_PACKET_QUEUE_CONFIG *, NETPACKETQUEUE *), \
	      init, attributes, config, queue)
#define NetRxQueueNotifyMoreReceivedPacketsAvailable(queue) \
	NETCX(59, void, (void *, NETPACKETQUEUE), queue)
#define NetRxQueueInitGetQueueId(init) /* unconfirmed */ \
	NETCX(60, ULONG, (void *, NETQUEUE_INIT *), init)
#define NetRxQueueGetRingCollection(queue) \
	NETCX(61, const NET_RING_COLLECTION *, (void *, NETPACKETQUEUE), queue)
#define NetRxQueueGetExtension(queue, query, extension) \
	NETCX(62, void, (void *, NETPACKETQUEUE, const NET_EXTENSION_QUERY *, NET_EXTENSION *), queue, query, extension)
#define NetTxQueueCreate(init, attributes, config, queue) \
	NETCX(63, NTSTATUS, (void *, NETQUEUE_INIT *, WDF_OBJECT_ATTRIBUTES *, NET_PACKET_QUEUE_CONFIG *, NETPACKETQUEUE *), \
	      init, attributes, config, queue)
#define NetTxQueueNotifyMoreCompletedPacketsAvailable(queue) /* unconfirmed */ \
	NETCX(64, void, (void *, NETPACKETQUEUE), queue)
#define NetTxQueueInitGetQueueId(init) /* unconfirmed */ \
	NETCX(65, ULONG, (void *, NETQUEUE_INIT *), init)
#define NetTxQueueGetRingCollection(queue) \
	NETCX(66, const NET_RING_COLLECTION *, (void *, NETPACKETQUEUE), queue)
#define NetTxQueueGetExtension(queue, query, extension) \
	NETCX(67, void, (void *, NETPACKETQUEUE, const NET_EXTENSION_QUERY *, NET_EXTENSION *), queue, query, extension)
#define NetAdapterSetReceiveFilterCapabilities(adapter, capabilities) /* unconfirmed */ \
	NETCX(75, void, (void *, NETADAPTER, NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES *), adapter, capabilities)
#define NetReceiveFilterGetPacketFilter(filter) /* unconfirmed */ \
	NETCX(76, ULONG, (void *, NETRECEIVEFILTER), filter)
#define NetReceiveFilterGetMulticastAddressCount(filter) /* unconfirmed */ \
	NETCX(77, SIZE_T, (void *, NETRECEIVEFILTER), filter)
#define NetReceiveFilterGetMulticastAddressList(filter) /* unconfirmed */ \
	NETCX(78, const NET_ADAPTER_LINK_LAYER_ADDRESS *, (void *, NETRECEIVEFILTER), filter)
#define NetAdapterOffloadSetRxChecksumCapabilities(adapter, capabilities) \
	NETCX(93, void, (void *, NETADAPTER, NET_ADAPTER_OFFLOAD_RX_CHECKSUM_CAPABILITIES *), adapter, capabilities)
#define NetOffloadIsRxChecksumIPv4Enabled(offload) \
	NETCX(94, BOOLEAN, (void *, NETOFFLOAD), offload)
#define NetOffloadIsRxChecksumTcpEnabled(offload) \
	NETCX(95, BOOLEAN, (void *, NETOFFLOAD), offload)
#define NetOffloadIsRxChecksumUdpEnabled(offload) \
	NETCX(96, BOOLEAN, (void *, NETOFFLOAD), offload)
