/*
 * Declarations of the Windows kernel that the mingw-w64 headers lack
 *
 * This file is included before everything else when the Kernel-Mode Driver
 * Framework is compiled for LSW.
 */
#ifndef KMDF_COMPAT_H
#define KMDF_COMPAT_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdarg.h>
#include <stddef.h>
#include <intrin.h>
#define _ReturnAddress() __builtin_return_address(0)
/* what later versions added at the end of some structures of wdm.h, whose last members these are */
#define MaximumVector \
    MaximumVector; \
    IRQ_DEVICE_POLICY AffinityPolicy; \
    USHORT Group; \
    IRQ_PRIORITY PriorityPolicy; \
    KAFFINITY TargetedProcessors
#define DmaPort \
    DmaPort; \
    ULONG DmaAddressWidth; \
    ULONG DmaControllerInstance; \
    ULONG DmaRequestLine; \
    PHYSICAL_ADDRESS DeviceAddress
#define BuildMdlFromScatterGatherList \
    BuildMdlFromScatterGatherList; \
    NTSTATUS (NTAPI *GetDmaAdapterInfo)(PDMA_ADAPTER, PVOID); \
    NTSTATUS (NTAPI *GetDmaTransferInfo)(PDMA_ADAPTER, PMDL, ULONGLONG, ULONG, BOOLEAN, \
                                         struct _DMA_TRANSFER_INFO *); \
    NTSTATUS (NTAPI *InitializeDmaTransferContext)(PDMA_ADAPTER, PVOID); \
    PVOID (NTAPI *AllocateCommonBufferEx)(PDMA_ADAPTER, PPHYSICAL_ADDRESS, ULONG, PPHYSICAL_ADDRESS, \
                                          BOOLEAN, ULONG); \
    NTSTATUS (NTAPI *AllocateAdapterChannelEx)(PDMA_ADAPTER, PDEVICE_OBJECT, PVOID, ULONG, ULONG, \
                                               PDRIVER_CONTROL, PVOID, PVOID *); \
    NTSTATUS (NTAPI *ConfigureAdapterChannel)(PDMA_ADAPTER, ULONG, PVOID); \
    BOOLEAN (NTAPI *CancelAdapterChannel)(PDMA_ADAPTER, PDEVICE_OBJECT, PVOID); \
    NTSTATUS (NTAPI *MapTransferEx)(PDMA_ADAPTER, PMDL, PVOID, ULONGLONG, ULONG, PULONG, BOOLEAN, \
                                    PSCATTER_GATHER_LIST, ULONG, \
                                    VOID (NTAPI *)(PDMA_ADAPTER, PDEVICE_OBJECT, PVOID, DMA_COMPLETION_STATUS), \
                                    PVOID); \
    NTSTATUS (NTAPI *GetScatterGatherListEx)(PDMA_ADAPTER, PDEVICE_OBJECT, PVOID, PMDL, ULONGLONG, ULONG, \
                                             ULONG, PDRIVER_LIST_CONTROL, PVOID, BOOLEAN, \
                                             VOID (NTAPI *)(PDMA_ADAPTER, PDEVICE_OBJECT, PVOID, \
                                                            DMA_COMPLETION_STATUS), \
                                             PVOID, PSCATTER_GATHER_LIST *); \
    NTSTATUS (NTAPI *BuildScatterGatherListEx)(PDMA_ADAPTER, PDEVICE_OBJECT, PVOID, PMDL, ULONGLONG, ULONG, \
                                               ULONG, PDRIVER_LIST_CONTROL, PVOID, BOOLEAN, PVOID, ULONG, \
                                               VOID (NTAPI *)(PDMA_ADAPTER, PDEVICE_OBJECT, PVOID, \
                                                              DMA_COMPLETION_STATUS), \
                                               PVOID, PSCATTER_GATHER_LIST *); \
    NTSTATUS (NTAPI *FlushAdapterBuffersEx)(PDMA_ADAPTER, PMDL, PVOID, ULONGLONG, ULONG, BOOLEAN); \
    VOID (NTAPI *FreeAdapterObject)(PDMA_ADAPTER, IO_ALLOCATION_ACTION); \
    NTSTATUS (NTAPI *CancelMappedTransfer)(PDMA_ADAPTER, PVOID)
