/* Device companions are not supported: no device ever has one */
#ifndef KMDF_COMPAT_FXCOMPANIONLIBRARY_HPP
#define KMDF_COMPAT_FXCOMPANIONLIBRARY_HPP

class FxDevice;

class FxCompanionLibrary {

public:

    static
    NTSTATUS
    _CreateAndInitialize(
        _Out_ FxCompanionLibrary **Library
        )
    {
        *Library = NULL;
        return STATUS_SUCCESS;
    }

    BOOLEAN
    IsCompanionRequiredForDevice(
        _In_ FxDevice *Device,
        _Out_ PCWSTR *CompanionName
        )
    {
        UNREFERENCED_PARAMETER(Device);

        *CompanionName = NULL;
        return FALSE;
    }
};

#endif
