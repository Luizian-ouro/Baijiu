/* The interface of the Device Simulation Framework, which does not exist here */
#ifndef KMDF_COMPAT_FXDSF_H
#define KMDF_COMPAT_FXDSF_H

#define WDM_DSF_INTERFACE_V1_0 0x0100

/* never offered by any device */
static const GUID GUID_WDF_DSF_INTERFACE =
    { 0x7dcd7ac8, 0x3d6c, 0x4a4c, { 0x9b, 0x1e, 0x6a, 0x52, 0x4e, 0x0c, 0x5c, 0x11 } };

typedef struct _WDF_DSF_INTERFACE {
    INTERFACE Interface;
    PFN_IO_CONNECT_INTERRUPT_EX      IoConnectInterruptEx;
    PFN_IO_DISCONNECT_INTERRUPT_EX   IoDisconnectInterruptEx;
    PFN_IO_REPORT_INTERRUPT_ACTIVE   IoReportInterruptActive;
    PFN_IO_REPORT_INTERRUPT_INACTIVE IoReportInterruptInactive;
} WDF_DSF_INTERFACE, *PWDF_DSF_INTERFACE;

#endif
