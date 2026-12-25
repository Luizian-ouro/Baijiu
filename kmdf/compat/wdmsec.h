/* The header of mingw-w64 leaves out the calling convention */
#ifndef KMDF_COMPAT_WDMSEC_H
#define KMDF_COMPAT_WDMSEC_H

#ifdef __cplusplus
extern "C" {
#endif

#undef IoCreateDeviceSecure
#define IoCreateDeviceSecure WdmlibIoCreateDeviceSecure

NTSTATUS NTAPI WdmlibIoCreateDeviceSecure(PDRIVER_OBJECT DriverObject, ULONG DeviceExtensionSize,
    PUNICODE_STRING DeviceName, DEVICE_TYPE DeviceType, ULONG DeviceCharacteristics, BOOLEAN Exclusive,
    PCUNICODE_STRING DefaultSDDLString, LPCGUID DeviceClassGuid, PDEVICE_OBJECT *DeviceObject);

extern const UNICODE_STRING SDDL_DEVOBJ_SYS_ALL_ADM_ALL;

#ifdef __cplusplus
}
#endif

#endif
