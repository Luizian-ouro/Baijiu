/*
 * What the framework takes from libraries and sources that Microsoft did not
 * publish with it
 */
#include "fx.hpp"
#include "fxldr.h"

extern "C" {

#include "fxdynamics.h"
#include "usbdi.h"
#include "usbdlib.h"

extern const UNICODE_STRING SDDL_DEVOBJ_SYS_ALL_ADM_ALL =
    RTL_CONSTANT_STRING(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");

/*
 * Check the version a driver was built for, and tell drivers built with 1.25
 * or later that also run with older frameworks what this one has.
 */
NTSTATUS WdfBindClientHelper(PWDF_BIND_INFO BindInfo, WDF_MAJOR_VERSION FxMajorVersion,
                             WDF_MINOR_VERSION FxMinorVersion)
{
    PWDF_BIND_INFO2 info2 = (PWDF_BIND_INFO2)BindInfo;

    if (BindInfo->Version.Major != FxMajorVersion) return STATUS_OBJECT_TYPE_MISMATCH;

    if (BindInfo->Size < sizeof(*info2))
        return BindInfo->Version.Minor > FxMinorVersion ? STATUS_OBJECT_TYPE_MISMATCH : STATUS_SUCCESS;

    if (BindInfo->Version.Minor <= FxMinorVersion)
    {
        *info2->ClientVersionHigherThanFramework = FALSE;
        return STATUS_SUCCESS;
    }

    if (*info2->MinimumVersionRequired > FxMinorVersion) return STATUS_OBJECT_TYPE_MISMATCH;

    *info2->ClientVersionHigherThanFramework = TRUE;
    if (BindInfo->FuncCount > WdfVersion.FuncCount) BindInfo->FuncCount = WdfVersion.FuncCount;
    *info2->FuncCountPtr = BindInfo->FuncCount;
    *info2->StructCountPtr = WdfVersion.StructCount;
    *info2->StructTable = (WDF_STRUCT_INFO)&WdfVersion.Structures;
    return STATUS_SUCCESS;
}

/* usbdex.lib */

NTSTATUS NTAPI USBD_CreateHandle(PDEVICE_OBJECT DeviceObject, PDEVICE_OBJECT TargetDeviceObject,
                                 ULONG USBDClientContractVersion, ULONG PoolTag, USBD_HANDLE *USBDHandle)
{
    *USBDHandle = (USBD_HANDLE)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(ULONG), PoolTag);
    if (!*USBDHandle) return STATUS_INSUFFICIENT_RESOURCES;
    *(ULONG *)*USBDHandle = PoolTag;
    return STATUS_SUCCESS;
}

VOID NTAPI USBD_CloseHandle(USBD_HANDLE USBDHandle)
{
    ExFreePool(USBDHandle);
}

NTSTATUS NTAPI USBD_QueryUsbCapability(USBD_HANDLE USBDHandle, const GUID *CapabilityType,
                                       ULONG OutputBufferLength, PUCHAR OutputBuffer, PULONG ResultLength)
{
    if (ResultLength) *ResultLength = 0;
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS AllocateUrb(USBD_HANDLE USBDHandle, SIZE_T Size, PURB *Urb)
{
    *Urb = (PURB)ExAllocatePoolWithTag(NonPagedPoolNx, Size, *(ULONG *)USBDHandle);
    if (!*Urb) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(*Urb, Size);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI USBD_UrbAllocate(USBD_HANDLE USBDHandle, PURB *Urb)
{
    return AllocateUrb(USBDHandle, sizeof(URB), Urb);
}

NTSTATUS NTAPI USBD_IsochUrbAllocate(USBD_HANDLE USBDHandle, ULONG NumberOfIsochPackets, PURB *Urb)
{
    SIZE_T size = GET_ISO_URB_SIZE(NumberOfIsochPackets);

    if (NumberOfIsochPackets > 1024) return STATUS_INVALID_PARAMETER;
    return AllocateUrb(USBDHandle, max(size, sizeof(URB)), Urb);
}

VOID NTAPI USBD_UrbFree(USBD_HANDLE USBDHandle, PURB Urb)
{
    ExFreePool(Urb);
}

VOID NTAPI USBD_AssignUrbToIoStackLocation(USBD_HANDLE USBDHandle, PIO_STACK_LOCATION IoStackLocation, PURB Urb)
{
    IoStackLocation->Parameters.Others.Argument1 = Urb;
}

/* Driver Verifier */

BOOLEAN VfIsRuleClassEnabled(ULONG RuleClassID)
{
    return FALSE;
}

VOID VfCheckNxPoolType(POOL_TYPE PoolType, PVOID CallingAddress, ULONG PoolTag)
{
}

/* device companions */

NTSTATUS NTAPI WDFEXPORT(WdfCompanionTargetSendTaskSynchronously)(
    PWDF_DRIVER_GLOBALS DriverGlobals, WDFCOMPANIONTARGET CompanionTarget, USHORT TaskQueueIdentifier,
    ULONG TaskOperationCode, PWDF_MEMORY_DESCRIPTOR InputBuffer, PWDF_MEMORY_DESCRIPTOR OutputBuffer,
    PWDF_TASK_SEND_OPTIONS TaskOptions, PULONG_PTR BytesReturned)
{
    return STATUS_NOT_SUPPORTED;
}

PEPROCESS NTAPI WDFEXPORT(WdfCompanionTargetWdmGetCompanionProcess)(
    PWDF_DRIVER_GLOBALS DriverGlobals, WDFCOMPANIONTARGET CompanionTarget)
{
    return NULL;
}

}

NTSTATUS FxPnpDevicePrepareHardware::InvokeCompanionCallback(FxCompanionTarget *CompanionTarget)
{
    return STATUS_SUCCESS;
}

NTSTATUS FxPnpDeviceReleaseHardware::InvokeCompanionCallback(FxCompanionTarget *CompanionTarget)
{
    return STATUS_SUCCESS;
}

NTSTATUS FxPnpDeviceD0Entry::InvokeCompanionCallback(FxCompanionTarget *CompanionTarget)
{
    return STATUS_SUCCESS;
}

NTSTATUS FxPnpDeviceD0Exit::InvokeCompanionCallback(FxCompanionTarget *CompanionTarget)
{
    return STATUS_SUCCESS;
}

/* the log that a crash dump has */

NTSTATUS FxTraceInitialize(VOID)
{
    return STATUS_SUCCESS;
}

VOID TraceUninitialize(VOID)
{
}

VOID FxIFRStart(PFX_DRIVER_GLOBALS FxDriverGlobals, PCUNICODE_STRING RegistryPath, MdDriverObject DriverObject)
{
}

VOID FxIFRStop(PFX_DRIVER_GLOBALS FxDriverGlobals)
{
}

extern "C" VOID FxVerifierQueryStateSeparationDetection(HANDLE Key, FxStateSeparationDetectionOption *StateSeparationDetection)
{
    *StateSeparationDetection = FxStateSeparationDetectionNone;
}

/* for classes that don't have one of their own */
void operator delete(void *p)
{
    if (p) ExFreePool(p);
}