/* two inline functions of wdm.h collide with the ones of the compiler's headers */
#define InterlockedBitTestAndSet   wdm_InterlockedBitTestAndSet
#define InterlockedBitTestAndReset wdm_InterlockedBitTestAndReset
#ifdef __x86_64__
/* these read and write a control register, which has to be emulated in user space */
#define KeGetCurrentIrql       wdm_KeGetCurrentIrql
#define KeLowerIrql            wdm_KeLowerIrql
#define KfRaiseIrql            wdm_KfRaiseIrql
#define KeRaiseIrqlToDpcLevel  wdm_KeRaiseIrqlToDpcLevel
#endif
#include <ntifs.h>
#include <ntddk.h>
#include <wdm.h>
#ifdef __x86_64__
#undef KeGetCurrentIrql
#undef KeLowerIrql
#undef KfRaiseIrql
#undef KeRaiseIrql
#undef KeRaiseIrqlToDpcLevel
NTKERNELAPI KIRQL NTAPI KeGetCurrentIrql(VOID);
NTKERNELAPI VOID NTAPI KeLowerIrql(KIRQL NewIrql);
NTKERNELAPI KIRQL NTAPI KfRaiseIrql(KIRQL NewIrql);
NTKERNELAPI KIRQL NTAPI KeRaiseIrqlToDpcLevel(VOID);
#define KeRaiseIrql(irql, old) (*(old) = KfRaiseIrql(irql))
#endif
/* the same data, where user space has it */
#undef KI_USER_SHARED_DATA
#define KI_USER_SHARED_DATA 0x7ffe0000
#undef MaximumVector
C_ASSERT(sizeof(IO_RESOURCE_DESCRIPTOR) == 32);
#undef DmaPort
#undef BuildMdlFromScatterGatherList
#undef InterlockedBitTestAndSet
#undef InterlockedBitTestAndReset
#include <ntstrsafe.h>
#include "annotations.h"

/* a client that was built for this version may have another number of functions */
#define WDF_PRODUCTION_RELEASE 0

#ifndef __assume
#define __assume(cond) do { if (!(cond)) __builtin_unreachable(); } while (0)
#endif

#ifndef MEMORY_ALLOCATION_ALIGNMENT
#ifdef _WIN64
#define MEMORY_ALLOCATION_ALIGNMENT 16
#else
#define MEMORY_ALLOCATION_ALIGNMENT 8
#endif
#endif

/* pragmas for the static analysis of the Microsoft compiler */
#define __pragma(x)

#define USHORT_MAX  0xffff
#define ULONG_MAX   0xffffffffUL
#define RtlSIZETAdd RtlSizeTAdd

#ifndef min
#define min(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef max
#define max(a, b) ((a) > (b) ? (a) : (b))
#endif

typedef const WCHAR *LPCWCHAR;

#define WDF_VIOLATION 0x0000010D

/* memory */

#define POOL_NX_ALLOCATION 512

#ifndef POOL_FLAG_NON_PAGED
typedef ULONG64 POOL_FLAGS;
#define POOL_FLAG_REQUIRED_START          0x0000000000000001ULL
#define POOL_FLAG_USE_QUOTA               0x0000000000000001ULL
#define POOL_FLAG_UNINITIALIZED           0x0000000000000002ULL
#define POOL_FLAG_SESSION                 0x0000000000000004ULL
#define POOL_FLAG_CACHE_ALIGNED           0x0000000000000008ULL
#define POOL_FLAG_RESERVED1               0x0000000000000010ULL
#define POOL_FLAG_RAISE_ON_FAILURE        0x0000000000000020ULL
#define POOL_FLAG_NON_PAGED               0x0000000000000040ULL
#define POOL_FLAG_NON_PAGED_EXECUTE       0x0000000000000080ULL
#define POOL_FLAG_PAGED                   0x0000000000000100ULL
#define POOL_FLAG_REQUIRED_END            0x0000000080000000ULL
NTKERNELAPI PVOID NTAPI ExAllocatePool2(POOL_FLAGS Flags, SIZE_T NumberOfBytes, ULONG Tag);
#endif

#ifndef MdlMappingNoExecute
#define MdlMappingNoWrite   0x80000000
#define MdlMappingNoExecute 0x40000000
#endif

/* processors and time */

NTKERNELAPI VOID NTAPI KeQuerySystemTimePrecise(PLARGE_INTEGER CurrentTime);
NTKERNELAPI ULONG NTAPI KeGetCurrentProcessorNumberEx(PPROCESSOR_NUMBER ProcNumber);
#define KeGetCurrentProcessorIndex() KeGetCurrentProcessorNumberEx(NULL)

/* the registry keys of a driver, since Windows 10 1803 */

typedef enum _DRIVER_REGKEY_TYPE
{
    DriverRegKeyParameters,
    DriverRegKeyPersistentState,
    DriverRegKeySharedPersistentState
} DRIVER_REGKEY_TYPE;

