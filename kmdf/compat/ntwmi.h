/* The interface of the kernel's trace provider that the framework may use */
#ifndef KMDF_COMPAT_NTWMI_H
#define KMDF_COMPAT_NTWMI_H

typedef VOID (NTAPI *PWMI_WDF_NOTIFY_ROUTINE)(PVOID Data, ULONG DataSize, ULONG GroupMask,
                                              USHORT HookId, UCHAR Version);

typedef struct _WMI_WDF_NOTIFY_ROUTINES
{
    ULONG Size;
    PWMI_WDF_NOTIFY_ROUTINE DpcNotifyRoutine;
    PWMI_WDF_NOTIFY_ROUTINE InterruptNotifyRoutine;
    PWMI_WDF_NOTIFY_ROUTINE WorkItemNotifyRoutine;
} WMI_WDF_NOTIFY_ROUTINES, *PWMI_WDF_NOTIFY_ROUTINES;

/* only passed on to the routines above, which never exist here */
#define PERF_WDF_DPC                                0
#define PERF_WDF_INTERRUPT                          0
#define PERF_WORKER_THREAD                          0
#define PERFINFO_LOG_TYPE_WDF_DPC                   0
#define PERFINFO_LOG_TYPE_WDF_INTERRUPT             0
#define PERFINFO_LOG_TYPE_WDF_PASSIVE_INTERRUPT     0
#define PERFINFO_LOG_TYPE_WDF_WORK_ITEM             0

#endif
