/* Functions of WDFIOTARGET that only class extensions use */
#ifndef KMDF_COMPAT_WDFIOTARGETPRI_H
#define KMDF_COMPAT_WDFIOTARGETPRI_H

#ifdef __cplusplus
extern "C" {
#endif

typedef NTSTATUS (NTAPI *PFN_WDFIOTARGETSELFASSIGNDEFAULTIOQUEUE)(
    _In_ PWDF_DRIVER_GLOBALS DriverGlobals, _In_ WDFIOTARGET IoTarget, _In_ WDFQUEUE Queue);

#ifdef __cplusplus
}
#endif

#endif