NTKERNELAPI NTSTATUS NTAPI IoOpenDriverRegistryKey(PDRIVER_OBJECT DriverObject,
    DRIVER_REGKEY_TYPE RegKeyType, ACCESS_MASK DesiredAccess, ULONG Flags, PHANDLE DriverRegKey);

/* what Microsoft's build links to every driver */
#define WdmlibProcgrpInitialize()          ((void)0)
#define ExInitializeDriverRuntime(flags)   ((void)0)
#define DrvRtPoolNxOptIn                   1
#define InitializeTelemetryAssertsKMByName(name) ((void)0)
#define UninitializeTelemetryAssertsKM()   ((void)0)

#ifndef RTL_QUERY_REGISTRY_TYPECHECK
#define RTL_QUERY_REGISTRY_TYPECHECK       0x00000100
#define RTL_QUERY_REGISTRY_TYPECHECK_SHIFT 24
#endif

NTKERNELAPI NTSTATUS NTAPI IoGetActivityIdIrp(PIRP Irp, LPGUID Guid);
NTKERNELAPI NTSTATUS NTAPI IoSetActivityIdIrp(PIRP Irp, LPCGUID Guid);
NTKERNELAPI PEPROCESS NTAPI IoGetInitiatorProcess(PFILE_OBJECT FileObject);
NTKERNELAPI NTSTATUS NTAPI IoQueryFullDriverPath(PDRIVER_OBJECT DriverObject, PUNICODE_STRING FullPath);

/* parts of ntstrsafe.h that the compiler's version does not have */

_CRTIMP int __cdecl _vsnwprintf(WCHAR *str, size_t len, const WCHAR *format, va_list valist);

static inline NTSTATUS RtlUnicodeStringPrintf(PUNICODE_STRING String, const WCHAR *Format, ...)
{
    va_list args;
    int len;

    va_start(args, Format);
    len = _vsnwprintf(String->Buffer, String->MaximumLength / sizeof(WCHAR), Format, args);
    va_end(args);
    if (len < 0)
    {
        String->Length = String->MaximumLength & ~1;
        return STATUS_BUFFER_OVERFLOW;
    }
    String->Length = (USHORT)(len * sizeof(WCHAR));
    return STATUS_SUCCESS;
}

static inline NTSTATUS RtlUnicodeStringCopy(PUNICODE_STRING String, PCUNICODE_STRING Source)
{
    RtlCopyUnicodeString(String, Source);
    return String->Length == Source->Length ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
}

/* the power framework */

#define PO_FX_VERSION_V3    3
#define PO_FX_UNKNOWN_POWER 0xffffffff

#define PO_FX_DEVICE_FLAG_DFX_POWER_CHILDREN_OPTIONAL 0x1ULL
#define PO_FX_DEVICE_FLAG_DFX_CHILDREN_OPTIONAL       0x1ULL
#define PO_FX_DEVICE_FLAG_DISABLE_FAST_RESUME         0x2ULL

typedef VOID (NTAPI PO_FX_DEVICE_POWER_REQUIRED_CALLBACK)(PVOID Context);
typedef VOID (NTAPI PO_FX_DEVICE_POWER_NOT_REQUIRED_CALLBACK)(PVOID Context);
typedef VOID (NTAPI PO_FX_DIRECTED_POWER_UP_CALLBACK)(PVOID Context, ULONG Flags);
typedef VOID (NTAPI PO_FX_DIRECTED_POWER_DOWN_CALLBACK)(PVOID Context, ULONG Flags);

typedef struct _PO_FX_DEVICE_V3
{
    ULONG Version;
    ULONGLONG Flags;
    PPO_FX_COMPONENT_ACTIVE_CONDITION_CALLBACK ComponentActiveConditionCallback;
    PPO_FX_COMPONENT_IDLE_CONDITION_CALLBACK ComponentIdleConditionCallback;
    PPO_FX_COMPONENT_IDLE_STATE_CALLBACK ComponentIdleStateCallback;
    PO_FX_DEVICE_POWER_REQUIRED_CALLBACK *DevicePowerRequiredCallback;
    PO_FX_DEVICE_POWER_NOT_REQUIRED_CALLBACK *DevicePowerNotRequiredCallback;
    PPO_FX_POWER_CONTROL_CALLBACK PowerControlCallback;
    PO_FX_DIRECTED_POWER_UP_CALLBACK *DirectedPowerUpCallback;
    PO_FX_DIRECTED_POWER_DOWN_CALLBACK *DirectedPowerDownCallback;
    ULONG DirectedFxTimeoutInSeconds;
    PVOID DeviceContext;
    ULONG ComponentCount;
    PO_FX_COMPONENT_V2 Components[ANYSIZE_ARRAY];
} PO_FX_DEVICE_V3, *PPO_FX_DEVICE_V3;
typedef PVOID PPO_FX_DEVICE;

