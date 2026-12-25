/* The events for performance traces, which nobody can receive */
#ifndef KMDF_COMPAT_KMEVENTS_H
#define KMDF_COMPAT_KMEVENTS_H

/* never opened */
#define Microsoft_Windows_DriverFrameworks_KernelMode_PerformanceHandle NULL
#define EventRegisterMicrosoft_Windows_DriverFrameworks_KernelMode_Performance()   ((void)0)
#define EventUnregisterMicrosoft_Windows_DriverFrameworks_KernelMode_Performance() ((void)0)

#define EventWriteFX_REQUEST_START(...)         ((void)0)
#define EventWriteFX_REQUEST_COMPLETE(...)      ((void)0)
#define EventWriteFX_EVTIOSTOP_START(...)       ((void)0)
#define EventWriteFX_EVTIOSTOP_STOP(...)        ((void)0)
#define EventWriteFX_POWER_D0_ENTRY_START(...)  ((void)0)
#define EventWriteFX_POWER_D0_ENTRY_STOP(...)   ((void)0)
#define EventWriteFX_POWER_D0_EXIT_START(...)   ((void)0)
#define EventWriteFX_POWER_D0_EXIT_STOP(...)    ((void)0)
#define EventWriteFX_POWER_HW_PREPARE_START(...) ((void)0)
#define EventWriteFX_POWER_HW_PREPARE_STOP(...) ((void)0)
#define EventWriteFX_POWER_HW_RELEASE_START(...) ((void)0)
#define EventWriteFX_POWER_HW_RELEASE_STOP(...) ((void)0)

#endif
