/* Device companions are not supported: see fxcompanionlibrary.hpp */
#ifndef KMDF_COMPAT_FXCOMPANIONTARGET_HPP
#define KMDF_COMPAT_FXCOMPANIONTARGET_HPP

class FxCompanionTarget : public FxNonPagedObject {

public:

    FxCompanionTarget(
        _In_ PFX_DRIVER_GLOBALS FxDriverGlobals,
        _In_ USHORT ObjectSize
        ) :
        FxNonPagedObject(FX_TYPE_COMPANION_TARGET, ObjectSize, FxDriverGlobals)
    {
    }

    _Must_inspect_result_
    NTSTATUS
    Init(
        _In_ FxDevice *Device
        )
    {
        UNREFERENCED_PARAMETER(Device);
        return STATUS_NOT_SUPPORTED;
    }

    VOID
    QueryPnPDeviceStateNotification(
        VOID
        )
    {
    }

    NTSTATUS
    HandleQueryInterfaceForSecureDriver(
        _In_ FxIrp *Irp,
        _Out_ PBOOLEAN CompleteRequest
        )
    {
        *CompleteRequest = TRUE;
        return Irp->GetStatus();
    }
};

#endif