NTKERNELAPI NTSTATUS NTAPI PoFxRegisterDevice(PDEVICE_OBJECT Pdo, PVOID Device, PVOID *Handle);
NTKERNELAPI VOID NTAPI PoFxUnregisterDevice(PVOID Handle);
NTKERNELAPI VOID NTAPI PoFxStartDevicePowerManagement(PVOID Handle);
NTKERNELAPI VOID NTAPI PoFxActivateComponent(PVOID Handle, ULONG Component, ULONG Flags);
NTKERNELAPI VOID NTAPI PoFxIdleComponent(PVOID Handle, ULONG Component, ULONG Flags);
NTKERNELAPI VOID NTAPI PoFxCompleteIdleCondition(PVOID Handle, ULONG Component);
NTKERNELAPI VOID NTAPI PoFxCompleteIdleState(PVOID Handle, ULONG Component);
NTKERNELAPI VOID NTAPI PoFxCompleteDevicePowerNotRequired(PVOID Handle);
NTKERNELAPI VOID NTAPI PoFxCompleteDirectedPowerDown(PVOID Handle);
NTKERNELAPI VOID NTAPI PoFxReportDevicePoweredOn(PVOID Handle);
NTKERNELAPI VOID NTAPI PoFxSetDeviceIdleTimeout(PVOID Handle, ULONGLONG IdleTimeout);

typedef VOID (NTAPI *PSET_D3COLD_SUPPORT)(PVOID Context, BOOLEAN D3ColdSupport);

typedef enum _DEVICE_WAKE_DEPTH
{
    DeviceWakeDepthNotWakeable = 0,
    DeviceWakeDepthD0,
    DeviceWakeDepthD1,
    DeviceWakeDepthD2,
    DeviceWakeDepthD3hot,
    DeviceWakeDepthD3cold,
    DeviceWakeDepthMaximum
} DEVICE_WAKE_DEPTH, *PDEVICE_WAKE_DEPTH;

typedef NTSTATUS (NTAPI *PGET_IDLE_WAKE_INFO)(PVOID Context, SYSTEM_POWER_STATE SystemPowerState,
                                              PDEVICE_WAKE_DEPTH DeepestWakeableDstate);
typedef NTSTATUS (NTAPI *PGET_D3COLD_CAPABILITY)(PVOID Context, PBOOLEAN D3ColdSupported);

#define D3COLD_SUPPORT_INTERFACE_VERSION 1

typedef struct _D3COLD_SUPPORT_INTERFACE
{
    USHORT Size;
    USHORT Version;
    PVOID Context;
    PINTERFACE_REFERENCE InterfaceReference;
    PINTERFACE_DEREFERENCE InterfaceDereference;
    PSET_D3COLD_SUPPORT SetD3ColdSupport;
    PGET_IDLE_WAKE_INFO GetIdleWakeInfo;
    PGET_D3COLD_CAPABILITY GetD3ColdCapability;
    PGET_D3COLD_CAPABILITY GetBusDriverD3ColdSupport;
    PVOID GetLastTransitionStatus;
} D3COLD_SUPPORT_INTERFACE, *PD3COLD_SUPPORT_INTERFACE;

/* DMA */

#define DEVICE_DESCRIPTION_VERSION3   0x0003
#define DMA_TRANSFER_CONTEXT_VERSION1 1
#define DMA_TRANSFER_CONTEXT_SIZE_V1  128
#define DMA_SYNCHRONOUS_CALLBACK      0x01
#define DMA_TRANSFER_INFO_VERSION1    1

typedef VOID (NTAPI DMA_COMPLETION_ROUTINE)(PDMA_ADAPTER DmaAdapter, PDEVICE_OBJECT DeviceObject,
                                            PVOID CompletionContext, DMA_COMPLETION_STATUS Status);
typedef DMA_COMPLETION_ROUTINE *PDMA_COMPLETION_ROUTINE;

typedef struct _DMA_TRANSFER_INFO_V1
{
    ULONG MapRegisterCount;
    ULONG ScatterGatherElementCount;
    ULONG ScatterGatherListSize;
} DMA_TRANSFER_INFO_V1, *PDMA_TRANSFER_INFO_V1;

