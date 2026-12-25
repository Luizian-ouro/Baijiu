/* Functions of WDFDEVICE that only class extensions use */
#ifndef KMDF_COMPAT_WDFDEVICEPRI_H
#define KMDF_COMPAT_WDFDEVICEPRI_H

#ifdef __cplusplus
extern "C" {
#endif

typedef WDFIOTARGET (NTAPI *PFN_WDFDEVICEGETSELFIOTARGET)(_In_ PWDF_DRIVER_GLOBALS DriverGlobals,
    _In_ WDFDEVICE Device);
typedef VOID (NTAPI *PFN_WDFDEVICEINITALLOWSELFIOTARGET)(_In_ PWDF_DRIVER_GLOBALS DriverGlobals,
    _In_ PWDFDEVICE_INIT DeviceInit);

#ifdef __cplusplus
}
#endif

#endif