typedef struct _DMA_TRANSFER_INFO_V2
{
    ULONG MapRegisterCount;
    ULONG ScatterGatherElementCount;
    ULONG ScatterGatherListSize;
    ULONG LogicalPageCount;
} DMA_TRANSFER_INFO_V2, *PDMA_TRANSFER_INFO_V2;

typedef struct _DMA_TRANSFER_INFO
{
    ULONG Version;
    union
    {
        DMA_TRANSFER_INFO_V1 V1;
        DMA_TRANSFER_INFO_V2 V2;
    };
} DMA_TRANSFER_INFO, *PDMA_TRANSFER_INFO;

/* PnP */

#define PNP_DEVICE_ASSIGNED_TO_GUEST 0x00000100

__attribute__((unused)) static const GUID GUID_D3COLD_SUPPORT_INTERFACE =
    { 0xb38290e5, 0x3cd0, 0x4f9d, { 0x99, 0x37, 0xf5, 0xfe, 0x2b, 0x44, 0xd4, 0x7a } };
__attribute__((unused)) static const GUID GUID_REENUMERATE_SELF_INTERFACE_STANDARD =
    { 0x2aeb0243, 0x6a6e, 0x486b, { 0x82, 0xfc, 0xd8, 0x15, 0xf6, 0xb9, 0x70, 0x06 } };
__attribute__((unused)) static const GUID GUID_SECURE_DRIVER_INTERFACE =
    { 0x370f67e1, 0x4ff5, 0x4a94, { 0x9a, 0x35, 0x06, 0xc5, 0xd9, 0xcc, 0x30, 0xe2 } };

typedef struct _POWER_PLATFORM_INFORMATION
{
    BOOLEAN AoAc;
} POWER_PLATFORM_INFORMATION, *PPOWER_PLATFORM_INFORMATION;

/* interrupts */

#define CM_RESOURCE_INTERRUPT_WAKE_HINT 0x20

typedef struct _IO_REPORT_INTERRUPT_ACTIVE_STATE_PARAMETERS
{
    ULONG Version;
    union
    {
        PVOID Generic;
        PKINTERRUPT InterruptObject;
        struct _IO_INTERRUPT_MESSAGE_INFO *InterruptMessageTable;
    } ConnectionContext;
} IO_REPORT_INTERRUPT_ACTIVE_STATE_PARAMETERS, *PIO_REPORT_INTERRUPT_ACTIVE_STATE_PARAMETERS;

/* a client of the USB driver stack */

__attribute__((unused)) static const GUID GUID_USB_CAPABILITY_SSP_ISOCH_PIPE_FLAGS =
    { 0x4d6b9e3b, 0x5f1e, 0x4c2d, { 0x8a, 0x6e, 0x31, 0x5b, 0x0c, 0x77, 0x2e, 0x10 } };  /* never matches */

#define USBD_CLIENT_CONTRACT_VERSION_INVALID  0xffffffff
#define USBD_PF_HANDLES_SSP_HIGH_BANDWIDTH_ISOCH 0x00000008
#define USBD_PF_SSP_HIGH_BANDWIDTH_ISOCH      0x00000010

DECLARE_HANDLE(USBD_HANDLE);
struct _URB;

NTSTATUS NTAPI USBD_CreateHandle(PDEVICE_OBJECT DeviceObject, PDEVICE_OBJECT TargetDeviceObject,
    ULONG USBDClientContractVersion, ULONG PoolTag, USBD_HANDLE *USBDHandle);
VOID NTAPI USBD_CloseHandle(USBD_HANDLE USBDHandle);
NTSTATUS NTAPI USBD_QueryUsbCapability(USBD_HANDLE USBDHandle, const GUID *CapabilityType,
    ULONG OutputBufferLength, PUCHAR OutputBuffer, PULONG ResultLength);
NTSTATUS NTAPI USBD_UrbAllocate(USBD_HANDLE USBDHandle, struct _URB **Urb);
NTSTATUS NTAPI USBD_IsochUrbAllocate(USBD_HANDLE USBDHandle, ULONG NumberOfIsochPackets, struct _URB **Urb);
VOID NTAPI USBD_UrbFree(USBD_HANDLE USBDHandle, struct _URB *Urb);
VOID NTAPI USBD_AssignUrbToIoStackLocation(USBD_HANDLE USBDHandle, PIO_STACK_LOCATION IoStackLocation,
    struct _URB *Urb);

#ifdef __cplusplus
}
#endif

/* The kernel exports a pointer to the type. In the WDK the name stands for the entry in
 * the import table, so the source has "*IoFileObjectType"; here it is the pointer itself. */
#define IoFileObjectType ((POBJECT_TYPE *)&IoFileObjectType)

#endif
